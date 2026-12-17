"""Readers and the report, exercised on synthetic event logs and run directories."""
import json
import re

import numpy as np
import polars as pl
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st

from research import data as D
from research import metrics as M
from research import report as R
from research import stats as S

T0 = 20_500 * D.DAY_NS
SNAP, DELTA, TRADE, BBO, DISC = 1, 2, 3, 4, 5


# --- Event log readers ----------------------------------------------------------------------------


def write_log(path, records, symbol="AAAUSDT", tick=0.01, lot=1.0, count=None):
    """records: (type, exch_ns, seq, flags, bids, asks) with levels as (ticks, lots)."""
    head = np.zeros(1, D._FILE_HEADER)
    head["magic"], head["symbol"], head["tick"], head["lot"], head["n_records"] = b"HFTLOG1", symbol.encode(), tick, lot, len(records) if count is None else count
    words = []
    for kind, ns, seq, flags, bids, asks in records:
        words += [ns, ns + 5, seq, len(bids) | len(asks) << 16 | kind << 32 | flags << 48, *(int(px) | int(q) << 32 for px, q in (*bids, *asks))]
    path.write_bytes(head.tobytes() + np.array(words, dtype="<u8").tobytes())
    return path


def naive_replay(records):
    """Line-by-line transcription of L2Book::apply, the reference for the vectorised reader."""
    book, seq, valid, out = ({}, {}), 0, False, []
    for kind, ns, s, _, bids, asks in records:
        if kind == TRADE:
            continue
        if kind == DISC:
            valid = False
        elif kind == SNAP or (valid and s > seq):
            if kind == SNAP:
                book = ({}, {})
            elif s != seq + 1:
                valid = False
                out.append((ns, 0, 0, 0, 0))
                continue
            for side, levels in zip(book, (bids, asks)):
                for px, q in levels:
                    side[px] = q
                    if not q:
                        del side[px]
            seq = s
            valid = bool(book[0] and book[1]) and max(book[0]) < min(book[1])
        out.append((ns, max(book[0]), book[0][max(book[0])], min(book[1]), book[1][min(book[1])]) if valid else (ns, 0, 0, 0, 0))
    return out


@st.composite
def streams(draw):
    """Random book traffic with duplicates, gaps, disconnects, deletions of unknown levels and crossed books."""
    rng = np.random.default_rng(draw(st.integers(0, 10**6)))
    fault = draw(st.sampled_from([0.0, 0.02, 0.15]))
    recs, seq, ns = [], 0, T0
    for i in range(draw(st.integers(1, 120))):
        ns += int(rng.integers(0, 10**8))
        u = rng.random()
        if u < 0.25:
            recs.append((TRADE, ns, 0, int(rng.integers(0, 4)), [(100, int(rng.integers(1, 50)))], []))
            continue
        levels = lambda lo, hi, k, zero: [(int(p), int(rng.integers(0 if zero else 1, 9))) for p in rng.choice(np.arange(lo, hi), k, replace=False)]  # noqa: E731
        if i == 0 or u > 0.97:
            seq = int(rng.integers(1, 1000))
            recs.append((SNAP, ns, seq, 0, levels(90, 100, 4, False), levels(100, 110, 4, False)))
        elif u > 1 - fault / 3 - 0.03 and fault:
            recs.append((DISC, ns, 0, 0, [], []))
        else:
            seq += int(rng.choice([1, 0, 2], p=[1 - fault, fault / 2, fault / 2]))
            top = 101 if rng.random() < fault else 100
            recs.append((DELTA, ns, seq, 0, levels(90, top, int(rng.integers(0, 4)), True), levels(100, 110, int(rng.integers(0, 4)), True)))
    return recs


@given(streams(), st.integers(8, 400))
@settings(max_examples=300, deadline=None)
def test_book_reader_equals_sequential_replay(tmp_path_factory, recs, window):
    log = D.EventLog(write_log(tmp_path_factory.mktemp("log") / "x.evt", recs))
    whole = log._records
    log._records = lambda: whole(window)  # tiny windows: book state must survive every boundary
    b = log.bbo()
    got = list(zip(b.exch_ns.tolist(), b.bid_px.tolist(), b.bid_qty.tolist(), b.ask_px.tolist(), b.ask_qty.tolist()))
    assert got == naive_replay(recs)
    t = log.trades()
    prints = [r for r in recs if r[0] == TRADE]
    assert t.qty.tolist() == [r[4][0][1] for r in prints]
    assert t.sell.tolist() == [bool(r[3] & 1) for r in prints] and t.rpi.tolist() == [bool(r[3] & 2) for r in prints]


def test_boundary_proof_survives_levels_that_look_like_headers(tmp_path):
    """Level words crafted to imitate timestamps and a header force the sequential fallback."""
    fake = (T0 & 0xFFFFFFFF, T0 >> 32)
    if fake[0] >= 2**31:
        fake = (fake[0] - 2**31, fake[1])
    header_like = (1 | 1 << 16, DELTA)
    recs = [(SNAP, T0, 1, 0, [fake, fake, fake, header_like], [fake]), (TRADE, T0 + 1, 0, 1, [(7, 9)], [])]
    log = D.EventLog(write_log(tmp_path / "x.evt", recs))
    assert sum(r.at.size for r in log._records()) == 2
    assert log.trades().qty.tolist() == [9]


def test_damaged_logs_are_refused(tmp_path):
    recs = [(SNAP, T0, 1, 0, [(99, 5)], [(100, 5)]), (TRADE, T0 + 1, 0, 1, [(99, 2)], [])]
    good = write_log(tmp_path / "x.evt", recs)
    (tmp_path / "cut.evt").write_bytes(good.read_bytes()[:-8])
    with pytest.raises(ValueError, match="truncated"):
        D.EventLog(tmp_path / "cut.evt").trades()
    with pytest.raises(ValueError, match="promises 3 records"):
        D.EventLog(write_log(tmp_path / "n.evt", recs, count=3)).trades()
    (tmp_path / "bad.evt").write_bytes(b"x" * 64)
    with pytest.raises(ValueError, match="magic"):
        D.EventLog(tmp_path / "bad.evt")


def test_market_summary_excludes_hidden_retail_volume_and_caches(tmp_path):
    recs = [(BBO, T0, 1, 0, [(100, 5)], [(102, 5)]), (TRADE, T0 + 1, 0, 1, [(100, 10)], []), (TRADE, T0 + 2, 0, 2, [(101, 99)], []),
            (BBO, T0 + 3, 2, 0, [(100, 4)], [(102, 5)]), (BBO, T0 + 4, 3, 0, [(102, 4)], [(104, 5)])]
    p = write_log(tmp_path / "x.evt", recs)
    m = D.market_summary(p, tmp_path / "cache")
    assert m.mid.tolist() == pytest.approx([1.01, 1.03]) and m.mid_ns.tolist() == [T0, T0 + 4], "size-only changes are dropped"
    assert m.minute_notional.tolist() == pytest.approx([10.0])
    again = D.market_summary(p, tmp_path / "cache")
    assert again.symbol == m.symbol and again.last_ns == m.last_ns and (again.mid == m.mid).all()
    assert len(list((tmp_path / "cache").iterdir())) == 1


# --- Feature files --------------------------------------------------------------------------------


@pytest.mark.parametrize("sidecar", [
    {"columns": [["ts_ns", "<i8"], ["bid", "<f8"], ["ImbL1", "<f8"]], "rows": 3, "symbol": "AAAUSDT"},       # feature_dump
    {"dtype": [["ts_ns", "<i8"], ["bid", "<f8"], ["ImbL1", "<f8"]], "rows": 3, "symbols": "AAAUSDT,BBBUSDT"},  # backtest fill_features
    {"columns": ["ts_ns", "bid", "ImbL1"]},
])
def test_feature_reader_accepts_every_sidecar_dialect(tmp_path, sidecar):
    rows = np.zeros(3, dtype=[("ts_ns", "<i8"), ("bid", "<f8"), ("ImbL1", "<f8")])
    rows["ts_ns"], rows["bid"], rows["ImbL1"] = T0 + np.arange(3), [1, np.nan, 3], [0.1, 0.2, 0.3]
    p = tmp_path / "fill_features.f64"
    p.write_bytes(rows.tobytes())
    (tmp_path / "fill_features.f64.json").write_text(json.dumps(sidecar))
    f = D.read_features(p)
    assert f.columns == ["bid", "ImbL1"] and f.ts_ns.tolist() == (T0 + np.arange(3)).tolist()
    assert f.column("ImbL1").tolist() == [0.1, 0.2, 0.3] and np.isnan(f.x[1, 0])


def test_feature_reader_refuses_inconsistent_files(tmp_path):
    p = tmp_path / "a.f64"
    side = tmp_path / "a.f64.json"
    p.write_bytes(bytes(48))
    side.write_text(json.dumps({"columns": ["ts_ns", "a", "b"], "rows": 5}))
    with pytest.raises(ValueError, match="promises 5 rows"):
        D.read_features(p)
    side.write_text(json.dumps({"columns": ["ts_ns", "a", "b", "c"]}))
    with pytest.raises(ValueError, match="multiple"):
        D.read_features(p)
    side.write_text(json.dumps({"columns": [["a", "<f8"]]}))
    with pytest.raises(ValueError, match="int64 ts_ns"):
        D.read_features(p)
    p.write_bytes(b"")
    side.write_text(json.dumps({"dtype": [["ts_ns", "<i8"], ["a", "<f8"]], "rows": 0}))
    assert D.read_features(p).x.shape == (0, 1)


# --- Run directories and the report ---------------------------------------------------------------


def write_run(root, *, days=7, edge_bps=0.0, fee_bps=2.0, qty=10.0, every_s=240, market_lots=5000, seed=1, event_log=True, strategies=("maker_a", "maker_b")):
    """A complete run: random-walk market, fills around the mid with a chosen edge, exact accounting."""
    rng = np.random.default_rng(seed)
    n = days * 8640  # 10-second grid
    ts = T0 + 10 * D.SECOND_NS * np.arange(1, n + 1)
    mid_ticks = 10_000 + np.cumsum(rng.choice([-1, 0, 1], n, p=[0.1, 0.8, 0.1]))
    mid = mid_ticks * 0.01
    root.mkdir(parents=True)
    files = []
    if event_log:
        recs = []
        for i in range(n):
            recs.append((BBO, int(ts[i]), i + 1, 0, [(mid_ticks[i] - 1, 50)], [(mid_ticks[i] + 1, 50)]))
            if i % 6 == 0:
                recs.append((TRADE, int(ts[i]) + 1, 0, i % 2, [(mid_ticks[i], market_lots)], []))
        files = [str(write_log(root / "AAAUSDT.evt", recs))]
    rows, pos, fee_sum, cash = [], 0.0, 0.0, 0.0
    state = np.zeros((n, 4 + len(strategies)))  # position, cash, fees, average price, then PnL per strategy
    book = {s: [0.0, 0.0, 0.0] for s in strategies}  # position, cash, fees
    avg, step, k = 0.0, every_s // 10, 0
    for i in range(n):
        if i % step == step - 1:
            s = strategies[(k // 2) % len(strategies)]
            side = 1 if k % 2 == 0 else -1
            px = round(mid[i] * (1 - side * (edge_bps + fee_bps) * 1e-4), 8)
            fee = px * qty * fee_bps * 1e-4
            avg = px if pos == 0 else avg
            pos, cash, fee_sum = pos + side * qty, cash - side * px * qty, fee_sum + fee
            b = book[s]
            b[0], b[1], b[2] = b[0] + side * qty, b[1] - side * px * qty, b[2] + fee
            k += 1
            rows.append((int(ts[i]), int(ts[i]), "AAAUSDT", "Buy" if side > 0 else "Sell", px, qty, px * qty, fee, 1, s, k, 10_000_000_000 + k, mid[i], pos))
        state[i] = [pos, cash, fee_sum, avg, *(b[1] + b[0] * mid[i] - b[2] for b in book.values())]
    pos, cash, fees, avg = state[:, :4].T
    unreal = pos * (mid - avg)
    realized = cash + pos * mid - unreal
    eq = pl.DataFrame({"ts_ns": ts, "equity": 10_000 + realized + unreal - fees, "realized": realized, "unrealized": unreal, "fees": fees, "funding": np.zeros(n),
                       "gross_exposure": np.abs(pos) * mid, "net_exposure": pos * mid, "drawdown": np.zeros(n), "open_orders": np.ones(n, int),
                       **{f"pnl_{s}": state[:, 4 + j] for j, s in enumerate(strategies)}})
    eq[5::6].write_csv(root / "equity.csv")
    pl.DataFrame(rows, schema=D.FILL_SCHEMA, orient="row").write_csv(root / "fills.csv")
    (root / "meta.json").write_text(json.dumps({"run_id": root.name, "mode": "backtest", "config_hash": "00ff", "symbols": ["AAAUSDT"], "start_ns": int(ts[0]), "end_ns": int(ts[-1]), "seed": 1,
                                                "fees": {"AAAUSDT": {"maker_bps": fee_bps, "taker_bps": 5.5}}, "latency": {"order": {"base_ns": 1}}, "data_files": files, "build": "synthetic"}))
    (root / "summary.json").write_text(json.dumps({"orders": 10, "fills": len(rows), "regime_occupancy": {"AAAUSDT.normal": 0.9}}))
    return root


@pytest.fixture(autouse=True)
def no_shared_state(monkeypatch, tmp_path):
    original = D.market_summary
    monkeypatch.setattr(R, "market_summary", lambda p: original(p, tmp_path / "cache"))
    monkeypatch.setattr(R, "read_accesses", lambda: [])


def report(run, out, *extra):
    R.main([str(run), "--out", str(out), "--boot", "200", *extra])
    return (out / "report.md").read_text(), json.loads((out / "metrics.json").read_text())


def test_losing_run_is_rejected_in_plain_words(tmp_path):
    text, j = report(write_run(tmp_path / "loser", edge_bps=-4.0), tmp_path / "out", "--trials", "5")
    assert j["verdict"] == "REJECT" and j["metrics"]["portfolio"]["net_pnl"]["value"] < 0
    first = text.split("\n\n")[1]
    assert first.startswith("**REJECT.** The run lost ") and "statistically significant" in first
    assert all(i["passed"] for i in j["integrity"]), j["integrity"]
    images = re.findall(r"\]\((\w+\.png)\)", text)
    assert {"equity.png", "distribution.png", "markouts.png", "participation.png", "strategies.png", "hours.png"} == set(images)
    assert all((tmp_path / "out" / i).read_bytes()[:4] == b"\x89PNG" for i in images)
    assert "00ff" in text and "AAAUSDT.evt" in text and not re.search(r"\bnan\b", text, re.I)


def test_winning_run_is_accepted_only_with_declared_trials(tmp_path):
    run = write_run(tmp_path / "winner", edge_bps=6.0)
    text, j = report(run, tmp_path / "a", "--trials", "20")
    assert j["verdict"] == "ACCEPT", j["checks"]
    trades = j["metrics"]["portfolio"]["trades"]["value"]
    net, notional = j["metrics"]["portfolio"]["net_pnl"]["value"], j["metrics"]["portfolio"]["traded_notional"]["value"]
    assert trades == 1260 and net / notional * 1e4 == pytest.approx(6.0, abs=0.5)
    text, j = report(run, tmp_path / "b")
    assert j["verdict"] == "INCONCLUSIVE" and "trials not declared" in text


def test_excessive_participation_is_rejected(tmp_path):
    _, j = report(write_run(tmp_path / "big", edge_bps=6.0, market_lots=40), tmp_path / "out", "--trials", "1")
    assert j["verdict"] == "REJECT" and "market volume" in j["reason"]
    assert j["participation"]["AAAUSDT"] > 0.05


def test_missing_market_data_cannot_be_accepted(tmp_path):
    run = write_run(tmp_path / "blind", edge_bps=6.0, event_log=False)
    meta = json.loads((run / "meta.json").read_text()) | {"data_files": ["nowhere/AAAUSDT_x.evt"]}
    (run / "meta.json").write_text(json.dumps(meta))
    text, j = report(run, tmp_path / "out", "--trials", "1")
    assert j["verdict"] == "INCONCLUSIVE" and "Participation rate unknown" in text and "(missing)" in text


def test_inconsistent_books_invalidate_the_run(tmp_path):
    run = write_run(tmp_path / "broken", edge_bps=6.0, days=2)
    e = pl.read_csv(run / "equity.csv").with_columns(pl.col("equity") + pl.int_range(pl.len()) * 0.01)
    e.write_csv(run / "equity.csv")
    _, j = report(run, tmp_path / "out", "--trials", "1")
    assert j["verdict"] == "REJECT" and "do not agree" in j["reason"]


def test_run_without_fills_and_short_run(tmp_path):
    run = write_run(tmp_path / "idle", days=1, every_s=10**6)
    text, j = report(run, tmp_path / "out")
    assert j["verdict"] == "INCONCLUSIVE" and "no trades" in j["reason"] and "No fills." in text
    m = j["metrics"]["portfolio"]
    assert m["sharpe"]["value"] is None and "needs at least 5" in m["sharpe"]["note"]


def test_regime_breakdown_when_recorded(tmp_path):
    run = write_run(tmp_path / "regimes", days=2)
    e = pl.read_csv(run / "equity.csv").with_columns(pl.when(pl.int_range(pl.len()) % 2 == 0).then(pl.lit("Calm")).otherwise(pl.lit("HighVol")).alias("regime"))
    e.write_csv(run / "equity.csv")
    r = D.load_run(run)
    parts = R.by_regime(r)
    assert set(parts) == {"Calm", "HighVol"} and sum(parts.values()) == pytest.approx(r.equity["equity"][-1] - r.equity["equity"][0])
    text, _ = report(run, tmp_path / "out")
    assert "regimes.png" in text


def test_tracks_and_hours_add_up(tmp_path):
    run = D.load_run(write_run(tmp_path / "r", days=2, edge_bps=1.0, event_log=False))
    port, *parts = M.run_tracks(run)
    assert run.capital == pytest.approx(10_000) and [t.name for t in parts] == ["maker_a", "maker_b"]
    assert sum(t.net[-1] for t in parts) == pytest.approx(port.net[-1])
    assert sum(t.gross[-1] for t in parts) == pytest.approx(port.gross[-1])
    assert R.by_hour(port).sum() == pytest.approx(port.net[-1])
    assert sum(t.trades.height for t in parts) == port.trades.height


def test_loader_refuses_malformed_runs(tmp_path):
    run = write_run(tmp_path / "r", days=1, event_log=False)
    e = pl.read_csv(run / "equity.csv")
    e.drop("fees").write_csv(run / "equity.csv")
    with pytest.raises(ValueError, match="lacks columns"):
        D.load_run(run)
    e.reverse().write_csv(run / "equity.csv")
    with pytest.raises(ValueError, match="increasing"):
        D.load_run(run)


def test_verdict_is_a_function_of_the_criteria():
    ok = [R.Check("x", "", "", True)]
    m = {"net_pnl": M.Metric(10.0), "trades": M.Metric(1000.0)}
    dsr = S.DeflatedSharpe(0.99, 0.1, 0.01, 0.02, 5, 1e-4)
    part = M.Participation({"A": 0.01}, np.empty(0), np.empty(0))
    c = R.Criteria()
    assert R.judge(m, {"net_pnl": (1.0, 20.0)}, dsr, 5, part, ok, c)[1] == "ACCEPT"
    assert R.judge(m, {"net_pnl": (-1.0, 20.0)}, dsr, 5, part, ok, c)[1] == "INCONCLUSIVE"
    assert R.judge(m, {"net_pnl": (1.0, 20.0)}, dsr._replace(dsr=0.9), 5, part, ok, c)[1] == "INCONCLUSIVE"
    assert R.judge(m | {"trades": M.Metric(10.0)}, {"net_pnl": (1.0, 20.0)}, dsr, 5, part, ok, c)[1] == "INCONCLUSIVE"
    assert R.judge(m | {"net_pnl": M.Metric(-1.0)}, {"net_pnl": (-5.0, 3.0)}, dsr, 5, part, ok, c)[1] == "REJECT"
    assert R.judge(m, {}, None, None, None, ok, c)[1] == "INCONCLUSIVE"

import math

import numpy as np
import polars as pl
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st
from hypothesis.extra import numpy as hnp
from scipy.signal import lfilter

from research import metrics as M
from research.data import DAY_NS, FILL_SCHEMA, HOUR_NS, MINUTE_NS, SECOND_NS, MarketSummary

T0 = 20_000 * DAY_NS  # a UTC midnight
money = st.floats(-1e4, 1e4).map(lambda v: round(v, 3))


def make_fills(rows):
    """rows: (seconds, side, px, qty, fee, order_id) with optional strategy, symbol."""
    out = []
    for i, r in enumerate(rows):
        t, side, px, qty, fee, oid, *rest = r
        strategy, symbol = (*rest, "mm", "AAA")[:2] if len(rest) < 2 else rest
        ns = T0 + int(t * SECOND_NS)
        out.append((ns, ns, symbol, side, px, qty, px * qty, fee, 1, strategy, oid, i + 1, px, 0.0))
    return pl.DataFrame(out, schema=FILL_SCHEMA, orient="row")


def make_track(pnl_per_bar, step=MINUTE_NS, capital=10_000.0, fills=None, gross=None):
    net = np.cumsum(pnl_per_bar)
    ts = T0 + step * np.arange(1, net.size + 1)
    fills = make_fills([]) if fills is None else fills
    return M.Track("t", capital, ts, net, net if gross is None else np.cumsum(gross), ts, np.full(net.size, 500.0), fills, M.build_ledger(fills).trades)


# --- Building blocks ------------------------------------------------------------------------------


def test_bar_pnl_known_answer():
    ts = T0 + np.array([30, 60, 90, 150, 200]) * SECOND_NS
    b = M.bar_pnl(ts, np.array([1.0, 3.0, 2.0, 7.0, 8.0]), MINUTE_NS, start_value=0.0)
    # A sample on an edge closes the earlier bar; the last bar is partial.
    assert b.pnl.tolist() == [3.0, -1.0, 5.0, 1.0]
    assert ((b.start_ns - T0) // MINUTE_NS).tolist() == [0, 1, 2, 3]
    assert b.coverage[1] == 1.0 and b.coverage[-1] == pytest.approx(20 / 60)


@given(x=hnp.arrays(float, st.integers(2, 200), elements=money), step=st.integers(1, 5000), offset=st.integers(0, 10**6), bar=st.integers(1, 10**5))
@settings(deadline=None)
def test_bars_always_sum_to_the_total(x, step, offset, bar):
    b = M.bar_pnl(T0 + offset + step * np.arange(x.size), x, bar, start_value=0.0)
    assert b.pnl.sum() == pytest.approx(x[-1], abs=1e-6)
    assert (b.coverage >= 0).all() and (b.coverage <= 1).all()


def test_lo_scaling_matches_the_ar1_closed_form():
    phi, q = 0.2, 365.0
    rho = phi ** np.arange(1, 365)
    closed = math.sqrt(q) / math.sqrt(1 + 2 * phi / (1 - phi) * (1 - (1 - phi**q) / (q * (1 - phi))))
    assert M.lo_eta(rho, q) == pytest.approx(closed, rel=1e-12)
    assert M.lo_eta(np.zeros(10), q) == pytest.approx(math.sqrt(q))


def test_drawdown_known_answer():
    ts = T0 + HOUR_NS * np.arange(1, 7)
    d = M.drawdown(ts, np.array([-10.0, 20.0, 5.0, 15.0, 30.0, 24.0]), 100.0)
    assert d.depth.tolist() == [10, 0, 15, 5, 0, 6]
    assert d.fraction[0] == pytest.approx(0.1) and d.fraction[2] == pytest.approx(15 / 120)
    assert d.longest_ns == 3 * HOUR_NS


@given(x=hnp.arrays(float, st.integers(1, 100), elements=st.floats(-1, 10)))
def test_drawdown_bounds(x):
    cum = np.cumsum(x)
    capital = 1.0 + max(0.0, -cum.min())  # equity stays positive
    d = M.drawdown(np.arange(x.size) + 1, cum, capital)
    assert (d.depth >= 0).all() and (d.fraction >= 0).all() and (d.fraction <= 1).all()
    assert d.depth.max() >= max(0.0, -cum[-1]) - 1e-9  # at least the final loss


def test_var_es_known_answer():
    x = np.arange(-10, 90, dtype=float)  # 100 values
    assert M.var_es(x, 0.95) == (6.0, 8.0, 5)  # worst five: -10..-6
    assert M.var_es(x, 0.99) == (10.0, 10.0, 1)


@given(x=hnp.arrays(float, st.integers(1, 300), elements=money), level=st.sampled_from([0.9, 0.95, 0.99]))
def test_expected_shortfall_is_at_least_var(x, level):
    var, es, k = M.var_es(x, level)
    assert es >= var - 1e-9 and 1 <= k <= x.size


# --- Ledger ---------------------------------------------------------------------------------------


def test_ledger_known_answer_with_partial_fills_and_a_flip():
    led = M.build_ledger(make_fills([
        (0, "Buy", 100.0, 1.0, 0.10, 1),
        (10, "Buy", 102.0, 1.0, 0.10, 2),    # long 2 at 101, 0.10 fee per unit
        (20, "Sell", 103.0, 0.5, 0.05, 3),   # same closing order, two prints
        (30, "Sell", 103.0, 0.5, 0.05, 3),
        (40, "Sell", 99.0, 3.0, 0.30, 4),    # closes 1, flips to short 2 at 99
        (50, "Buy", 98.0, 2.0, 0.20, 5),
    ]))
    t = led.trades
    assert t["order_id"].to_list() == [3, 4, 5]
    assert t["gross_pnl"].to_list() == pytest.approx([2.0, -2.0, 2.0])
    assert t["fees"].to_list() == pytest.approx([0.2, 0.2, 0.4])
    assert t["net_pnl"].to_list() == pytest.approx([1.8, -2.2, 1.6])
    assert t["direction"].to_list() == [1, 1, -1]
    assert t["qty"].to_list() == [1.0, 1.0, 2.0]
    assert t["hold_s"].to_list() == pytest.approx([20.0, 35.0, 10.0])  # average entry at 5 s
    assert t["net_bps"][0] == pytest.approx(1.8 / 101 * 1e4)
    assert led.open.is_empty()


def test_ledger_keeps_strategies_and_symbols_apart():
    led = M.build_ledger(make_fills([(0, "Buy", 10.0, 1.0, 0.0, 1, "a", "X"), (1, "Sell", 11.0, 1.0, 0.0, 2, "b", "X"), (2, "Sell", 12.0, 1.0, 0.0, 3, "a", "Y")]))
    assert led.trades.is_empty() and led.open.height == 3
    assert led.exposure["gross"].to_list() == [10.0, 11.0, 22.0]


fill_lists = st.lists(st.tuples(st.sampled_from(["Buy", "Sell"]), st.integers(90, 110), st.integers(1, 9), st.floats(-0.1, 0.5), st.integers(1, 12),
                                st.sampled_from(["a", "b"]), st.sampled_from(["X", "Y"])), min_size=1, max_size=60)


@given(fill_lists)
@settings(deadline=None, max_examples=150)
def test_ledger_pnl_identity(raw):
    """Closed + open PnL equals cash flow plus the marked position, and every fee is charged exactly once."""
    f = make_fills([(i, s, float(p), q * 0.001, fee, oid * 10 + (s == "Buy"), strat, sym) for i, (s, p, q, fee, oid, strat, sym) in enumerate(raw)])
    led = M.build_ledger(f)
    mark = 103.0
    signed = np.where(f["side"].to_numpy() == "Buy", 1, -1) * f["qty"].to_numpy()
    total = -(signed * f["px"].to_numpy()).sum() + signed.sum() * mark
    still = (led.open["position"] * (mark - led.open["avg_px"])).sum() if led.open.height else 0.0
    assert led.trades["gross_pnl"].sum() + still == pytest.approx(total, abs=1e-9)
    assert led.trades["fees"].sum() + led.open["entry_fees"].sum() == pytest.approx(f["fee"].sum(), abs=1e-9)
    assert (led.trades["hold_s"] >= 0).all() and (led.trades["qty"] > 0).all()


# --- Sharpe ---------------------------------------------------------------------------------------


def test_short_samples_are_refused_with_a_reason():
    m = M.compute_metrics(make_track(np.random.default_rng(0).normal(1, 1, 2 * 1440)))  # two brilliant days
    for k in ("sharpe", "sharpe_naive", "sharpe_daily", "sortino", "calmar", "ann_volatility"):
        assert m[k].value is None and "day" in m[k].note, k
    assert m["net_pnl"].value > 0
    idle = np.zeros(10 * 1440)
    idle[:5] = 1.0
    assert "only 5 bars" in M.compute_metrics(make_track(idle))["sharpe"].note
    assert M.compute_metrics(make_track(np.zeros(10 * 1440)))["sharpe"].value is None


@given(scale=st.floats(0.01, 100), seed=st.integers(0, 50))
@settings(deadline=None, max_examples=15)
def test_ratios_do_not_depend_on_scale(scale, seed):
    x = np.random.default_rng(seed).normal(0.01, 1, 12 * 1440)
    a, b = M.compute_metrics(make_track(x)), M.compute_metrics(make_track(x * scale, capital=10_000 * scale))
    c = M.compute_metrics(make_track(x * scale))  # Sharpe ignores the capital base too
    for k in ("sharpe", "sharpe_naive", "sharpe_daily", "sortino", "calmar", "max_drawdown", "recovery_factor"):
        assert a[k].value == pytest.approx(b[k].value, rel=1e-6), k
    assert c["sharpe"].value == pytest.approx(a["sharpe"].value, rel=1e-6)


def test_naive_sharpe_overstates_under_positive_autocorrelation():
    phi, n = 0.5, 120 * 1440
    e = np.random.default_rng(3).standard_normal(n + 200)
    x = lfilter([1], [1, -phi], e)[200:] + 0.02
    s = M.sharpe_metrics(make_track(x))
    true = 0.02 * (1 - phi) * math.sqrt(365 * 1440)  # mean / long-run standard deviation
    assert s["sharpe"].value == pytest.approx(true, abs=3 * math.sqrt(365 / 120))
    assert s["sharpe_naive"].value / s["sharpe"].value == pytest.approx(math.sqrt((1 + phi) / (1 - phi)), rel=0.05)
    assert s["sharpe"].value == pytest.approx(s["sharpe_daily"].value, rel=0.25)


def test_risk_free_rate_lowers_sharpe_by_rf_over_volatility():
    t = make_track(np.random.default_rng(4).normal(0.05, 2, 20 * 1440))
    a, b = M.compute_metrics(t), M.compute_metrics(t, rf_annual=0.05)
    assert a["sharpe"].value - b["sharpe"].value == pytest.approx(0.05 / a["ann_volatility"].value, rel=1e-6)


# --- The whole set --------------------------------------------------------------------------------

REQUIRED = """sharpe sortino calmar max_drawdown avg_drawdown ann_volatility net_pnl profit_factor win_rate avg_win avg_loss
ev_per_trade recovery_factor turnover exposure_mean tail_ratio_1h var_95_1h es_95_1h net_edge_bps""".split()


def busy_track(days=25, seed=5):
    rng = np.random.default_rng(seed)
    rows, pnl = [], rng.normal(0.02, 1, days * 1440)
    for i in range(400):
        rows += [(i * 3600, "Buy", 100.0, 1.0, 0.02, 2 * i), (i * 3600 + 60, "Sell", 100 + float(rng.normal(0.05, 1)), 1.0, 0.02, 2 * i + 1)]
    return make_track(pnl, fills=make_fills(rows), gross=pnl + 16 / pnl.size)


def test_every_required_metric_is_computed_and_none_is_nan():
    t = busy_track()
    m = M.compute_metrics(t)
    assert all(m[k].value is not None for k in REQUIRED), {k: m[k] for k in REQUIRED if m[k].value is None}
    for k, v in m.items():
        assert (v.value is None and v.note) or math.isfinite(v.value), k
    assert m["turnover"].value == pytest.approx(t.fills["notional"].sum() / 10_000 / 25)
    assert m["gross_edge_bps"].value - m["cost_bps"].value == pytest.approx(m["net_edge_bps"].value)
    assert m["cost_bps"].value == pytest.approx(16 / t.fills["notional"].sum() * 1e4, rel=1e-6)
    assert m["exposure_mean"].value == pytest.approx(0.05) and m["time_in_market"].value == 1.0
    assert m["es_99_1h"].value >= m["var_99_1h"].value >= m["var_95_1h"].value


def test_trade_ratios_known_answer():
    pnl = np.array([3.0, -1.0, 2.0, -1.0])
    m = M._trade_metrics(pnl, pnl)
    assert m["win_rate"].value == 0.5 and m["profit_factor"].value == 2.5
    assert m["avg_win"].value == 2.5 and m["avg_loss"].value == -1.0 and m["ev_per_trade"].value == 0.75
    assert M._trade_metrics(np.array([1.0]), np.array([1.0]))["profit_factor"].value is None
    assert M._trade_metrics(np.empty(0), np.empty(0))["win_rate"].note == "no closed trades"


def test_intervals_bracket_the_estimates():
    t = busy_track()
    m, ci = M.compute_metrics(t), M.metric_intervals(t, n_boot=400)
    for k in ("net_pnl", "sharpe", "sortino", "ann_volatility", "win_rate", "profit_factor", "ev_per_trade", "turnover", "exposure_mean", "var_95_1h", "es_95_1h", "gross_edge_bps"):
        lo, hi = ci[k]
        assert lo <= m[k].value <= hi, k
    assert ci == M.metric_intervals(t, n_boot=400)
    short = make_track(np.random.default_rng(0).normal(1, 1, 1440))
    assert "sharpe" not in M.metric_intervals(short, n_boot=50), "a refused metric must not come back as an interval"


def test_net_pnl_interval_coverage():
    runs, n, drift = 150, 600, 0.05
    hits = 0
    for seed in range(runs):
        ci = M.metric_intervals(make_track(np.random.default_rng(seed).normal(drift, 1, n)), n_boot=200, seed=seed)
        hits += ci["net_pnl"][0] <= drift * n <= ci["net_pnl"][1]
    assert 0.89 < hits / runs < 0.99, hits / runs


# --- Against the market ---------------------------------------------------------------------------


def test_markouts_and_participation_known_answer():
    mid_ns = T0 + np.array([0, 10, 20]) * SECOND_NS
    minutes = T0 + np.array([0, 60]) * MINUTE_NS
    market = MarketSummary("AAA", mid_ns, np.array([100.0, 101.0, 99.0]), minutes, np.array([1000.0, 4000.0]), T0, T0 + 2 * HOUR_NS)
    f = make_fills([(5, "Buy", 99.9, 1.0, 0.0, 1), (5, "Sell", 100.1, 1.0, 0.0, 2), (2 * 3600 - 1, "Buy", 99.0, 1.0, 0.0, 3)])
    k = M.markouts(f, [market], (0.0, 5.0, 15.0))
    assert k[0].tolist() == pytest.approx([0.1 / 99.9 * 1e4, 1.1 / 99.9 * 1e4, -0.9 / 99.9 * 1e4])
    assert k[1, 1] == pytest.approx(-0.9 / 100.1 * 1e4)
    assert k[2, 0] == 0 and np.isnan(k[2, 1]), "no market data after the log ends"
    p = M.participation(f, [market], T0, T0 + 2 * HOUR_NS)
    assert p.by_symbol == {"AAA": pytest.approx((99.9 + 100.1 + 99.0) / 5000)}
    assert p.hourly.tolist() == pytest.approx([0.2, 99.0 / 4000])


def test_markout_intervals_respect_clustering():
    """Fills that share one price move are one observation, not a hundred."""
    rng = np.random.default_rng(6)
    move = rng.standard_normal(200)
    rows = [(m * 60 + j * 0.1, "Buy", 100.0, 1.0, 0.0, m * 100 + j) for m in range(200) for j in range(20)]
    f = make_fills(rows)
    c = M.markout_curve(f, np.repeat(move, 20)[:, None], (1.0,), n_boot=500)
    assert c.mean_bps[0] == pytest.approx(move.mean())
    assert c.hi[0] - c.lo[0] == pytest.approx(2 * 1.96 * move.std() / math.sqrt(200), rel=0.25)

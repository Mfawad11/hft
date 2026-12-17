"""Reads run directories (docs/contracts.md) for the dashboard.

Files are append-only while an engine is running, so CSVs are read incrementally: each poll parses
only complete new lines and folds them into bounded summaries. Memory per run is therefore constant
no matter how long the run is, and a poll costs microseconds once the file has been read.

Nothing here guesses. Anything absent, unparseable or inconsistent becomes None plus a reason.
"""
from __future__ import annotations

import json
import math
import os
import re
import threading
import time
from array import array
from collections import OrderedDict, deque
from pathlib import Path
from typing import Any

import quant

NS = 1_000_000_000
MODES = ("live", "paper", "backtest", "fixture")
RUN_ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}")
NEVER_MS = 365 * 86_400 * 1000
JS_SAFE_INT = 2**53 - 1
FUTURE_TOLERANCE_S = 2.0
ORDERLY_END_S = 5
KILL_FILE = "KILL"


def num(x: Any) -> float | None:
    """A finite number, or None. Booleans are not numbers here."""
    if isinstance(x, bool) or not isinstance(x, (int, float)) or not math.isfinite(x):
        return None
    return x


class CsvTail:
    """Feeds complete lines appended since the last poll into a sink with reset/header/row methods."""

    CHUNK = 1 << 20

    def __init__(self, path: Path, sink: Any):
        self.path, self.sink = path, sink
        self.pos, self.inode, self.have_header = 0, None, False
        self.progress = 0.0  # fraction of the file consumed; 1.0 means all of it
        self.exists = False

    def poll(self, deadline: float) -> None:
        try:
            f = open(self.path, "rb")
        except OSError:
            self.exists = False
            return
        with f:
            self.exists = True
            st = os.fstat(f.fileno())
            if st.st_ino != self.inode or st.st_size < self.pos:  # replaced or truncated: start over
                self.pos, self.inode, self.have_header = 0, st.st_ino, False
                self.sink.reset()
            f.seek(self.pos)
            while True:
                chunk = f.read(self.CHUNK)
                cut = chunk.rfind(b"\n") + 1
                if cut == 0:  # nothing new, or only a partly written line
                    self.progress = 1.0
                    return
                self.pos += cut
                for line in chunk[:cut].decode("utf-8", "replace").splitlines():
                    if not line:
                        continue
                    fields = line.split(",")
                    if self.have_header:
                        self.sink.row(fields)
                    else:
                        self.sink.header(fields)
                        self.have_header = True
                f.seek(self.pos)
                if time.monotonic() > deadline:
                    self.progress = self.pos / max(st.st_size, 1)
                    return


class _Bars:
    """Net PnL at the end of each UTC-aligned bar (k*w, (k+1)*w]. Bars without a sample repeat the
    previous level, so bar PnLs always add up to the total."""

    LIMIT = 50_000

    def __init__(self, width_s: int):
        self.width_s, self.w = width_s, width_s * NS
        self.first, self.level = 0, array("d")
        self.dropped = False  # too many bars: a coarser width serves runs this long

    def add(self, ts: int, pnl: float) -> None:
        if self.dropped:
            return
        k = (ts - 1) // self.w
        if not self.level:
            self.first = k
            self.level.append(pnl)
            return
        new = k - (self.first + len(self.level) - 1)
        if new <= 0:
            self.level[-1] = pnl
        elif len(self.level) + new > self.LIMIT:
            self.level, self.dropped = array("d"), True
        else:
            self.level.extend([self.level[-1]] * (new - 1))
            self.level.append(pnl)

    def pnl(self, t0: int, t1: int, dt: int, complete_only: bool = False) -> list[float]:
        """PnL per bar. The first sample closes an interval that began one sampling step earlier. Only
        the two outer bars can be incomplete (less than 95% inside the sample)."""
        if not self.level:
            return []
        opened = t0 - dt
        lead = self.first - opened // self.w
        x = [0.0] * lead + [b - a for a, b in zip([0.0, *self.level], self.level)]
        if complete_only:
            begin = (self.first - lead) * self.w
            end = begin + len(x) * self.w
            if min(end, t1) - (end - self.w if len(x) > 1 else max(begin, opened)) < 0.95 * self.w:
                x.pop()
            if x and begin + self.w - opened < 0.95 * self.w:
                x.pop(0)
        return x


class EquityLog:
    COLUMNS = ("equity", "realized", "unrealized", "fees", "funding", "gross_exposure", "net_exposure")
    MAX_BUCKETS = 2048
    RECENT = 4096

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self.error: str | None = None
        self.strategies: list[str] = []
        self.rows = self.bad_rows = 0
        self.first_ts = self.last_ts = None
        self.dt: int | None = None
        self.gap_ns = 0
        self.last: list[float] | None = None
        self.capital: float | None = None
        self.accounting_error = 0.0
        self.peak = -math.inf
        self.drawdown = self.max_drawdown = self.max_drawdown_frac = 0.0
        self.max_drawdown_ts: int | None = None
        self.width = NS
        self.buckets: list[list[Any]] = []
        self.recent: deque[list[Any]] = deque(maxlen=self.RECENT)
        self.bars = [_Bars(s) for s in (3600, 900, 300, 60)]

    def header(self, cols: list[str]) -> None:
        need = ("ts_ns",) + self.COLUMNS
        lost = [c for c in need if c not in cols]
        if lost:
            self.error = f"equity.csv has no column {', '.join(lost)}"
            return
        strat = [c for c in cols if c.startswith("pnl_")]
        self.strategies = [c[4:] for c in strat]
        self.ix = [cols.index(c) for c in self.COLUMNS + tuple(strat)]
        self.ix_ts = cols.index("ts_ns")

    def row(self, f: list[str]) -> None:
        if self.error:
            return
        try:
            ts = int(f[self.ix_ts])
            v = [float(f[i]) for i in self.ix]
        except (ValueError, IndexError):
            self.bad_rows += 1
            return
        if not all(map(math.isfinite, v)) or (self.last_ts is not None and ts <= self.last_ts):
            self.bad_rows += 1
            return
        eq = v[0]
        capital = eq - v[1] - v[2] + v[3] + v[4]
        if self.capital is None:
            self.capital = capital
            self.peak = capital  # a loss before the first sample is still a drawdown
            self.first_ts = ts
        self.accounting_error = max(self.accounting_error, abs(capital - self.capital))
        self.peak = max(self.peak, eq)
        self.drawdown = self.peak - eq
        if self.drawdown > self.max_drawdown:
            self.max_drawdown, self.max_drawdown_ts = self.drawdown, ts
        if self.peak > 0:
            self.max_drawdown_frac = max(self.max_drawdown_frac, self.drawdown / self.peak)
        if self.last_ts is not None:
            if self.dt is None:
                self.dt = ts - self.last_ts
            if ts - self.last_ts > 3 * self.dt:
                self.gap_ns += ts - self.last_ts
        for bar in self.bars:
            bar.add(ts, eq - self.capital)
        self._update_buckets(ts, eq, v)
        self.last_ts, self.last = ts, v
        self.rows += 1

    @property
    def days(self) -> float:
        return (self.last_ts - self.first_ts + (self.dt or 0)) / NS / 86_400 if self.rows else 0.0

    def bar(self, at_least: int = 0, finest: bool = False) -> _Bars | None:
        """The finest usable width, or the coarsest one that has more than `at_least` bars."""
        usable = [b for b in self.bars if not b.dropped and b.w >= (self.dt or 0)]  # coarse to fine
        if finest:
            return usable[-1] if usable else None
        return next((b for b in usable if len(b.level) > at_least), usable[-1] if usable else None)

    # Bucket / recent row layout: index, ts, last, min, max, deepest drawdown, then v[1:]
    def _update_buckets(self, ts: int, eq: float, v: list[float]) -> None:
        b = [(ts - self.first_ts) // self.width, ts, eq, eq, eq, self.drawdown, *v[1:]]
        self.recent.append(b.copy())
        if self.buckets and self.buckets[-1][0] == b[0]:
            self.buckets[-1] = self._merge(self.buckets[-1], b)
            return
        self.buckets.append(b)
        while len(self.buckets) > self.MAX_BUCKETS:
            self.width *= 2
            out: list[list[Any]] = []
            for x in self.buckets:
                x[0] //= 2
                if out and out[-1][0] == x[0]:
                    out[-1] = self._merge(out[-1], x)
                else:
                    out.append(x)
            self.buckets = out

    @staticmethod
    def _merge(a: list[Any], b: list[Any]) -> list[Any]:
        b[3], b[4], b[5] = min(a[3], b[3]), max(a[4], b[4]), max(a[5], b[5])
        return b

    def series(self, window_s: float | None, points: int) -> dict[str, Any]:
        """Column arrays for charting. Buckets keep their extremes, so a spike is never averaged away."""
        rows: list[list[Any]] = list(self.buckets)
        if window_s and self.last_ts is not None:
            start = self.last_ts - int(window_s * NS)
            if self.recent[0][1] <= start or self.recent[0][1] == self.first_ts:
                rows = list(self.recent)
            rows = [r for r in rows if r[1] >= start]
        step = -(-len(rows) // max(points, 2)) or 1
        out: list[list[Any]] = []
        for i in range(0, len(rows), step):
            acc = rows[i].copy()
            for r in rows[i + 1:i + step]:
                acc = self._merge(acc, r.copy())
            out.append(acc)
        names = ["equity", "equity_min", "equity_max", "drawdown", *self.COLUMNS[1:]]
        cols: dict[str, Any] = {"ts_ms": [r[1] // 1_000_000 for r in out]}
        for j, name in enumerate(names):
            cols[name] = [r[2 + j] for r in out]
        base = 2 + len(names)
        cols["strategies"] = {s: [r[base + j] for r in out] for j, s in enumerate(self.strategies)}
        return {"capital": self.capital, "rows": self.rows, "first_ms": self.first_ts and self.first_ts // 1_000_000,
                "last_ms": self.last_ts and self.last_ts // 1_000_000, "columns": cols}


class FillsLog:
    """Fill statistics. A trade is everything one closing order realises against the average entry of
    its strategy, net of entry and exit fees. Partial fills of one order are one decision."""

    RECENT = 50
    OPEN_ORDERS = 512  # closing orders that may still receive fills; older ones are folded into totals
    NEED = ("recv_ns", "symbol", "side", "px", "qty", "fee", "maker", "strategy", "order_id", "position_after")

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self.error: str | None = None
        self.n = self.bad_rows = self.position_mismatches = 0
        self.started_flat = True
        self.by_strategy: dict[str, int] = {}
        self.recent: deque[dict[str, Any]] = deque(maxlen=self.RECENT)
        self.net: dict[str, float] = {}                         # symbol -> position of all strategies
        self.books: dict[tuple[str, str], list[float]] = {}     # position, average price, entry fee per unit
        self.closing: OrderedDict[tuple[str, str, str], float] = OrderedDict()
        self.totals = [0, 0, 0.0, 0.0]                          # trades, wins, gross win, gross loss

    def header(self, cols: list[str]) -> None:
        lost = [c for c in self.NEED if c not in cols]
        if lost:
            self.error = f"fills.csv has no column {', '.join(lost)}"
            return
        self.ix = {c: cols.index(c) for c in self.NEED}

    def row(self, f: list[str]) -> None:
        if self.error:
            return
        ix = self.ix
        try:
            ts, px, qty = int(f[ix["recv_ns"]]), float(f[ix["px"]]), float(f[ix["qty"]])
            fee, after = float(f[ix["fee"]]), float(f[ix["position_after"]])
            sym, side, maker, strat, order = (f[ix[c]] for c in ("symbol", "side", "maker", "strategy", "order_id"))
        except (ValueError, IndexError):
            self.bad_rows += 1
            return
        if side not in ("Buy", "Sell") or not all(map(math.isfinite, (px, qty, fee, after))) or qty <= 0:
            self.bad_rows += 1
            return
        self.n += 1
        self.by_strategy[strat] = self.by_strategy.get(strat, 0) + 1
        self.recent.append({"ts_ns": ts, "symbol": sym, "side": side, "px": px, "qty": qty, "fee": fee,
                            "maker": maker == "1", "strategy": strat})
        signed = qty if side == "Buy" else -qty
        tolerance = 1e-6 * max(1.0, abs(after), qty)
        if sym not in self.net:
            self.net[sym] = after - signed
            self.started_flat &= abs(after - signed) <= tolerance
        self.net[sym] += signed
        if abs(self.net[sym] - after) > tolerance:
            self.position_mismatches += 1
            self.net[sym] = after
        self._trade(strat, sym, order, signed, px, fee / qty)

    def _trade(self, strat: str, sym: str, order: str, signed: float, px: float, fee_rate: float) -> None:
        book = self.books.setdefault((strat, sym), [0.0, 0.0, 0.0])
        pos, avg, unit_fee = book
        qty = abs(signed)
        if pos * signed >= 0:  # opens or adds
            w = qty / (abs(pos) + qty)
            book[:] = pos + signed, avg + (px - avg) * w, unit_fee + (fee_rate - unit_fee) * w
            return
        closed, key = min(qty, abs(pos)), (strat, sym, order)
        self.closing[key] = self.closing.get(key, 0.0) + closed * (math.copysign(px - avg, (px - avg) * pos) - unit_fee - fee_rate)
        if len(self.closing) > self.OPEN_ORDERS:
            self._count(self.totals, self.closing.popitem(last=False)[1])
        rest = pos + signed
        if abs(rest) <= 1e-9 * qty:
            book[:] = 0.0, 0.0, 0.0
        elif rest * pos < 0:  # flipped: the remainder opens a new position
            book[:] = rest, px, fee_rate
        else:
            book[0] = rest

    @staticmethod
    def _count(t: list[Any], pnl: float) -> None:
        t[0] += 1
        t[1] += pnl > 0
        t[2] += max(pnl, 0.0)
        t[3] -= min(pnl, 0.0)

    def stats(self) -> dict[str, quant.Metric]:
        t = self.totals.copy()
        for pnl in self.closing.values():
            self._count(t, pnl)
        n, wins, gain, loss = t
        if n < quant.MIN_TRADES:
            m = quant.missing(f"needs {quant.MIN_TRADES} closing orders, have {n}", n)
            return {"win_rate": m, "profit_factor": m, "expectancy": m}
        p = wins / n
        return {
            "win_rate": quant.ok(p, n, std_error=math.sqrt(p * (1 - p) / n)),
            "profit_factor": quant.ok(gain / loss, n) if loss > 0 else quant.missing("no losing trade yet, the ratio is undefined", n),
            "expectancy": quant.ok((gain - loss) / n, n, average_win=gain / wins if wins else None,
                                   average_loss=-loss / (n - wins) if wins < n else None),
        }


class JsonFile:
    """load_json with a memory: parses again only when the file was replaced or modified."""

    def __init__(self, path: Path):
        self.path, self.sig = path, None
        self.result: tuple[dict[str, Any] | None, str | None] = (None, None)

    def load(self) -> tuple[dict[str, Any] | None, str | None]:
        try:
            st = os.stat(self.path)
            sig = (st.st_ino, st.st_mtime_ns, st.st_size)
        except OSError:
            sig = None
        if sig is None or sig != self.sig:
            self.sig, self.result = sig, load_json(self.path)
        return self.result


def load_json(path: Path) -> tuple[dict[str, Any] | None, str | None]:
    """(object, None) or (None, reason). NaN and Infinity are not JSON; they become null."""
    try:
        text = path.read_text("utf-8")
    except FileNotFoundError:
        return None, f"{path.name} does not exist"
    except (OSError, UnicodeDecodeError) as e:
        return None, f"{path.name} is unreadable: {e.__class__.__name__}"
    try:
        obj = json.loads(text, parse_constant=lambda _: None)
    except (json.JSONDecodeError, RecursionError) as e:
        return None, f"{path.name} is not valid JSON: {e}"
    return (obj, None) if isinstance(obj, dict) else (None, f"{path.name} is not a JSON object")


def _without_placeholders(state: dict[str, Any]) -> dict[str, Any]:
    """The engine fills fields that have no value with 0: quotes of an invalid book, the average price
    of a flat position, the mark before the first quote. Those become None. A book that was never
    received has an age since 1970."""
    def clean(x: Any, *rules: tuple[str, Any]) -> Any:
        return {**x, **{k: None for k, gone in rules if k in x and gone(x)}} if isinstance(x, dict) else x

    def each(parent: Any, key: str, *rules: tuple[str, Any]) -> Any:
        return {**parent, key: [clean(i, *rules) for i in parent[key]]} if isinstance(parent, dict) and isinstance(parent.get(key), list) else parent

    unquoted = lambda m: m.get("book_valid") is False  # noqa: E731
    state = each(state, "market", ("bid", unquoted), ("ask", unquoted), ("spread_bps", unquoted),
                 ("age_ms", lambda m: (num(m["age_ms"]) or 0) > NEVER_MS))
    return {**state, "trading": each(state.get("trading"), "positions", ("avg_px", lambda p: not p["avg_px"]), ("mark", lambda p: not p["mark"]))}


def js_safe(x: Any, key: str = "") -> Any:
    """Order ids can exceed 2**53 and would be silently rounded by JavaScript: send them as text.
    Timestamps keep their type; sub-microsecond rounding does not matter for display."""
    if isinstance(x, dict):
        return {str(k): js_safe(v, str(k)) for k, v in x.items()}
    if isinstance(x, list):
        return [js_safe(v, key) for v in x]
    if isinstance(x, int) and not isinstance(x, bool) and abs(x) > JS_SAFE_INT and not key.endswith("_ns"):
        return str(x)
    return None if isinstance(x, float) and not math.isfinite(x) else x


class RunData:
    def __init__(self, path: Path, stale_after_s: float):
        self.path, self.id, self.stale_after_s = path, path.name, stale_after_s
        self.lock = threading.Lock()
        self.equity, self.fills = EquityLog(), FillsLog()
        self.tails = [CsvTail(path / "equity.csv", self.equity), CsvTail(path / "fills.csv", self.fills)]
        self.files = JsonFile(path / "meta.json"), JsonFile(path / "state.json")
        self.meta: dict[str, Any] = {}
        self.meta_error: str | None = None
        self.state: dict[str, Any] | None = None  # last good state
        self.raw: dict[str, Any] | None = None
        self.state_error: str | None = None
        self.quant_key: Any = None
        self.quant_cache: dict[str, Any] = {}

    def refresh(self, budget_s: float = 1.0) -> None:
        self.refresh_state()
        deadline = time.monotonic() + budget_s
        for t in self.tails:
            t.poll(deadline)

    def refresh_state(self) -> None:
        meta, self.meta_error = self.files[0].load()
        self.meta = meta or {}
        state, err = self.files[1].load()
        if state is not None:
            if state.get("schema") != 1:
                state, err = None, f"state.json has schema {state.get('schema')!r}, this dashboard reads schema 1"
            elif not num(state.get("ts_ns")) or state["ts_ns"] <= 0:
                state, err = None, "state.json has no valid ts_ns, its age is unknown"
        self.state_error = err
        if state is not None:
            self.state = _without_placeholders(state) if state is not self.raw else self.state
            self.raw = state
        elif err and "does not exist" in err:
            self.state = None

    # A run that cannot say what it is, or contradicts itself, is treated as real money.
    def mode(self) -> tuple[str, str | None]:
        seen = {name: src.get("mode") for name, src in (("meta.json", self.meta), ("state.json", self.state or {}))
                if src.get("mode") is not None}
        valid = {m for m in seen.values() if m in MODES}
        if len(valid) == 1 and len(valid) == len(set(map(str, seen.values()))):
            return valid.pop(), None
        if not seen:
            return "unknown", "neither meta.json nor state.json names a mode"
        said = ", ".join(f"{k} says {v!r}" for k, v in seen.items())
        return ("live" if "live" in valid else "unknown"), f"mode is inconsistent: {said}"

    def freshness(self, now_ns: int) -> dict[str, Any]:
        """status: running | stale | finished | no_state"""
        mode, _ = self.mode()
        end = num(self.meta.get("end_ns"))
        if self.state is None:
            if mode == "backtest":
                return {"status": "finished", "age_s": None, "reason": None}
            return {"status": "no_state", "age_s": None, "reason": self.state_error}
        age = (now_ns - self.state["ts_ns"]) / NS
        out = {"status": "running", "age_s": age, "reason": None}
        if self.state_error:
            out.update(status="stale", reason=self.state_error)
        elif age < -FUTURE_TOLERANCE_S:
            out.update(status="stale", reason=f"state is dated {-age:.1f} s in the future, check the clocks")
        elif age > self.stale_after_s:
            # Finished only if the last state coincides with the recorded end. An end_ns far from it
            # (say, a planned end) must not disguise a crash as an orderly stop.
            if mode == "backtest" or (end and abs(end - self.state["ts_ns"]) <= ORDERLY_END_S * NS):
                out.update(status="finished")
            else:
                out.update(status="stale", reason="the engine has stopped updating state.json")
        return out

    def progress(self) -> float:
        return min((t.progress for t in self.tails if t.exists), default=1.0)

    def quant(self, risk_free: float) -> dict[str, Any]:
        """Statistics change once per completed bar, so they are recomputed only then. The drawdown is
        a running maximum and always current."""
        eq, fl, (te, tf) = self.equity, self.fills, self.tails
        bar = eq.bar(finest=True)
        key = (te.exists, te.progress >= 1, eq.error, eq.rows > 1, bar and (bar.w, bar.first, len(bar.level)),
               tf.exists, tf.progress >= 1, fl.error, fl.n, risk_free)
        if key != self.quant_key:
            self.quant_key, self.quant_cache = key, self._quant(bar, risk_free)
        out = dict(self.quant_cache)
        if te.exists and not eq.error and te.progress >= 1 and eq.rows:
            out["max_drawdown"] = quant.ok(eq.max_drawdown, eq.rows, fraction=eq.max_drawdown_frac, ts_ns=eq.max_drawdown_ts)
        return out

    def _quant(self, bar: _Bars | None, risk_free: float) -> dict[str, Any]:
        eq, fl, (te, tf) = self.equity, self.fills, self.tails
        why = ("equity.csv does not exist" if not te.exists else eq.error if eq.error
               else f"still reading equity.csv ({te.progress:.0%})" if te.progress < 1
               else "equity.csv has fewer than two rows" if eq.rows < 2 else None)
        if why or bar is None:
            why = why or "equity is sampled less than once an hour"
            out: dict[str, Any] = {k: quant.missing(why) for k in ("sharpe", "sortino", "calmar", "volatility", "max_drawdown",
                                                                  "value_at_risk", "expected_shortfall")}
            out["histogram"] = {"reason": why, "n": 0}
        else:
            span = (eq.first_ts, eq.last_ts, eq.dt)
            out = quant.ratios(bar.pnl(*span), bar.width_s, eq.days, eq.capital, eq.last[0] - eq.capital, eq.max_drawdown_frac, risk_free)
            out |= quant.tail_risk(eq.bars[0].pnl(*span, complete_only=True), eq.capital)
            wide = eq.bar(at_least=100)  # a histogram is descriptive, so its horizon may follow the sample
            out["histogram"] = quant.histogram([p / eq.capital for p in wide.pnl(*span, complete_only=True)], wide.width_s)
        if not tf.exists or fl.error or tf.progress < 1:
            m = quant.missing(fl.error or ("still reading fills.csv" if tf.exists else "fills.csv does not exist"))
            return out | {"win_rate": m, "profit_factor": m, "expectancy": m}
        return out | fl.stats()

    def warnings(self) -> list[str]:
        out = []
        _, conflict = self.mode()
        if conflict:
            out.append(conflict)
        eq, fl = self.equity, self.fills
        if eq.accounting_error > max(0.05, 1e-6 * abs(eq.capital or 0)):
            out.append(f"equity.csv does not add up: equity differs from capital + realised + unrealised - fees - funding by up to {eq.accounting_error:.2f} USDT")
        if eq.gap_ns:
            out.append(f"equity.csv has gaps of {eq.gap_ns / NS / 60:.0f} minutes in total, during which the engine was not recording")
        if not fl.started_flat:
            out.append("the run began with a position whose entry price is unknown, so its first trades are misvalued")
        if eq.bad_rows:
            out.append(f"{eq.bad_rows} rows of equity.csv were skipped (malformed, non-finite or out of order)")
        if fl.bad_rows:
            out.append(f"{fl.bad_rows} rows of fills.csv were skipped (malformed)")
        if fl.position_mismatches:
            out.append(f"fills.csv positions do not follow from its fills in {fl.position_mismatches} places")
        out += [e for e in (eq.error, fl.error) if e]
        return out

    def recorded_state(self) -> dict[str, Any]:
        """State-shaped view of a run that has no state.json (a backtest). Parts that were never
        recorded are None, so the page shows them as unavailable instead of as zero."""
        eq, fl = self.equity, self.fills
        v = eq.last
        trading: dict[str, Any] = {"fills": fl.n if self.tails[1].exists else None, "positions": None, "orders": None,
                                   "recent_fills": list(reversed(fl.recent)) if self.tails[1].exists else None}
        for i, name in enumerate(("equity", "realized", "unrealized", "fees", "funding")):
            trading[name] = v[i] if v else None
        trading["capital"] = eq.capital
        n = len(EquityLog.COLUMNS)
        strategies = [{"name": s, "pnl": v[n + i] if v else None, "fills": fl.by_strategy.get(s, 0), "enabled": None}
                      for i, s in enumerate(eq.strategies)]
        latency, _ = load_json(self.path / "latency.json")
        return {"ts_ns": eq.last_ts, "started_ns": eq.first_ts, "config_hash": self.meta.get("config_hash"), "trading": trading,
                "strategies": strategies, "risk": None, "latency": latency, "market": None, "feed": None}

    def kill_status(self) -> dict[str, Any]:
        try:
            at = os.stat(self.path / KILL_FILE).st_mtime_ns
        except OSError:
            return {"requested": False, "requested_ns": None, "acknowledged": False}
        s = self.state or {}
        halted = (s.get("risk") or {}).get("state") == "Halted"
        return {"requested": True, "requested_ns": at, "acknowledged": halted and s.get("ts_ns", 0) >= at}

    def request_kill(self, detail: dict[str, Any]) -> bool:
        """Creates the KILL file. Returns False if one already existed. The content is complete before
        the name appears, because the engine may look at any moment."""
        tmp = self.path / f".{KILL_FILE}.{os.getpid()}.{threading.get_ident()}"
        with open(tmp, "x", encoding="utf-8") as f:
            json.dump(detail, f)
            f.write("\n")
            f.flush()
            os.fsync(f.fileno())
        try:
            os.link(tmp, self.path / KILL_FILE)  # fails if the target exists, unlike rename
            return True
        except FileExistsError:
            return False
        finally:
            os.unlink(tmp)


class RunStore:
    """All runs under one root directory. Run ids come from URLs, so they are validated, never joined
    blindly.

    Two views of a run: `head` knows only meta.json and state.json and is kept for every run; `get`
    also holds the parsed CSV summaries (a few MB for a long run) and is kept for the last few used.
    """

    KEEP = 8
    CRASH_INTEREST_S = 86_400  # an engine that died within this time still outranks finished runs

    def __init__(self, root: Path, pinned: str | None = None, stale_after_s: float = 5.0):
        self.root, self.pinned, self.stale_after_s = root, pinned, stale_after_s
        self.full: OrderedDict[str, RunData] = OrderedDict()
        self.heads: dict[str, RunData] = {}
        self.lock = threading.Lock()

    def ids(self) -> list[str]:
        try:
            with os.scandir(self.root) as it:
                found = [e.name for e in it if e.is_dir(follow_symlinks=False) and RUN_ID.fullmatch(e.name)]
        except OSError:
            return []
        return sorted(found)

    def _path(self, run_id: str) -> Path | None:
        if not RUN_ID.fullmatch(run_id):
            return None
        path = self.root / run_id
        try:
            if path.is_symlink() or not path.is_dir() or path.resolve().parent != self.root.resolve():
                return None
        except OSError:
            return None
        return path

    def get(self, run_id: str) -> RunData | None:
        path = self._path(run_id)
        if path is None:
            return None
        with self.lock:
            run = self.full.pop(run_id, None) or RunData(path, self.stale_after_s)
            self.full[run_id] = run
            while len(self.full) > self.KEEP:
                self.full.popitem(last=False)
            return run

    def scan(self, now_ns: int) -> list[dict[str, Any]]:
        """Mode and freshness of every run; two stat calls per run unless something changed."""
        ids = self.ids()
        out = []
        with self.lock:
            self.heads = {i: self.heads.get(i) or RunData(self.root / i, self.stale_after_s) for i in ids}
            for rid, run in self.heads.items():
                run.refresh_state()
                f = run.freshness(now_ns)
                last = (run.state or {}).get("ts_ns") or num(run.meta.get("end_ns")) or num(run.meta.get("start_ns")) or 0
                out.append({"id": rid, "mode": run.mode()[0], "status": f["status"], "age_s": f["age_s"], "last_ns": last})
        return out

    def default_id(self, now_ns: int) -> str | None:
        """The pinned run, else the one that most needs watching: running engines (live first), then
        live or paper engines that died recently, then whatever is newest."""
        if self.pinned:
            return self.pinned
        importance = {"live": 3, "unknown": 2, "paper": 1}

        def rank(r: dict[str, Any]) -> tuple[Any, ...]:
            weight = importance.get(r["mode"], 0)
            running = r["status"] == "running"
            crashed = r["status"] == "stale" and weight > 0 and now_ns - r["last_ns"] < self.CRASH_INTEREST_S * NS
            return running, crashed, weight if running or crashed else 0, r["last_ns"]

        return max(self.scan(now_ns), key=rank, default={"id": None})["id"]

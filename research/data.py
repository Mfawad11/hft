"""Readers for binary event logs, feature dumps and run directories.

Event log (include/hft/md/message.hpp, event_log.hpp): a 64-byte file header, then records of
32 + 8 * (n_bids + n_asks) bytes, 8-byte aligned. Files are memory-mapped and processed in windows,
so peak memory follows the size of the output, not of the file.

Record boundaries form a linked list: each header says where the next record starts. Following it in
a Python loop costs 1-2 us per record (2 s for an ADA day, 7 s for a BTC day). Instead, each window
marks every word that looks like a header and then checks that the marks are exactly the chain that
starts at the window's known first record. That check is a proof by induction, not a heuristic: when
it holds, the marks are the records. When it fails, the window is walked with the loop.
"""
from __future__ import annotations

import json
from collections.abc import Iterator
from dataclasses import dataclass
from pathlib import Path
from typing import NamedTuple

import numpy as np
import polars as pl

ROOT = Path(__file__).resolve().parent.parent
SECOND_NS = 1_000_000_000
MINUTE_NS = 60 * SECOND_NS
HOUR_NS = 3600 * SECOND_NS
DAY_NS = 24 * HOUR_NS

SNAPSHOT, DELTA, TRADE, BBO, DISCONNECT = 1, 2, 3, 4, 5
_AGGRESSOR_SELL, _RPI = 1, 2
_FILE_HEADER = np.dtype([("magic", "S8"), ("symbol", "S24"), ("tick", "<f8"), ("lot", "<f8"), ("n_records", "<u8"), ("reserved", "<u8")])
_HEADER_WORDS = 4  # a record header is four 8-byte words; word 3 packs counts, type, instrument, flags


class Trades(NamedTuple):
    exch_ns: np.ndarray  # int64
    px: np.ndarray       # int32 ticks
    qty: np.ndarray      # uint32 lots
    sell: np.ndarray     # bool: the taker was the seller
    rpi: np.ndarray      # bool: executed against a hidden retail-only order


class Bbo(NamedTuple):
    """Best bid and offer after each book message. Prices are 0 while the book is invalid."""
    exch_ns: np.ndarray
    pub_ns: np.ndarray
    bid_px: np.ndarray   # int32 ticks
    bid_qty: np.ndarray  # uint32 lots
    ask_px: np.ndarray
    ask_qty: np.ndarray

    def mid_ticks(self) -> np.ndarray:
        mid = 0.5 * (self.bid_px.astype(np.float64) + self.ask_px)
        mid[self.bid_px == 0] = np.nan
        return mid

    def changes(self, price_only: bool = False) -> Bbo:
        """Keeps the first row and every row whose quote (or only its price) differs from the previous one."""
        cols = (self.bid_px, self.ask_px) if price_only else (self.bid_px, self.ask_px, self.bid_qty, self.ask_qty)
        keep = np.zeros(self.exch_ns.size, dtype=bool)
        keep[:1] = True
        for c in cols:
            keep[1:] |= c[1:] != c[:-1]
        return Bbo(*(c[keep] for c in self))


class _Records(NamedTuple):
    at: np.ndarray  # word offset of each record
    n_bids: np.ndarray
    n_asks: np.ndarray
    type: np.ndarray
    flags: np.ndarray


@dataclass
class _BookState:
    """Carried between windows: the live levels, or an invalid book awaiting a snapshot."""
    levels: tuple[tuple[np.ndarray, np.ndarray], ...] = ()  # per side: price keys, quantities
    seq: int = 0
    valid: bool = False


class EventLog:
    def __init__(self, path: str | Path):
        self.path = Path(path)
        size = self.path.stat().st_size
        if size < _FILE_HEADER.itemsize or size % 8:
            raise ValueError(f"{path}: not an event log (size {size})")
        self.words = np.memmap(self.path, dtype="<u8", mode="r")
        h = np.frombuffer(self.words[:8].tobytes(), dtype=_FILE_HEADER)[0]
        if h["magic"] != b"HFTLOG1":
            raise ValueError(f"{path}: bad magic {h['magic']!r}")
        self.symbol = h["symbol"].decode()
        self.tick, self.lot, self.n_records = float(h["tick"]), float(h["lot"]), int(h["n_records"])

    def _walk(self, pos: int, stop: int) -> np.ndarray:
        words, end, out = memoryview(self.words), self.words.size, []
        while pos < stop:
            if pos + _HEADER_WORDS > end:
                raise ValueError(f"{self.path}: truncated record header")
            out.append(pos)
            h = words[pos + 3]
            pos += _HEADER_WORDS + (h & 0xFFFF) + ((h >> 16) & 0xFFFF)
        return np.array(out, dtype=np.int64)

    def _records(self, window: int = 1 << 21) -> Iterator[_Records]:
        """Batches of consecutive records; `window` is in 8-byte words (16 MB by default)."""
        end, pos, seen = self.words.size, 8, 0
        slack = np.uint64(2 * DAY_NS)
        while pos < end:
            w = np.asarray(self.words[pos : pos + window])
            lo, hi = w[0] - min(slack, w[0]), w[0] + slack
            stamp = (w >= lo) & (w <= hi)
            at = np.flatnonzero(stamp[:-3] & stamp[1:-2]) if w.size > 3 else np.empty(0, np.int64)
            h = w[at + 3]
            kind = (h >> 32) & 0xFF
            ok = (kind >= SNAPSHOT) & (kind <= DISCONNECT) & (h >> 56 == 0)
            at, h = at[ok], h[ok]
            length = _HEADER_WORDS + (h & 0xFFFF).astype(np.int64) + ((h >> 16) & 0xFFFF).astype(np.int64)
            if at.size == 0 or at[0] != 0 or (at[1:] != at[:-1] + length[:-1]).any():
                at = self._walk(pos, min(pos + window, end)) - pos
                h = self.words[at + pos + 3]
                length = _HEADER_WORDS + (h & 0xFFFF).astype(np.int64) + ((h >> 16) & 0xFFFF).astype(np.int64)
            batch = at + pos
            pos = int(batch[-1] + length[-1])
            if pos > end:
                raise ValueError(f"{self.path}: truncated record")
            seen += batch.size
            yield _Records(batch, (h & 0xFFFF).astype(np.int64), ((h >> 16) & 0xFFFF).astype(np.int64),
                           ((h >> 32) & 0xFF).astype(np.uint8), ((h >> 48) & 0xFF).astype(np.uint8))
        if seen != self.n_records:
            raise ValueError(f"{self.path}: header promises {self.n_records} records, found {seen}")

    def trades(self) -> Trades:
        parts = []
        for r in self._records():
            s = r.type == TRADE
            at, flags = r.at[s], r.flags[s]
            px, qty = _unpack(self.words[at + _HEADER_WORDS])
            parts.append(Trades(self.words[at].astype(np.int64), px, qty, (flags & _AGGRESSOR_SELL) != 0, (flags & _RPI) != 0))
        return Trades(*map(np.concatenate, zip(*parts))) if parts else Trades(*(np.empty(0, t) for t in ("i8", "i4", "u4", bool, bool)))

    def bbo(self) -> Bbo:
        """One row per book message, with the same validity rules as the C++ L2Book."""
        state, parts = _BookState(), []
        for r in self._records():
            s = r.type != TRADE
            if not s.any():
                continue
            r = _Records(*(a[s] for a in r))
            if (r.type == BBO).all():
                bid, ask = _unpack(self.words[r.at + _HEADER_WORDS]), _unpack(self.words[r.at + _HEADER_WORDS + 1])
                quotes = (*bid, *ask)
            elif (r.type == BBO).any():
                raise ValueError(f"{self.path}: mixes full-depth and top-of-book messages")
            else:
                quotes = self._replay(r, state)
            parts.append(Bbo(self.words[r.at].astype(np.int64), self.words[r.at + 1].astype(np.int64), *quotes))
        if not parts:
            return Bbo(*(np.empty(0, t) for t in ("i8", "i8", "i4", "u4", "i4", "u4")))
        return Bbo(*map(np.concatenate, zip(*parts)))

    def _replay(self, r: _Records, state: _BookState) -> tuple[np.ndarray, ...]:
        n = r.at.size
        out = (np.zeros(n, np.int32), np.zeros(n, np.uint32), np.zeros(n, np.int32), np.zeros(n, np.uint32))
        seq = self.words[r.at + 2].astype(np.int64)
        cuts = np.flatnonzero((r.type == SNAPSHOT) | (r.type == DISCONNECT))
        for a, b in zip(np.r_[0, cuts], np.r_[cuts, n]):
            if a == b:
                continue
            if r.type[a] == SNAPSHOT:
                state.levels, state.seq, state.valid = (), int(seq[a]) - 1, True
            elif r.type[a] == DISCONNECT:
                state.valid = False
            if not state.valid:
                continue
            # Duplicates are ignored; the first gap invalidates the book until the next snapshot.
            before = np.r_[state.seq, np.maximum(np.maximum.accumulate(seq[a:b]), state.seq)[:-1]]
            gap = np.flatnonzero(seq[a:b] > before + 1)
            stop = int(a + gap[0]) if gap.size else int(b)
            if stop > a:
                fresh = seq[a:stop] > before[: stop - a]
                sides = self._segment(r, int(a), stop, fresh, state)
                (bid, bid_qty), (neg_ask, ask_qty) = sides
                bad = np.flatnonzero((bid_qty == 0) | (ask_qty == 0) | (bid >= -neg_ask))
                good = int(bad[0]) if bad.size else stop - int(a)
                for dst, src in zip(out, (bid, bid_qty, -neg_ask, ask_qty)):
                    dst[a : a + good] = src[:good]
                state.valid = good == stop - a
                state.seq = int(max(state.seq, seq[a:stop].max()))
            if gap.size:
                state.valid = False
        return out

    def _segment(self, r: _Records, a: int, b: int, fresh: np.ndarray, state: _BookState) -> list[tuple[np.ndarray, np.ndarray]]:
        """Best price key and its quantity after each message in [a, b), per side."""
        n_bids = np.where(fresh, r.n_bids[a:b], 0)
        count = np.where(fresh, r.n_bids[a:b] + r.n_asks[a:b], 0)
        rank = np.arange(count.sum()) - np.repeat(np.cumsum(count) - count, count)  # index within the message
        px, qty = _unpack(self.words[np.repeat(r.at[a:b] + _HEADER_WORDS, count) + rank])
        msg = np.repeat(np.arange(b - a), count)
        ask = rank >= np.repeat(n_bids, count)
        best, levels = [], []
        for side, sel in enumerate((~ask, ask)):
            key, m, q = px[sel].astype(np.int64) * (1 - 2 * side), msg[sel], qty[sel]
            if state.levels:  # levels alive before this window act as updates preceding message 0
                old_key, old_qty = state.levels[side]
                key, m, q = np.r_[old_key, key], np.r_[np.zeros(old_key.size, np.int64), m], np.r_[old_qty, q]
            res, alive = _best_level(key, m, q, b - a)
            best.append(res)
            levels.append(alive)
        state.levels = tuple(levels)
        return best


def _unpack(level_words: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    w = np.ascontiguousarray(level_words)
    return (w & 0xFFFFFFFF).astype(np.uint32).view(np.int32), (w >> 32).astype(np.uint32)


def _best_level(key: np.ndarray, msg: np.ndarray, qty: np.ndarray, n: int):
    """Highest key with positive quantity after each of n messages, without a sequential replay.

    Each price is alive on intervals of message indices. Painting those intervals in ascending price
    order leaves the best alive price on top. Only births and deaths of a level create intervals, so
    the Python loop is short although there are millions of updates.
    """
    none = np.iinfo(np.int64).min
    best, best_qty = np.full(n, none), np.zeros(n, np.uint32)
    if key.size == 0:
        return (np.zeros(n, np.int64), best_qty), (key, qty)
    base = key.min()
    rank = (key - base) * n + msg
    order = np.argsort(rank, kind="stable")
    key, msg, qty, rank = key[order], msg[order], qty[order], rank[order]
    alive = qty > 0
    same_price = key[1:] == key[:-1]
    was_alive = np.r_[False, alive[:-1] & same_price]
    flip = np.flatnonzero(alive != was_alive)
    f_key, f_msg, birth = key[flip], msg[flip], alive[flip]
    until = np.full(flip.size, n)
    paired = np.flatnonzero(f_key[1:] == f_key[:-1])
    until[paired] = f_msg[paired + 1]
    for lo, hi, k in zip(f_msg[birth].tolist(), until[birth].tolist(), f_key[birth].tolist()):
        best[lo:hi] = k
    have = np.flatnonzero(best != none)
    best_qty[have] = qty[np.searchsorted(rank, (best[have] - base) * n + have, side="right") - 1]
    last = np.r_[~same_price, True] & alive
    return (np.where(best == none, 0, best), best_qty), (key[last], qty[last])


class MarketSummary(NamedTuple):
    """What evaluation needs from one symbol-day: the mid and the traded volume."""
    symbol: str
    mid_ns: np.ndarray           # exchange time of each mid change
    mid: np.ndarray              # price units, NaN while the book is invalid
    minute_ns: np.ndarray        # start of each UTC minute with trades
    minute_notional: np.ndarray  # quote currency, excluding RPI prints, which no visible order can receive
    first_ns: int
    last_ns: int


def market_summary(path: str | Path, cache_dir: str | Path | None = ROOT / "data/cache") -> MarketSummary:
    """Summary of an event log, cached because extraction takes seconds per file."""
    path = Path(path)
    st = path.stat()
    cache = Path(cache_dir) / f"{path.stem}_{st.st_size}_{st.st_mtime_ns}.npz" if cache_dir else None
    if cache and cache.exists():
        with np.load(cache) as z:
            return MarketSummary(str(z["symbol"]), z["mid_ns"], z["mid"], z["minute_ns"], z["minute_notional"], int(z["first_ns"]), int(z["last_ns"]))
    log = EventLog(path)
    bbo, tr = log.bbo(), log.trades()
    ends = [t for a in (bbo.exch_ns, tr.exch_ns) if a.size for t in (a[0], a[-1])]
    if not ends:
        raise ValueError(f"{path}: no market data")
    quotes = bbo.changes(price_only=True)
    visible = ~tr.rpi
    minute, inverse = np.unique(tr.exch_ns[visible] // MINUTE_NS, return_inverse=True)
    notional = np.bincount(inverse, weights=tr.px[visible] * log.tick * (tr.qty[visible] * log.lot), minlength=minute.size)
    out = MarketSummary(log.symbol, quotes.exch_ns, quotes.mid_ticks() * log.tick, minute * MINUTE_NS, notional, int(min(ends)), int(max(ends)))
    if cache:
        cache.parent.mkdir(parents=True, exist_ok=True)
        tmp = cache.with_name(cache.stem + ".tmp.npz")
        np.savez(tmp, **out._asdict())
        tmp.replace(cache)
    return out


def as_of(ts: np.ndarray, values: np.ndarray, query: np.ndarray) -> np.ndarray:
    """Last value at or before each query time; NaN before the first."""
    i = np.searchsorted(ts, query, side="right") - 1
    return np.where(i >= 0, values[np.maximum(i, 0)], np.nan) if ts.size else np.full(np.shape(query), np.nan)


# --- Feature dumps --------------------------------------------------------------------------------


class FeatureDump(NamedTuple):
    ts_ns: np.ndarray   # int64
    x: np.ndarray       # (rows, columns) float64, memory-mapped
    columns: list[str]
    meta: dict

    def column(self, name: str) -> np.ndarray:
        return np.asarray(self.x[:, self.columns.index(name)])


def _sidecar_columns(meta: dict, source: Path) -> list[str]:
    """Column names after ts_ns. feature_dump lists them under "columns", backtest under "dtype"."""
    listed = meta.get("columns", meta.get("dtype"))
    if not listed:
        raise ValueError(f"{source}: sidecar names no columns")
    pairs = [(c, "<i8" if c == "ts_ns" else "<f8") if isinstance(c, str) else tuple(c) for c in listed]
    if pairs[0] != ("ts_ns", "<i8") or any(t != "<f8" for _, t in pairs[1:]):
        raise ValueError(f"{source}: expected int64 ts_ns followed by float64 columns, got {pairs}")
    return [name for name, _ in pairs[1:]]


def read_features(path: str | Path) -> FeatureDump:
    """Reads feature_dump output and a backtest's fill_features.f64.

    Rows are int64 ts_ns followed by float64 columns; `<file>.json` names them. In fill_features each
    row is a fill: ts_ns is its exchange time and the features are those the engine could still have
    acted on.
    """
    path = Path(path)
    sidecar = path.with_name(path.name + ".json")
    meta = json.loads(sidecar.read_text())
    columns = _sidecar_columns(meta, sidecar)
    width, size = 1 + len(columns), path.stat().st_size
    if size % (8 * width):
        raise ValueError(f"{path}: size {size} is not a multiple of {width} columns of 8 bytes")
    rows = size // (8 * width)
    if meta.get("rows", rows) != rows:
        raise ValueError(f"{path}: sidecar promises {meta['rows']} rows, file holds {rows}")
    if rows == 0:
        return FeatureDump(np.empty(0, np.int64), np.empty((0, len(columns))), columns, meta)
    raw = np.memmap(path, dtype="<f8", mode="r", shape=(rows, width))
    ts = np.array(np.memmap(path, dtype="<i8", mode="r", shape=(rows, width))[:, 0])
    return FeatureDump(ts, raw[:, 1:], columns, meta)


# --- Run directories ------------------------------------------------------------------------------

FILL_SCHEMA = {
    "recv_ns": pl.Int64, "exch_ns": pl.Int64, "symbol": pl.String, "side": pl.String, "px": pl.Float64, "qty": pl.Float64,
    "notional": pl.Float64, "fee": pl.Float64, "maker": pl.Int8, "strategy": pl.String, "order_id": pl.UInt64,
    "exec_id": pl.UInt64, "mid": pl.Float64, "position_after": pl.Float64,
}
EQUITY_COLUMNS = ("equity", "realized", "unrealized", "fees", "funding", "gross_exposure", "net_exposure", "drawdown", "open_orders")


@dataclass(frozen=True)
class Run:
    path: Path
    meta: dict
    equity: pl.DataFrame
    fills: pl.DataFrame  # sorted by recv_ns
    summary: dict
    latency: dict
    capital: float       # implied by the accounting identity, because meta.json does not carry it

    @property
    def ts_ns(self) -> np.ndarray:
        return self.equity["ts_ns"].to_numpy()

    @property
    def strategies(self) -> list[str]:
        return [c.removeprefix("pnl_") for c in self.equity.columns if c.startswith("pnl_")]


def _read_json(path: Path) -> dict:
    return json.loads(path.read_text()) if path.exists() else {}


def load_run(path: str | Path) -> Run:
    path = Path(path)
    meta = json.loads((path / "meta.json").read_text())
    head = (path / "equity.csv").open().readline().strip().split(",")
    schema = {c: pl.Int64 if c == "ts_ns" else pl.Float64 for c in head if c in ("ts_ns", *EQUITY_COLUMNS) or c.startswith("pnl_")}
    if missing := [c for c in ("ts_ns", *EQUITY_COLUMNS) if c not in head]:
        raise ValueError(f"{path}/equity.csv lacks columns {missing}")
    equity = pl.read_csv(path / "equity.csv", schema_overrides=schema)
    if equity.height < 2:
        raise ValueError(f"{path}/equity.csv has {equity.height} rows; nothing to evaluate")
    ts = equity["ts_ns"].to_numpy()
    if (np.diff(ts) <= 0).any():
        raise ValueError(f"{path}/equity.csv timestamps are not strictly increasing")
    fills = pl.read_csv(path / "fills.csv", schema_overrides=FILL_SCHEMA)
    if missing := [c for c in FILL_SCHEMA if c not in fills.columns]:
        raise ValueError(f"{path}/fills.csv lacks columns {missing}")
    if bad := set(fills["side"].unique()) - {"Buy", "Sell"}:
        raise ValueError(f"{path}/fills.csv has unknown sides {bad}")
    r = equity.row(0, named=True)
    capital = r["equity"] - r["realized"] - r["unrealized"] + r["fees"] + r["funding"]
    return Run(path, meta, equity, fills.sort("recv_ns", maintain_order=True), _read_json(path / "summary.json"),
               _read_json(path / "latency.json"), float(capital))

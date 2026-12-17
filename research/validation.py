"""Time-series validation: walk-forward splits without label overlap, a guarded final test period and
a check that a pipeline shows no skill on labels that carry no information.
"""
from __future__ import annotations

import json
import sys
from collections.abc import Callable, Iterator
from datetime import UTC, date, datetime
from pathlib import Path
from typing import NamedTuple

import numpy as np

from . import stats
from .data import DAY_NS, ROOT


def day_start_ns(day: str | date) -> int:
    d = date.fromisoformat(day) if isinstance(day, str) else day
    return int(datetime(d.year, d.month, d.day, tzinfo=UTC).timestamp()) * 1_000_000_000


class Fold(NamedTuple):
    train: np.ndarray  # row indices
    test: np.ndarray
    train_start_ns: int
    train_end_ns: int  # exclusive bound on the END of every training label
    test_start_ns: int
    test_end_ns: int   # exclusive bound on test feature times


def walk_forward(ts_ns: np.ndarray, *, horizon_ns: int, train_days: int, test_days: int = 1, embargo_ns: int = 0,
                 mode: str = "expanding", end_ns: int | None = None) -> Iterator[Fold]:
    """Day-blocked walk-forward folds over ascending sample times.

    A sample at t uses features known at t and a label realised over (t, t + horizon]. A training row
    is kept only if its label has ended at least `embargo_ns` before the test block starts: the
    horizon part is purging (no shared price path), the embargo guards against serial dependence that
    outlives the label. Test blocks never overlap. `end_ns` removes rows whose label would reach into
    a later protected period.

    `train_days` is the window length in rolling mode and the minimum history in expanding mode.
    """
    ts = np.asarray(ts_ns, dtype=np.int64)
    if ts.size == 0 or (np.diff(ts) < 0).any():
        raise ValueError("timestamps must be non-empty and ascending")
    if horizon_ns <= 0 or embargo_ns < 0 or train_days < 1 or test_days < 1:
        raise ValueError("need horizon > 0, embargo >= 0 and at least one train and test day")
    if mode not in ("expanding", "rolling"):
        raise ValueError(f"unknown mode {mode!r}")
    limit = np.searchsorted(ts, end_ns - horizon_ns, side="right") if end_ns is not None else ts.size
    if limit == 0:
        return
    first_day, last_day = int(ts[0] // DAY_NS), int(ts[limit - 1] // DAY_NS)
    for day in range(first_day + train_days, last_day + 1, test_days):
        start = day * DAY_NS
        train_from = first_day * DAY_NS if mode == "expanding" else start - train_days * DAY_NS
        label_bound = start - embargo_ns
        a = np.searchsorted(ts, train_from, side="left")
        b = np.searchsorted(ts, label_bound - horizon_ns, side="right")  # t + horizon <= bound
        c = np.searchsorted(ts, start, side="left")
        d = min(np.searchsorted(ts, start + test_days * DAY_NS, side="left"), limit)
        if b > a and d > c:
            yield Fold(np.arange(a, b), np.arange(c, d), train_from, label_bound, start, start + test_days * DAY_NS)


class LockedTestSet:
    """Guards the final test period. Every access is written down, so repeated peeking is visible.

    The lock is a record, not an enforcement: anyone can read the raw files. What it guarantees is
    that a result obtained through it comes with the number of looks that preceded it, which belongs
    in the deflated Sharpe ratio's trial count.
    """

    def __init__(self, start_ns: int, end_ns: int, *, name: str = "final", log: str | Path = ROOT / "results/test_set_access.jsonl"):
        if end_ns <= start_ns:
            raise ValueError("empty test period")
        self.start_ns, self.end_ns, self.name, self.log = int(start_ns), int(end_ns), name, Path(log)

    def development_mask(self, ts_ns: np.ndarray, horizon_ns: int) -> np.ndarray:
        """Rows usable during research: their labels end before the locked period begins."""
        return np.asarray(ts_ns) + horizon_ns <= self.start_ns

    def accesses(self) -> list[dict]:
        return [a for a in read_accesses(self.log) if a["name"] == self.name]

    def open(self, reason: str, *, config_hash: str | None = None) -> int:
        """Records an access and returns its ordinal number (1 = first look)."""
        if not reason.strip():
            raise ValueError("state why the locked test period is being opened")
        n = len(self.accesses()) + 1
        entry = {"utc": datetime.now(UTC).isoformat(timespec="seconds"), "name": self.name, "access": n, "reason": reason,
                 "start_ns": self.start_ns, "end_ns": self.end_ns, "config_hash": config_hash, "program": " ".join(sys.argv)[:300]}
        self.log.parent.mkdir(parents=True, exist_ok=True)
        with self.log.open("a") as f:
            f.write(json.dumps(entry) + "\n")
        if n > 1:
            print(f"warning: locked test period '{self.name}' opened for the {n}. time", file=sys.stderr)
        return n

    def select(self, ts_ns: np.ndarray, reason: str, *, config_hash: str | None = None) -> np.ndarray:
        """Mask of rows inside the locked period. Records the access."""
        self.open(reason, config_hash=config_hash)
        ts = np.asarray(ts_ns)
        return (ts >= self.start_ns) & (ts < self.end_ns)


def read_accesses(log: str | Path = ROOT / "results/test_set_access.jsonl") -> list[dict]:
    log = Path(log)
    return [json.loads(line) for line in log.read_text().splitlines() if line.strip()] if log.exists() else []


class LeakageCheck(NamedTuple):
    score: float             # skill with the real labels
    null_scores: np.ndarray  # skill with uninformative labels
    p_value: float           # share of null scores at least as good as the real one
    leak_p_value: float      # H0: mean null skill <= 0. Small = the pipeline finds skill in noise
    passed: bool


def leakage_check(score: Callable[[np.ndarray], float], y: np.ndarray, *, method: str = "shift", n_draws: int = 50,
                  min_shift: int | None = None, alpha: float = 0.01, seed: int = 0) -> LeakageCheck:
    """Reruns a complete fit-and-evaluate pipeline on labels that carry no information.

    `score(labels)` must refit from scratch and return out-of-sample skill where 0 means none (R^2
    against the mean, an information coefficient, a loss improvement). An honest pipeline then
    scores about zero.

    method="shift" rotates the labels by a random offset. Their autocorrelation survives, so this
    also exposes leakage through OVERLAPPING labels, which needs neighbouring labels to resemble each
    other. method="shuffle" permutes them and finds only leakage through shared rows or target-aware
    preprocessing. Neither can detect features that contain the future: for those, compare skill at
    the stated label start with skill when the label starts a little later.
    """
    y = np.asarray(y)
    rng = np.random.default_rng(seed)
    if method == "shuffle":
        draws = (rng.permutation(y) for _ in range(n_draws))
    elif method == "shift":
        gap = max(y.size // 10, 1) if min_shift is None else min_shift
        if 2 * gap >= y.size:
            raise ValueError("min_shift leaves no valid rotation")
        draws = (np.roll(y, int(k)) for k in rng.integers(gap, y.size - gap, n_draws))
    else:
        raise ValueError(f"unknown method {method!r}")
    real, null = float(score(y)), np.array([score(d) for d in draws], dtype=float)
    sd = null.std(ddof=1)
    if sd > 0:
        leak_p = float(stats.sps.t.sf(null.mean() / (sd / np.sqrt(n_draws)), n_draws - 1))
    else:
        leak_p = 0.0 if null.mean() > 0 else 1.0
    return LeakageCheck(real, null, float((1 + (null >= real).sum()) / (n_draws + 1)), leak_p, leak_p > alpha)

"""Shared definitions for the pre-registered experiments in docs/hypotheses.md.

Everything here follows section 1 of that document: the split, the label, the ridge models, the
Clark-West test with its two p-values, the smallest useful effect and the validity checks.
"""
from __future__ import annotations

import json
import math
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

from research import stats
from research.data import DAY_NS, SECOND_NS, FeatureDump, market_summary, read_features
from research.validation import walk_forward

ROOT = Path(__file__).resolve().parents[2]
RESULTS = ROOT / "results"

TRAIN = [f"2026-11-{d}" for d in range(25, 31)] + [f"2026-12-0{d}" for d in range(1, 5)]
VALID = [f"2026-12-0{d}" for d in range(5, 9)]
TEST = ["2026-12-09"] + [f"2026-12-{d}" for d in range(10, 15)]
PERIOD_DAYS = {"train": TRAIN, "valid": VALID, "test": TEST}

ODD = ["ImbL1", "ImbL5", "MicroDevBps", "Ofi1s", "Ofi10s", "Mlofi5s", "Tfi1s", "Tfi10s", "CentroidSkew", "Migration5s",
       "Ret1sBps", "Ret10sBps", "LeaderRet1sBps", "LeaderRet10sBps", "LeaderTfi1s", "Disloc60s", "Disloc600s"]
EVEN = ["SpreadTicks", "LogTradeRate", "VolFastBps", "VolRatio", "DepthRatio", "SpreadRatio"]
PENALTIES = [0.0, 1e-5, 1e-4, 1e-3, 1e-2, 1e-1]  # times the number of rows
CLIP_Z = 4.0
HORIZON_S = 10
EMBARGO_NS = 600 * SECOND_NS
MIN_EFFECT_BPS = 0.125  # section 1.4


def day_ns(day: str) -> int:
    return int(np.datetime64(day, "ns").astype(np.int64))


def period_bounds(period: str) -> tuple[int, int]:
    days = PERIOD_DAYS[period]
    return day_ns(days[0]), day_ns(days[-1]) + DAY_NS


# --- Market mids in exchange time -------------------------------------------------------------------


@dataclass
class MidPath:
    ts: np.ndarray
    ln_mid: np.ndarray

    def at(self, t: np.ndarray) -> np.ndarray:
        i = np.searchsorted(self.ts, t, side="right") - 1
        out = self.ln_mid[np.maximum(i, 0)]
        return np.where((i >= 0) & (t <= self.ts[-1]), out, np.nan)


def mid_path(symbol: str, days: list[str]) -> MidPath:
    ts, mid = [], []
    for d in days:
        s = market_summary(ROOT / f"data/events/{symbol}_{d}.evt")
        keep = np.isfinite(s.mid)
        if ts:  # daily files overlap at midnight: keep only what lies after the previous file
            keep &= s.mid_ns > ts[-1][-1]
        ts.append(s.mid_ns[keep])
        mid.append(s.mid[keep])
    return MidPath(np.concatenate(ts), np.log(np.concatenate(mid)))


def forward_return_bps(path: MidPath, t: np.ndarray, delay_ns: int, horizon_s: float) -> np.ndarray:
    """r_h(t) = 1e4 ln(M(t + delay + h) / M(t + delay)), section 1.2."""
    a = t + delay_ns
    return 1e4 * (path.at(a + int(horizon_s * SECOND_NS)) - path.at(a))


# --- Feature grids --------------------------------------------------------------------------------


@dataclass
class Grid:
    symbol: str
    period: str
    latency_ms: int
    ts: np.ndarray
    X: dict[str, np.ndarray]
    y: np.ndarray
    valid_share: float

    def matrix(self, names: list[str]) -> np.ndarray:
        return np.column_stack([self.X[n] for n in names])


def own_dev(ln_mid_grid: np.ndarray, tau_s: float = 60.0) -> np.ndarray:
    """OwnDev60 = 1e4 (ewma_60s(ln M) - ln M) on the 1 s grid, from mids known at each row (section 4.4)."""
    a = 1 - math.exp(-1.0 / tau_s)
    out = np.empty_like(ln_mid_grid)
    m = ln_mid_grid[0]
    for i, x in enumerate(ln_mid_grid):
        if np.isfinite(x):
            m = x if not np.isfinite(m) else m + a * (x - m)
        out[i] = 1e4 * (m - x)
    return out


def load_grid(symbol: str, period: str, latency_ms: int, *, horizon_s: float = HORIZON_S, label_delay_extra_ns: int = 0,
              leader_shift_ns: int = 0) -> Grid:
    d: FeatureDump = read_features(ROOT / f"data/features/{symbol}_{period}_{latency_ms}.f64")
    lo, hi = period_bounds(period)
    ts = d.ts_ns
    valid = d.column("valid") > 0
    X = {n: d.column(n).astype(float) for n in ODD + EVEN}
    X["OwnDev60"] = own_dev(np.log(d.column("mid")))
    path = mid_path(symbol, PERIOD_DAYS[period])
    y = forward_return_bps(path, ts, latency_ms * 1_000_000 + label_delay_extra_ns, horizon_s)
    # Rows inside the period whose label ends inside it too (section 1.1).
    inside = (ts >= lo) & (ts + latency_ms * 1_000_000 + label_delay_extra_ns + int(horizon_s * SECOND_NS) < min(hi, path.ts[-1]))
    keep = inside & valid & np.isfinite(y) & np.all(np.column_stack([np.isfinite(v) for v in X.values()]), axis=1)
    share = float(valid[(ts >= lo) & (ts < hi)].mean())
    return Grid(symbol, period, latency_ms, ts[keep], {k: v[keep] for k, v in X.items()}, y[keep], share)


# --- Ridge, as deployed -----------------------------------------------------------------------------


@dataclass
class Ridge:
    names: list[str]
    mean: np.ndarray
    scale: np.ndarray
    coef: np.ndarray
    intercept: float = 0.0
    penalty: float = 0.0

    def z(self, X: np.ndarray) -> np.ndarray:
        return np.clip((X - self.mean) / self.scale, -CLIP_Z, CLIP_Z)

    def predict(self, X: np.ndarray) -> np.ndarray:
        return self.intercept + self.z(X) @ self.coef


def standardiser(X: np.ndarray, names: list[str], centred: bool) -> tuple[np.ndarray, np.ndarray]:
    """Odd features of return models keep mean 0, so that a mirrored market gives the mirrored forecast."""
    odd = np.array([n in ODD or n == "OwnDev60" for n in names])
    mean = X.mean(axis=0) if centred else np.where(odd, 0.0, X.mean(axis=0))
    scale = np.sqrt(((X - mean) ** 2).mean(axis=0))
    # A constant feature (SpreadTicks is always 1 at an ADA fill) carries no information: after centring
    # its z-score is 0, so it neither helps nor hurts. Scale 1 keeps the artifact valid.
    scale = np.where(scale > 0, scale, 1.0)
    return mean, scale


def fit_ridge(X: np.ndarray, y: np.ndarray, names: list[str], penalty: float, *, intercept: bool = False,
              centred: bool | None = None) -> Ridge:
    centred = intercept if centred is None else centred
    mean, scale = standardiser(X, names, centred)
    Z = np.clip((X - mean) / scale, -CLIP_Z, CLIP_Z)
    n = Z.shape[0]
    if intercept:
        Z = np.column_stack([np.ones(n), Z])
    A = Z.T @ Z + penalty * n * np.eye(Z.shape[1]) * (np.r_[0.0, np.ones(Z.shape[1] - 1)] if intercept else 1.0)
    w = np.linalg.lstsq(A, Z.T @ y, rcond=None)[0]  # minimum norm if a column is all zero
    return Ridge(names, mean, scale, w[1:] if intercept else w, float(w[0]) if intercept else 0.0, penalty)


def choose_penalty(ts: np.ndarray, X: np.ndarray, y: np.ndarray, names: list[str], horizon_ns: int, *, intercept: bool = False) -> tuple[float, dict]:
    """Expanding walk-forward inside training, at least 4 days, 600 s embargo (section 1.2)."""
    sse = {p: 0.0 for p in PENALTIES}
    folds = list(walk_forward(ts, horizon_ns=horizon_ns, train_days=4, embargo_ns=EMBARGO_NS))
    for f in folds:
        for p in PENALTIES:
            m = fit_ridge(X[f.train], y[f.train], names, p, intercept=intercept)
            sse[p] += float(((y[f.test] - m.predict(X[f.test])) ** 2).sum())
    best = min(PENALTIES, key=lambda p: (sse[p], -p))
    return best, {"folds": len(folds), "sse": {str(k): v for k, v in sse.items()}}


def write_model(m: Ridge, path: Path, *, name: str, target: str, trained_on: str, horizon_s: float = HORIZON_S) -> None:
    lines = ["hft-linear-model 1", f"name = {name}", "version = 2026-12-17.1", f"target = {target}", f"horizon_s = {horizon_s:g}",
             f"trained_on = {trained_on}", f"clip_z = {CLIP_Z:g}", f"intercept = {m.intercept:.10g}"]
    lines += [f"feature {n} {mu:.10g} {sd:.10g} {c:.10g}" for n, mu, sd, c in zip(m.names, m.mean, m.scale, m.coef)]
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n")


# --- Nested comparison (section 1.3) ------------------------------------------------------------------


@dataclass
class Nested:
    n: int
    delta_r2: float
    delta_r2_lo: float
    delta_r2_hi: float
    p_nw: float
    p_boot: float
    p: float
    days_positive: int
    days: int
    daily_delta_r2: list[float] = field(default_factory=list)

    def as_dict(self) -> dict:
        return self.__dict__ | {}


def bins(ts: np.ndarray, v: np.ndarray, width_ns: int) -> np.ndarray:
    k = (ts - ts[0]) // width_ns
    _, inv = np.unique(k, return_inverse=True)
    return np.bincount(inv, weights=v) / np.bincount(inv)


def nested_test(ts: np.ndarray, y: np.ndarray, f1: np.ndarray, f2: np.ndarray, *, step_s: float, horizon_s: float,
                n_boot: int = 2000, seed: int = 0, block_s: float = 600.0) -> Nested:
    """Clark-West, one-sided. p = max(Newey-West with >= 2h lags, stationary bootstrap with blocks >= 600 s)."""
    e1, e2 = y - f1, y - f2
    c = e1**2 - (e2**2 - (f1 - f2) ** 2)
    lags = max(int(math.ceil(2 * horizon_s / step_s)), stats.nw_lags(c))
    t = stats.newey_west_tstat(c, lags)
    p_nw = t.p_value / 2 if t.mean > 0 else 1 - t.p_value / 2
    # Bootstrap over 60 s means (or single rows if sparser) keeps memory small; the block covers >= 600 s.
    width = 60 * SECOND_NS
    cb = bins(ts, c, width)
    db = bins(ts, e1**2 - e2**2, width)
    block = max(block_s / 60.0, stats.optimal_block_length(cb), 1.0)
    boot = stats.bootstrap_means(np.column_stack([cb - cb.mean(), db]), block, n_boot, seed)
    p_boot = float((1 + (boot[:, 0] >= cb.mean()).sum()) / (n_boot + 1))
    var_y = float(y.var())
    d_r2 = float((e1**2).mean() - (e2**2).mean()) / var_y
    lo, hi = np.quantile(boot[:, 1] / var_y, [0.05, 0.95])
    day = ts // DAY_NS
    daily = []
    for k in np.unique(day):
        m = day == k
        if m.sum() > 100:
            daily.append(float(((e1[m] ** 2).mean() - (e2[m] ** 2).mean()) / y[m].var()))
    return Nested(int(y.size), d_r2, float(lo), float(hi), float(p_nw), p_boot, max(float(p_nw), p_boot),
                  int(sum(x > 0 for x in daily)), len(daily), daily)


def delta_min(sigma_y_bps: float) -> float:
    return (MIN_EFFECT_BPS / sigma_y_bps) ** 2


def r2(y: np.ndarray, f: np.ndarray) -> float:
    return float(1 - ((y - f) ** 2).mean() / ((y - y.mean()) ** 2).mean())


def save(name: str, obj: dict) -> Path:
    RESULTS.mkdir(exist_ok=True)
    p = RESULTS / f"{name}.json"
    p.write_text(json.dumps(obj, indent=1, default=float))
    return p

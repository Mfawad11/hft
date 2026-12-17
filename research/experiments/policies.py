"""H2: fill-conditional against unconditional quote selection, as separate simulator runs (section 3.6).

    python -m research.experiments.policies calibrate     # validation: thresholds matched to fill counts
    python -m research.experiments.policies gate1         # validation: difference at the primary count

Every policy is the same passive_maker: same order size, inventory limit, exits and hysteresis. Only the
model behind the quote decision differs. Allocator suspensions are switched off for all of them, because
they react to realised PnL and would treat the policies differently.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np
import polars as pl

from research import stats
from research.experiments import common as C

BASE = C.ROOT / "configs/experiments/h2_policy.ini"
BIN = C.ROOT / "build-main/backtest"
MODELS = {"M_F": "configs/models/ada_mf_fill_markout.model", "M_U": "configs/models/ada_mu_fill_markout.model",
          "imbalance": "configs/models/ada_imbalance_filter.model"}
SHARES = {"primary": 0.30, "low": 0.15, "high": 0.60}
MAKER_BPS = 2.0
HYSTERESIS_BPS = 0.5


def period_range(period: str) -> tuple[str, str]:
    d = C.PERIOD_DAYS[period]
    return d[0], d[-1]


def run(name: str, period: str, policy: str, theta: float | None, lat: int = 100, extra: dict | None = None) -> Path:
    out = C.ROOT / "runs" / name
    a, b = period_range(period)
    # Loss limits and allocator suspensions react to each policy's own PnL and would end the policies at
    # different moments; for this measurement they are lifted alike. Position limits stay.
    sets = {"data.from": a, "data.to": b, "allocator.suspend_t": "1e9", "engine.capital": "1e9",
            "risk.max_daily_loss": "1e8", "risk.strategy_max_daily_loss": "1e8",
            "replay.book_latency_us": f"{lat}000", "replay.trade_latency_us": f"{lat}000",
            "sim.order_latency_us": f"{lat}000", "sim.ack_latency_us": f"{lat}000"}
    if policy == "naive":
        sets |= {"strategies.active": "naive_maker", "strategy.naive_maker.order_notional": "50"}
    else:
        p = "strategy.pm."
        sets |= {"strategies.active": "pm", p + "type": "passive_maker", p + "order_notional": "50", p + "model": MODELS[policy],
                 p + "entry_bps": f"{theta:.6f}", p + "keep_bps": f"{theta - HYSTERESIS_BPS:.6f}", p + "gamma": "0",
                 p + "reduce_fraction": "1", p + "full_size_edge_bps": "1e-9", p + "micro_weight": "0", p + "disloc_weight": "0"}
    sets |= extra or {}
    cmd = [str(BIN), "--config", str(BASE), "--run-dir", str(out), "--overwrite"]
    for k, v in sets.items():
        cmd += ["--set", f"{k}={v}"]
    r = subprocess.run(cmd, cwd=C.ROOT, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(f"{name}: {r.stderr[-2000:]}")
    return out


def fills(run_dir: Path, period: str, path: C.MidPath | None = None) -> pl.DataFrame:
    f = pl.read_csv(run_dir / "fills.csv").filter(pl.col("symbol") == "ADAUSDT")
    if f.height == 0:  # a threshold above every prediction: no fills at all
        return f.with_columns(pl.lit(None, dtype=pl.Float64).alias("k")).clear()
    path = path or C.mid_path("ADAUSDT", C.PERIOD_DAYS[period])
    t = f["exch_ns"].to_numpy()
    s = np.where(f["side"].to_numpy() == "Buy", 1.0, -1.0)
    px = f["px"].to_numpy()
    after = np.exp(path.at(t + C.HORIZON_S * C.SECOND_NS))
    k = 1e4 * s * (after - px) / px - MAKER_BPS
    return f.with_columns(pl.Series("k", np.asarray(k, dtype=np.float64))).filter(pl.col("k").is_finite())


def net_pnl(run_dir: Path) -> float:
    """Net PnL after fees, funding and marking the open position: last equity sample minus capital."""
    e = pl.read_csv(run_dir / "equity.csv", infer_schema=False).with_columns(pl.col("equity").cast(pl.Float64))
    return float(e["equity"][-1] - 1e9)


_CACHE_LOCK = threading.Lock()


_IN_FLIGHT: dict[str, threading.Event] = {}


def _cached_count(period: str, pol: str, label: str, theta: float, lat: int, path) -> int:
    """Fill count for one bisection step. Counts are kept in runs/h2_cache_<period>_<lat>.json so that an
    interrupted calibration resumes where it stopped (the bisection is deterministic). Bisections for
    different shares of the same policy share their first steps; a step already running is waited for."""
    cache_file = C.ROOT / "runs" / f"h2_cache_{period}_{lat}.json"
    key = f"{pol}|{theta:.6f}"
    while True:
        with _CACHE_LOCK:
            cache = json.loads(cache_file.read_text()) if cache_file.exists() else {}
            if key in cache:
                return cache[key]
            ev = _IN_FLIGHT.get(key)
            if ev is None:
                _IN_FLIGHT[key] = threading.Event()
                break
        ev.wait()
    try:
        n = fills(run(f"h2_{period}_{pol}_{label}_{lat}", period, pol, theta, lat), period, path).height
        with _CACHE_LOCK:
            cache = json.loads(cache_file.read_text()) if cache_file.exists() else {}
            cache[key] = n
            tmp = cache_file.with_suffix(".tmp")
            tmp.write_text(json.dumps(cache, indent=1, sort_keys=True))
            tmp.replace(cache_file)
        return n
    finally:
        with _CACHE_LOCK:
            _IN_FLIGHT.pop(key).set()


def _bisect(period: str, pol: str, label: str, target: float, lat: int, path) -> dict:
    lo, hi = -30.0, 30.0  # fills fall as the threshold rises
    best = None
    for _ in range(14):
        mid = 0.5 * (lo + hi)
        n = _cached_count(period, pol, label, mid, lat, path)
        if best is None or abs(n - target) < abs(best[1] - target):
            best = (mid, n)
        if n > target:
            lo = mid
        else:
            hi = mid
        if abs(n - target) <= max(3, 0.01 * target):
            break
    print(pol, label, best, round(target), file=sys.stderr, flush=True)
    return {"theta": best[0], "fills": best[1], "target": target}


def calibrate(period: str = "valid", lat: int = 100, workers: int = 2) -> dict:
    path = C.mid_path("ADAUSDT", C.PERIOD_DAYS[period])
    naive = fills(run(f"h2_{period}_naive_{lat}", period, "naive", None, lat), period, path)
    out = {"naive_fills": naive.height, "naive_mean_k": float(naive["k"].mean()), "thresholds": {pol: {} for pol in MODELS}}
    print("naive fills", naive.height, file=sys.stderr, flush=True)
    # Interleaved by policy, so that the two workers do not start on the same policy's shared first steps.
    jobs = [(pol, label, share * naive.height) for label, share in SHARES.items() for pol in MODELS]
    # Each (policy, share) bisection writes only its own run directory, so they can run side by side.
    with ThreadPoolExecutor(workers) as ex:
        done = ex.map(lambda j: (j[0], j[1], _bisect(period, j[0], j[1], j[2], lat, path)), jobs)
        for pol, label, res in done:
            out["thresholds"][pol][label] = res
    C.save(f"h2_thresholds_{lat}", out)
    return out


def compare(a: pl.DataFrame, b: pl.DataFrame, *, n_boot: int = 2000, seed: int = 0, block_min: float = 30.0) -> dict:
    """Delta = mean k of a minus mean k of b. One-sided stationary bootstrap over 1-minute bins, resampled together."""
    minute = 60 * C.SECOND_NS
    t0 = min(a["exch_ns"].min(), b["exch_ns"].min())
    n_bins = int((max(a["exch_ns"].max(), b["exch_ns"].max()) - t0) // minute) + 1

    def binned(f):
        i = ((f["exch_ns"].to_numpy() - t0) // minute).astype(int)
        return np.bincount(i, f["k"].to_numpy(), n_bins), np.bincount(i, minlength=n_bins).astype(float)

    sa, ca = binned(a)
    sb, cb = binned(b)
    delta = sa.sum() / ca.sum() - sb.sum() / cb.sum()
    rng = np.random.default_rng(seed)
    idx = stats.stationary_bootstrap_indices(n_bins, max(block_min, 1.0), n_boot, rng)
    d = sa[idx].sum(1) / np.maximum(ca[idx].sum(1), 1) - sb[idx].sum(1) / np.maximum(cb[idx].sum(1), 1)
    p = float((1 + (d - delta >= delta).sum()) / (n_boot + 1)) if delta > 0 else 1.0
    lo, hi = np.quantile(d, [0.05, 0.95])
    day = lambda f: f.with_columns((pl.col("exch_ns") // C.DAY_NS).alias("day")).group_by("day").agg(pl.col("k").mean())
    da, db = day(a), day(b)
    j = da.join(db, on="day", suffix="_b")
    return {"delta_bps": float(delta), "lo90": float(lo), "hi90": float(hi), "p": p, "fills_a": a.height, "fills_b": b.height,
            "mean_k_a": float(a["k"].mean()), "mean_k_b": float(b["k"].mean()),
            "days_positive": int((j["k"] > j["k_b"]).sum()), "days": j.height}


def gate1(period: str = "valid", lat: int = 100) -> dict:
    th = json.loads((C.RESULTS / f"h2_thresholds_{lat}.json").read_text())["thresholds"]
    path = C.mid_path("ADAUSDT", C.PERIOD_DAYS[period])
    out = {}
    for label in SHARES:
        f = {}
        # The run directories hold the LAST bisection step; rerun the chosen threshold so the files match it.
        for pol in MODELS:
            theta = th[pol][label]["theta"]
            f[pol] = fills(run(f"h2_{period}_{pol}_{label}_{lat}", period, pol, theta, lat), period, path)
        out[label] = {"MF_vs_MU": compare(f["M_F"], f["M_U"]), "MF_vs_imbalance": compare(f["M_F"], f["imbalance"]),
                      "net_pnl": {pol: net_pnl(C.ROOT / "runs" / f"h2_{period}_{pol}_{label}_{lat}") for pol in MODELS}}
        print(label, json.dumps(out[label]["MF_vs_MU"]), file=sys.stderr)
    C.save(f"h2_{period}", out)
    return out


def main(argv=None) -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=["calibrate", "gate1"])
    a = ap.parse_args(argv)
    calibrate() if a.what == "calibrate" else gate1()


if __name__ == "__main__":
    main()

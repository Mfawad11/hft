"""Inputs of the hypothesis tests: feature dumps, placebo dumps and probe runs, for one period at a time.

    python -m research.experiments.prepare train      # data/features/*_train_{100,165}.f64, runs/probe_train_*
    python -m research.experiments.prepare valid      # also the placebo dump (leader shifted by one hour)

The test period is prepared only by research.experiments.final, after the locked test set has been opened.
Every command is recorded in the sidecar of what it writes (feature dumps) or in the run's config.ini (probes).
"""
from __future__ import annotations

import argparse
import datetime as dt
import subprocess

from research.experiments import common as C

BIN = C.ROOT / "build-main"
SYMBOLS = ("ADAUSDT", "DOGEUSDT")
LATENCIES_MS = (100, 165)
PLACEBO_SHIFT_S = 3600


def _evt(symbol: str, day: str) -> str:
    return str(C.ROOT / f"data/events/{symbol}_{day}.evt")


def feature_dumps(period: str) -> None:
    days = C.PERIOD_DAYS[period]
    for lat in LATENCIES_MS:
        for s in SYMBOLS:
            files = [_evt(x, d) for d in days for x in (s, "BTCUSDT")]
            subprocess.run([str(BIN / "feature_dump"), "--symbol", s, "--leader", "BTCUSDT", "--beta", "1.0", "--feed-latency-ms", str(lat),
                            "--out", str(C.ROOT / f"data/features/{s}_{period}_{lat}.f64"), *files], check=True, cwd=C.ROOT)


def placebo_dumps(period: str) -> None:
    """The leader's clock moved forward by an hour: the leader features then describe the past hour, which
    a real lead-lag effect cannot use. The day before the period supplies the shifted leader's first hour."""
    days = C.PERIOD_DAYS[period]
    before = (dt.date.fromisoformat(days[0]) - dt.timedelta(days=1)).isoformat()
    for s in SYMBOLS:
        files = [_evt(s, d) for d in days] + [_evt("BTCUSDT", d) for d in [before, *days]]
        subprocess.run([str(BIN / "feature_dump"), "--symbol", s, "--leader", "BTCUSDT", "--beta", "1.0", "--feed-latency-ms", "100",
                        "--leader-shift-s", str(PLACEBO_SHIFT_S), "--out", str(C.ROOT / f"data/features/{s}_{period}_placebo_100.f64"), *files],
                       check=True, cwd=C.ROOT)


def probes(period: str) -> None:
    days = C.PERIOD_DAYS[period]
    for lat in LATENCIES_MS:
        subprocess.run([str(C.ROOT / "scripts/probe_run.sh"), days[0], days[-1], str(lat), f"probe_{period}_{lat}"], check=True, cwd=C.ROOT,
                       capture_output=True)


def prepare(period: str) -> None:
    feature_dumps(period)
    if period != "train":
        placebo_dumps(period)
    probes(period)


def main(argv=None) -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("period", choices=["train", "valid"])  # "test" only through final.py
    prepare(ap.parse_args(argv).period)


if __name__ == "__main__":
    main()

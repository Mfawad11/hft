"""The one opening of the final test period (2026-12-09 to 2026-12-14) for H1, H2, H3a and H3b together.

    python -m research.experiments.final --reason "..."

Nothing is fitted or tuned here: models come from training, H2 thresholds from validation. The access is
recorded through LockedTestSet before any test data is touched; a second run is visible in that record.
Verdict rules: docs/hypotheses.md section 1.5 and section 10 of each hypothesis.
"""
from __future__ import annotations

import argparse
import json
import sys

import numpy as np

from research import stats
from research.experiments import common as C
from research.experiments import fills as FL
from research.experiments import forecast as FC
from research.experiments import policies as P
from research.experiments import prepare as PR
from research.validation import LockedTestSet



def prepare() -> None:
    """Feature dumps, placebo dumps and probe fills for the test days (no statistics yet)."""
    PR.prepare("test")


def h2_test() -> dict:
    th = json.loads((C.RESULTS / "h2_thresholds_100.json").read_text())["thresholds"]
    path = C.mid_path("ADAUSDT", C.TEST)
    path165 = path
    out = {"thresholds": th}

    def runs(label: str, lat: int, extra: dict | None, tag: str) -> dict:
        return {pol: P.run(f"h2_test_{pol}_{label}_{tag}", "test", pol, th[pol][label]["theta"], lat, extra) for pol in P.MODELS}

    main = runs("primary", 100, None, "base")
    f = {pol: P.fills(d, "test", path) for pol, d in main.items()}
    naive = P.fills(P.run("h2_test_naive_base", "test", "naive", None, 100), "test", path)
    out["naive"] = {"fills": naive.height, "mean_k": float(naive["k"].mean()), "net_pnl": P.net_pnl(C.ROOT / "runs/h2_test_naive_base")}
    out["primary"] = {"MF_vs_MU": P.compare(f["M_F"], f["M_U"]), "MF_vs_imbalance": P.compare(f["M_F"], f["imbalance"]),
                      "net_pnl": {pol: P.net_pnl(d) for pol, d in main.items()},
                      "net_pnl_daily": {pol: daily_pnl(d) for pol, d in main.items()},
                      "net_pnl_hourly": {pol: hourly_pnl(d) for pol, d in main.items()}}
    sens = {}
    for tag, lat, extra in (("cancel_ahead", 100, {"sim.cancel_ahead_frac": "0.5"}), ("lat165", 165, None),
                            ("both", 165, {"sim.cancel_ahead_frac": "0.5"})):
        r = runs("primary", lat, extra, tag)
        sens[tag] = P.compare(P.fills(r["M_F"], "test", path165), P.fills(r["M_U"], "test", path165))
    out["sensitivity"] = sens
    for label in ("low", "high"):
        r = runs(label, 100, None, "base")
        out[label] = {"MF_vs_MU": P.compare(P.fills(r["M_F"], "test", path), P.fills(r["M_U"], "test", path))}
    return out


def _equity(run_dir):
    import polars as pl
    return pl.read_csv(run_dir / "equity.csv", infer_schema=False).with_columns(pl.col("ts_ns").cast(pl.Int64), pl.col("equity").cast(pl.Float64))


def pnl_by(run_dir, bucket_ns: int) -> list[float]:
    """Net PnL per UTC bucket from the equity samples (fees, funding and marked position included)."""
    import polars as pl
    e = _equity(run_dir).with_columns((pl.col("ts_ns") // bucket_ns).alias("b")).group_by("b", maintain_order=True).agg(pl.col("equity").last())
    eq = np.r_[1e9, e["equity"].to_numpy()]
    return np.diff(eq).tolist()


def daily_pnl(run_dir) -> list[float]:
    return pnl_by(run_dir, C.DAY_NS)


def hourly_pnl(run_dir) -> list[float]:
    return pnl_by(run_dir, 3600 * C.SECOND_NS)


def bootstrap_pnl_ci(hourly: list[float], level: float = 0.95) -> tuple[float, float]:
    """Interval of the period's total net PnL: stationary bootstrap of hourly PnL (data-driven block
    length), mean scaled by the number of hours."""
    x = np.asarray(hourly)
    iv = stats.bootstrap_mean_ci(x, level=level, n_boot=5000)
    return iv.lo * x.size, iv.hi * x.size


def verdicts(valid: dict, test: dict) -> dict:
    fc_v, fc_t, fl_v, fl_t, h2_v, h2_t = valid["forecast"], test["forecast"], valid["fills"], test["fills"], valid["h2"], test["h2"]
    gate = {
        "H1": fc_v["ADAUSDT_100"]["H1"]["delta_r2"] > 0 and fc_v["ADAUSDT_100"]["H1"]["p"] < 0.10,
        "H3a": fc_v["ADAUSDT_100"]["H3a"]["delta_r2"] > 0 and fc_v["ADAUSDT_100"]["H3a"]["p"] < 0.10,
        "H3b": fl_v["100"]["delta_r2"] > 0 and fl_v["100"]["p"] < 0.10,
        "H2": h2_v["primary"]["MF_vs_MU"]["delta_bps"] > 0,
    }
    raw = {"H1": fc_t["ADAUSDT_100"]["H1"]["p"], "H3a": fc_t["ADAUSDT_100"]["H3a"]["p"], "H3b": fl_t["100"]["p"],
           "H2": h2_t["primary"]["MF_vs_MU"]["p"]}
    names = ["H1", "H2", "H3a", "H3b"]
    p_in = [raw[h] if gate[h] else 1.0 for h in names]
    holm = dict(zip(names, stats.holm(np.array(p_in), 0.05).p_adjusted.tolist()))
    out = {}
    for h in ("H1", "H3a"):
        t, t165 = fc_t["ADAUSDT_100"][h], fc_t["ADAUSDT_165"][h]
        need = t["delta_min"]
        conds = {"holm_p<0.05": holm[h] < 0.05, "coef>0": t["coef_extra"] > 0, "dR2>=min": t["delta_r2"] >= need,
                 "days": t["days_positive"] >= 5, "165ms": t165["delta_r2"] > 0}
        robust = ["days", "165ms"]
        if h == "H3a":
            pl = test["forecast"].get("placebo", {}).get("ADAUSDT_100", {})
            conds["placebo"] = bool(pl) and pl.get("delta_r2", 1) < 0.25 * t["delta_r2"]
            robust.append("placebo")
        out[h] = _verdict(gate[h], conds, robust, t["delta_r2"], t["delta_r2_hi"], need)
    t, t165 = fl_t["100"], fl_t["165"]
    conds = {"holm_p<0.05": holm["H3b"] < 0.05, "coef>0": t["coef_extra"] > 0, "dR2>=min": t["delta_r2"] >= t["delta_min"],
             "days": t["days_positive"] >= 4, "165ms": t165["delta_r2"] > 0}
    out["H3b"] = _verdict(gate["H3b"], conds, ["days", "165ms"], t["delta_r2"], t["delta_r2_hi"], t["delta_min"])
    c = h2_t["primary"]["MF_vs_MU"]
    fa, fb = c["fills_a"], c["fills_b"]
    counts_ok = abs(fa - fb) <= 0.25 * max(fa, fb) or (c["delta_bps"] > 0 and fa > fb) or (c["delta_bps"] < 0 and fb > fa)
    conds = {"holm_p<0.05": holm["H2"] < 0.05, "delta>=0.2": c["delta_bps"] >= 0.2, "days": c["days_positive"] >= 4,
             "sensitivity": all(s["delta_bps"] > 0 for s in h2_t["sensitivity"].values()), "fill_counts": counts_ok}
    v = _verdict(gate["H2"], conds, ["days", "sensitivity"], c["delta_bps"], c["hi90"], 0.2)
    if not counts_ok and v["verdict"] == "supported":
        v["verdict"] = "inconclusive"
    out["H2"] = v
    # Conditions for USING M_F, whatever the verdict (section 3.10): better than the imbalance filter at the
    # same count, and a 95% interval of net PnL after fees, funding and exits that lies above zero.
    lo, hi = bootstrap_pnl_ci(h2_t["primary"]["net_pnl_hourly"]["M_F"])
    out["use_M_F"] = {"beats_imbalance": h2_t["primary"]["MF_vs_imbalance"]["delta_bps"] > 0, "net_pnl": h2_t["primary"]["net_pnl"]["M_F"],
                      "net_pnl_ci95": [lo, hi], "allowed": bool(h2_t["primary"]["MF_vs_imbalance"]["delta_bps"] > 0 and lo > 0)}
    for h in names:
        out[h] = out[h] | {"gate1": gate[h], "p_raw": raw[h], "p_holm": holm[h]}
    return out


def _verdict(gate: bool, conds: dict, robust: list[str], estimate: float, upper: float, minimum: float) -> dict:
    if not gate:
        verdict, why = "rejected", "failed gate 1 on validation"
    elif estimate <= 0:
        verdict, why = "rejected", "test estimate is zero or negative"
    elif upper < minimum:
        verdict, why = "rejected", "upper end of the 90% interval is below the smallest useful effect"
    elif any(not conds[r] for r in robust):
        verdict, why = "rejected", "robustness condition failed: " + ", ".join(r for r in robust if not conds[r])
    elif all(conds.values()):
        verdict, why = "supported", "passes gate 1 and every condition"
    else:
        verdict, why = "inconclusive", "not met: " + ", ".join(k for k, v in conds.items() if not v)
    return {"verdict": verdict, "why": why, "conditions": conds}


def main(argv=None) -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--reason", required=True)
    ap.add_argument("--resume", action="store_true",
                    help="continue an opening that stopped before finishing (crash, reboot); records no new access")
    a = ap.parse_args(argv)
    lock = LockedTestSet(C.day_ns(C.TEST[0]), C.day_ns(C.TEST[-1]) + C.DAY_NS)
    partial = C.RESULTS / "final_partial.json"
    if a.resume:
        if not lock.accesses() or not partial.exists():
            raise SystemExit("--resume: no unfinished opening to continue")
        test = json.loads(partial.read_text())
        print(f"resuming access {test['access']} at stage after {test.get('stage')}", file=sys.stderr)
    else:
        if partial.exists():
            raise SystemExit(f"{partial} exists: an opening is unfinished; use --resume")
        n = lock.open(a.reason)
        print(f"locked test period opened (access {n})", file=sys.stderr)
        test = {"access": n, "reason": a.reason, "stage": "opened"}
        partial.write_text(json.dumps(test, default=float))

    def stage(name: str, fn) -> None:
        if test.get("stage") in STAGES and STAGES.index(test["stage"]) >= STAGES.index(name):
            return
        fn()
        test["stage"] = name
        partial.write_text(json.dumps(test, default=float))  # each stage is saved, so a crash costs only the stage in progress

    stage("prepared", prepare)
    stage("forecast", lambda: test.update(forecast=FC.evaluate("test") | {"placebo": FC.placebo("test")}))
    stage("fills", lambda: test.update(fills=FL.evaluate("test")))
    stage("h2", lambda: test.update(h2=h2_test()))
    valid = {"forecast": json.loads((C.RESULTS / "forecast_valid.json").read_text()), "fills": json.loads((C.RESULTS / "fills_valid.json").read_text()),
             "h2": json.loads((C.RESULTS / "h2_valid.json").read_text())}
    test["verdicts"] = verdicts(valid, test)
    test["stage"] = "done"
    C.save("final_test", test)
    partial.unlink()
    print(json.dumps(test["verdicts"], indent=1), file=sys.stderr)


STAGES = ["opened", "prepared", "forecast", "fills", "h2"]


if __name__ == "__main__":
    main()

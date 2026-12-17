"""Models and tests on simulated fills: H3b, the fill models of H2, and the adverse-selection validity check.

    python -m research.experiments.fills fit              # training fills only
    python -m research.experiments.fills evaluate valid   # gate 1 for H3b

Fills come from the probe runs (scripts/probe_run.sh): an always-quoting maker without position limit,
used for label generation only. Inputs are the features the engine still had at t_i - delta.
"""
from __future__ import annotations

import argparse
import json
import sys
from dataclasses import dataclass

import numpy as np
import polars as pl

from research.experiments import common as C
from research.data import as_of, read_features

SYMBOL, INSTR = "ADAUSDT", 0
MAKER_BPS = 2.0
H_NS = C.HORIZON_S * C.SECOND_NS
H3B_BASE = [f for f in C.ODD if f not in ("Disloc60s", "Disloc600s")] + ["OwnDev60"] + C.EVEN
H3B_EXTRA = "Disloc60s"


@dataclass
class Fills:
    ts: np.ndarray       # exchange time
    side: np.ndarray     # +1 buy, -1 sell
    px: np.ndarray
    X: dict              # signed by side for Odd features
    k: np.ndarray        # net markout, bps (section 1.2)
    drift: np.ndarray    # s_i [M(t+10s) - M(t-)] / M, bps

    def matrix(self, names):
        return np.column_stack([self.X[n] for n in names])


def load_fills(period: str, lat: int, symbol: str = SYMBOL, instr: int = INSTR, run: str | None = None) -> Fills:
    d = read_features(C.ROOT / f"runs/{run or f'probe_{period}_{lat}'}/fill_features.f64")
    keep = (d.column("instr") == instr) & (d.column("valid") > 0)
    ts, side, px = d.ts_ns[keep], d.column("side")[keep], d.column("px")[keep]
    grid = read_features(C.ROOT / f"data/features/{symbol}_{period}_{lat}.f64")
    own = C.own_dev(np.log(grid.column("mid")))
    X = {}
    for n in C.ODD + C.EVEN:
        v = d.column(n)[keep].astype(float)
        X[n] = v * side if n in C.ODD else v
    X["OwnDev60"] = as_of(grid.ts_ns, own, ts - lat * 1_000_000) * side
    path = C.mid_path(symbol, C.PERIOD_DAYS[period])
    after = np.exp(path.at(ts + H_NS))
    before = np.exp(path.at(ts - 1))
    k = 1e4 * side * (after - px) / px - MAKER_BPS
    drift = 1e4 * side * (after - before) / before
    lo, hi = C.period_bounds(period)
    ok = np.isfinite(k) & np.isfinite(drift) & (ts >= lo) & (ts + H_NS < hi) & np.all(np.column_stack([np.isfinite(v) for v in X.values()]), axis=1)
    order = np.argsort(ts[ok], kind="stable")
    return Fills(ts[ok][order], side[ok][order], px[ok][order], {n: v[ok][order] for n, v in X.items()}, k[ok][order], drift[ok][order])


def drift_check(f: Fills) -> dict:
    """Section 1.5: simulated fills must show the known negative mid drift, else the simulator is wrong."""
    return {"fills": int(f.k.size), "mean_drift_bps": float(f.drift.mean()), "passed": bool(f.drift.mean() < 0),
            "mean_net_markout_bps": float(f.k.mean())}


def _model(m: C.Ridge) -> dict:
    return {"names": m.names, "mean": m.mean.tolist(), "scale": m.scale.tolist(), "coef": m.coef.tolist(), "intercept": m.intercept, "penalty": m.penalty}


def _ridge(d: dict) -> C.Ridge:
    return C.Ridge(d["names"], np.array(d["mean"]), np.array(d["scale"]), np.array(d["coef"]), d["intercept"], d["penalty"])


def fit() -> dict:
    out = {}
    for lat in (100, 165):
        f = load_fills("train", lat)
        e = {"drift_check": drift_check(f), "sigma_k_bps": float(f.k.std())}
        e["delta_min"] = C.delta_min(e["sigma_k_bps"])
        base, ext = H3B_BASE, H3B_BASE + [H3B_EXTRA]
        pen, cv = C.choose_penalty(f.ts, f.matrix(base), f.k, base, H_NS + lat * 1_000_000, intercept=True)
        m1 = C.fit_ridge(f.matrix(base), f.k, base, pen, intercept=True)
        m2 = C.fit_ridge(f.matrix(ext), f.k, ext, pen, intercept=True)
        e["H3b"] = {"penalty": pen, "cv": cv, "base": _model(m1), "ext": _model(m2), "coef_extra": float(m2.coef[-1])}
        # H2's M_F: the same Odd features as M_U, with an intercept, on the GROSS markout k + m.
        pen_f, cv_f = C.choose_penalty(f.ts, f.matrix(C.ODD), f.k + MAKER_BPS, C.ODD, H_NS + lat * 1_000_000, intercept=True)
        mf = C.fit_ridge(f.matrix(C.ODD), f.k + MAKER_BPS, C.ODD, pen_f, intercept=True)
        e["M_F"] = {"penalty": pen_f, "cv": cv_f, "model": _model(mf), "train_fills": int(f.k.size)}
        if lat == 100:
            C.write_model(mf, C.ROOT / "configs/models/ada_mf_fill_markout.model", name="ada_mf_fill_markout", target="fill_markout_bps",
                          trained_on=f"{C.TRAIN[0]}..{C.TRAIN[-1]} probe fills")
        out[str(lat)] = e
        print(lat, json.dumps(e["drift_check"]), "H3b pen", pen, "coef", round(e["H3b"]["coef_extra"], 4), "M_F pen", pen_f, file=sys.stderr)
    export_policy_models()
    C.save("fill_models", out)
    return out


def export_policy_models() -> None:
    """M_U and the imbalance filter, written in the fill_markout_bps form that passive_maker reads.

    M_U = alpha/2 + E[r10 | x] (section 3.4); its intercept is a constant and does not change the ranking,
    because the quoting threshold is matched to a fill count. The imbalance filter is signed ImbL1 alone.
    """
    models = json.loads((C.RESULTS / "forecast_models.json").read_text())
    mu = _ridge(models["ADAUSDT_100"]["H1"]["ext"])  # ridge on all Odd features: the deployable return model
    d = read_features(C.ROOT / f"data/features/{SYMBOL}_train_100.f64")
    bid, ask = d.column("bid"), d.column("ask")
    ok = np.isfinite(bid) & np.isfinite(ask)
    half_spread = float(np.mean(1e4 * (ask[ok] - bid[ok]) / (ask[ok] + bid[ok])))
    mu.intercept = half_spread
    C.write_model(mu, C.ROOT / "configs/models/ada_mu_fill_markout.model", name="ada_mu_fill_markout", target="fill_markout_bps",
                  trained_on=f"{C.TRAIN[0]}..{C.TRAIN[-1]} grid returns")
    i = mu.names.index("ImbL1")
    imb = C.Ridge(["ImbL1"], np.array([0.0]), np.array([mu.scale[i]]), np.array([1.0]), 0.0, 0.0)
    C.write_model(imb, C.ROOT / "configs/models/ada_imbalance_filter.model", name="ada_imbalance_filter", target="fill_markout_bps",
                  trained_on=f"{C.TRAIN[0]}..{C.TRAIN[-1]} scale only")


def evaluate(period: str) -> dict:
    models = json.loads((C.RESULTS / "fill_models.json").read_text())
    out = {}
    for lat in (100, 165):
        f = load_fills(period, lat)
        m1, m2 = _ridge(models[str(lat)]["H3b"]["base"]), _ridge(models[str(lat)]["H3b"]["ext"])
        f1, f2 = m1.predict(f.matrix(m1.names)), m2.predict(f.matrix(m2.names))
        # Fills in time order: lags of at least 2h = 20 fills; the bootstrap block still spans >= 600 s.
        res = C.nested_test(f.ts, f.k, f1, f2, step_s=1.0, horizon_s=C.HORIZON_S)
        out[str(lat)] = res.as_dict() | {"coef_extra": models[str(lat)]["H3b"]["coef_extra"], "delta_min": models[str(lat)]["delta_min"],
                                         "drift_check": drift_check(f)}
        print(period, lat, round(res.delta_r2, 6), round(res.p, 4), f"{res.days_positive}/{res.days}", json.dumps(out[str(lat)]["drift_check"]), file=sys.stderr)
    return out


def main(argv=None) -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=["fit", "evaluate"])
    ap.add_argument("period", nargs="?", default="valid", choices=["valid"])
    a = ap.parse_args(argv)
    if a.what == "fit":
        fit()
    else:
        C.save(f"fills_{a.period}", evaluate(a.period))


if __name__ == "__main__":
    main()

"""H1 (liquidity migration) and H3a (latent price dislocation) on returns: docs/hypotheses.md sections 2 and 4.

    python -m research.experiments.forecast fit              # training days only: penalties, models, validity checks
    python -m research.experiments.forecast evaluate valid   # gate 1

The final test is opened by research.experiments.final, once, for all hypotheses together.
Models are fitted once on training days and never refitted.
"""
from __future__ import annotations

import argparse
import json
import sys

import numpy as np

from research.experiments import common as C
from research.validation import leakage_check

H_NS = C.HORIZON_S * C.SECOND_NS

SPECS = {
    "H1": {"base": [f for f in C.ODD if f != "Migration5s"], "extra": "Migration5s"},
    "H3a": {"base": [f for f in C.ODD if f not in ("Disloc60s", "Disloc600s")] + ["OwnDev60"], "extra": "Disloc60s"},
}
SYMBOLS = {"ADAUSDT": "primary", "DOGEUSDT": "secondary"}
LATENCIES = (100, 165)


def models_path():
    return C.RESULTS / "forecast_models.json"


def fit() -> dict:
    out = {}
    for sym in SYMBOLS:
        for lat in LATENCIES:
            g = C.load_grid(sym, "train", lat)
            key = f"{sym}_{lat}"
            sigma = float(g.y.std())
            entry = {"rows": int(g.y.size), "valid_share": g.valid_share, "sigma_y_bps": sigma, "delta_min": C.delta_min(sigma)}
            for h, spec in SPECS.items():
                base, ext = spec["base"], spec["base"] + [spec["extra"]]
                pen, cv = C.choose_penalty(g.ts, g.matrix(base), g.y, base, H_NS + lat * 1_000_000)
                m1 = C.fit_ridge(g.matrix(base), g.y, base, pen)
                m2 = C.fit_ridge(g.matrix(ext), g.y, ext, pen)
                entry[h] = {"penalty": pen, "cv": cv, "base": _model(m1), "ext": _model(m2), "coef_extra": float(m2.coef[-1])}
                # The H3a models contain OwnDev60, a research-only baseline term the engine does not compute.
                if sym == "ADAUSDT" and lat == 100 and h == "H1":
                    C.write_model(m2, C.ROOT / "configs/models/ada_h1_return.model", name="ada_h1_return",
                                  target="return_bps", trained_on=f"{C.TRAIN[0]}..{C.TRAIN[-1]}")
            entry["validity"] = validity(g, sym, lat)
            out[key] = entry
            print(key, json.dumps({k: v for k, v in entry.items() if k in ("rows", "valid_share", "sigma_y_bps", "delta_min")}),
                  {h: (entry[h]["penalty"], round(entry[h]["coef_extra"], 4)) for h in SPECS}, file=sys.stderr)
    C.save("forecast_models", out)
    return out


def _model(m: C.Ridge) -> dict:
    return {"names": m.names, "mean": m.mean.tolist(), "scale": m.scale.tolist(), "coef": m.coef.tolist(), "intercept": m.intercept, "penalty": m.penalty}


def _ridge(d: dict) -> C.Ridge:
    return C.Ridge(d["names"], np.array(d["mean"]), np.array(d["scale"]), np.array(d["coef"]), d["intercept"], d["penalty"])


def validity(g: C.Grid, sym: str, lat: int) -> dict:
    """Section 1.5 checks on training days: shifted-label leakage test and the 100 ms delayed label."""
    names = SPECS["H1"]["base"] + ["Migration5s", "Disloc60s", "Disloc600s", "OwnDev60"]
    names = list(dict.fromkeys(names))
    X = g.matrix(names)
    split = C.day_ns(C.TRAIN[6])
    tr = g.ts + H_NS + lat * 1_000_000 + C.EMBARGO_NS <= split
    te = g.ts >= split
    mean, scale = C.standardiser(X[tr], names, False)
    Z = np.clip((X - mean) / scale, -C.CLIP_Z, C.CLIP_Z)
    A = Z[tr].T @ Z[tr]

    def score(labels: np.ndarray) -> float:
        w = np.linalg.solve(A, Z[tr].T @ labels[tr])
        return C.r2(labels[te], Z[te] @ w)

    lk = leakage_check(score, g.y, method="shift", n_draws=50, seed=1)
    late = C.load_grid(sym, "train", lat, label_delay_extra_ns=100_000_000)
    common = np.intersect1d(g.ts, late.ts, return_indices=True)
    y_late = np.full(g.y.size, np.nan)
    y_late[common[1]] = late.y[common[2]]
    ok = np.isfinite(y_late)
    w = np.linalg.solve(A, Z[tr & ok].T @ y_late[tr & ok]) if (tr & ok).any() else None
    r2_late = C.r2(y_late[te & ok], Z[te & ok] @ w)
    r2_now = lk.score
    return {"leakage": {"score": lk.score, "null_mean": float(lk.null_scores.mean()), "leak_p": lk.leak_p_value, "passed": bool(lk.passed)},
            "delayed_label": {"r2": r2_now, "r2_100ms_later": r2_late,
                              "passed": bool(r2_now <= 0 or r2_late >= 0.5 * r2_now)},
            "valid_rows": {"share": g.valid_share, "passed": g.valid_share >= 0.95}}


def evaluate(period: str, *, placebo_dir: str | None = None) -> dict:
    models = json.loads(models_path().read_text())
    out = {}
    for sym in SYMBOLS:
        for lat in LATENCIES:
            key = f"{sym}_{lat}"
            g = C.load_grid(sym, period, lat)
            entry = {"rows": int(g.y.size), "valid_share": g.valid_share, "sigma_y_bps": float(g.y.std())}
            for h, spec in SPECS.items():
                m1, m2 = _ridge(models[key][h]["base"]), _ridge(models[key][h]["ext"])
                f1, f2 = m1.predict(g.matrix(m1.names)), m2.predict(g.matrix(m2.names))
                res = C.nested_test(g.ts, g.y, f1, f2, step_s=1, horizon_s=C.HORIZON_S)
                entry[h] = res.as_dict() | {"coef_extra": models[key][h]["coef_extra"], "r2_base": C.r2(g.y, f1), "r2_ext": C.r2(g.y, f2),
                                            "r2_b1": None, "delta_min": models[key]["delta_min"]}
            out[key] = entry
            print(key, {h: (round(entry[h]["delta_r2"], 6), round(entry[h]["p"], 4), f'{entry[h]["days_positive"]}/{entry[h]["days"]}') for h in SPECS}, file=sys.stderr)
    return out


def placebo(period: str) -> dict:
    """H3a condition 6: the same model on features whose leader is one hour old."""
    models = json.loads(models_path().read_text())
    out = {}
    for sym in SYMBOLS:
        key = f"{sym}_100"
        d = C.read_features(C.ROOT / f"data/features/{sym}_{period}_placebo_100.f64")
        real = C.load_grid(sym, period, 100)
        X = {n: d.column(n) for n in C.ODD}
        idx = np.searchsorted(d.ts_ns, real.ts)
        ok = (idx < d.ts_ns.size) & (d.ts_ns[np.minimum(idx, d.ts_ns.size - 1)] == real.ts) & (d.column("valid")[np.minimum(idx, d.ts_ns.size - 1)] > 0)
        m1, m2 = _ridge(models[key]["H3a"]["base"]), _ridge(models[key]["H3a"]["ext"])
        Xp = np.column_stack([(X[n][idx[ok]] if n in X else real.X[n][ok]) for n in m2.names])
        f1 = m1.predict(real.matrix(m1.names)[ok])
        f2 = m2.predict(Xp)
        res = C.nested_test(real.ts[ok], real.y[ok], f1, f2, step_s=1, horizon_s=C.HORIZON_S)
        out[key] = res.as_dict()
        print("placebo", key, round(res.delta_r2, 6), file=sys.stderr)
    return out


def main(argv=None) -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("what", choices=["fit", "evaluate"])
    ap.add_argument("period", nargs="?", default="valid", choices=["valid"])
    a = ap.parse_args(argv)
    if a.what == "fit":
        fit()
    else:
        res = evaluate(a.period)
        try:
            res["placebo"] = placebo(a.period)
        except FileNotFoundError as e:
            res["placebo"] = {"missing": str(e)}
        C.save(f"forecast_{a.period}", res)


if __name__ == "__main__":
    main()

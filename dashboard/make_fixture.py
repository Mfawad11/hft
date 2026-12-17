#!/usr/bin/env python3
"""Writes an invented run directory for developing and testing the dashboard. NOT a trading result.

  dashboard/make_fixture.py --out runs --scenario stress --follow

Everything is marked mode "fixture". Prices, fills, fees, positions and PnL come from one seeded
simulation, so the files reconcile with each other the way a real run's must.

Scenarios: normal, stress (limits nearly used up, breaker tripped, strategy suspended), halted (kill
switch latched), young (20 minutes old: most statistics cannot be computed yet).
--follow keeps rewriting state.json and appending equity rows; without it the state goes stale,
which is how to look at the stale display.
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import os
import random
import sys
import time
from pathlib import Path
from typing import Any

NS = 1_000_000_000
CAPITAL = 10_000.0
MAKER_BPS, TAKER_BPS = 2.0, 5.5
STRATEGIES = ("passive_maker", "imbalance_taker")
#          symbol      tick     start    vol per sqrt(min) in bps   spread in ticks
MARKETS = (("ADAUSDT", 0.0001, 0.1236, 6.0, 1), ("DOGEUSDT", 0.00001, 0.04441, 7.0, 1))
SCENARIOS = ("normal", "stress", "halted", "young")
EQUITY_COLS = ["ts_ns", "equity", "realized", "unrealized", "fees", "funding", "gross_exposure", "net_exposure", "drawdown", "open_orders"]
FILL_COLS = ["recv_ns", "exch_ns", "symbol", "side", "px", "qty", "notional", "fee", "maker", "strategy", "order_id", "exec_id", "mid", "position_after"]


class Sim:
    def __init__(self, seed: int, start_ns: int, step_s: float):
        self.rng = random.Random(seed)
        self.now, self.step_s = start_ns, step_s
        self.mid = {m[0]: m[2] for m in MARKETS}
        self.pos = {(s, m[0]): 0.0 for s in STRATEGIES for m in MARKETS}
        self.net = {m[0]: [0.0, 0.0] for m in MARKETS}  # symbol -> [position, average price], average cost
        self.cash = dict.fromkeys(STRATEGIES, 0.0)  # trading cash flow net of fees and funding
        self.realized = self.fees = self.funding = 0.0
        self.peak, self.n_fills = CAPITAL, 0
        self.recent: list[dict[str, Any]] = []
        self.loss_drift = 0.0  # scenarios use this to steer into a drawdown

    def step(self) -> list[dict[str, Any]]:
        """Advances the market by one step and returns the fills that happened."""
        prev, self.now = self.now, self.now + int(self.step_s * NS)
        minutes, fills = self.step_s / 60, []
        for sym, tick, _, vol, _ in MARKETS:
            inv = sum(self.pos[s, sym] for s in STRATEGIES) * self.mid[sym]
            move = self.rng.gauss(0, vol * math.sqrt(minutes)) - self.loss_drift * math.copysign(1, inv or 1) * minutes
            self.mid[sym] = max(tick * 10, self.mid[sym] * (1 + move / 1e4))
            if self.rng.random() < 1 - math.exp(-0.07 * minutes):
                fills.append(self._fill(sym, tick, inv))
        if prev // (8 * 3600 * NS) != self.now // (8 * 3600 * NS):
            for (s, sym), q in self.pos.items():
                paid = q * self.mid[sym] * 0.0001
                self.funding += paid
                self.cash[s] -= paid
        return fills

    def _fill(self, sym: str, tick: float, inventory: float) -> dict[str, Any]:
        rng = self.rng
        maker = rng.random() < 0.82
        strat = STRATEGIES[0] if maker else STRATEGIES[1]
        buy = rng.random() < 0.5 - max(-0.42, min(0.42, inventory / 900))
        px = round(round(self.mid[sym] / tick) * tick, 6)
        bid, ask = (px, px + tick) if px <= self.mid[sym] else (px - tick, px)
        px = round((bid if buy else ask) if maker else (ask if buy else bid), 6)
        qty = float(round(rng.uniform(60, 260) / px))
        q = qty if buy else -qty
        self.pos[strat, sym] += q
        pos, avg = self.net[sym]
        if pos * q < 0:
            self.realized += math.copysign(min(abs(q), abs(pos)), pos) * (px - avg)
            avg = avg if abs(q) < abs(pos) else px if abs(q) > abs(pos) else 0.0
        else:
            avg = (avg * pos + px * q) / (pos + q)
        self.net[sym] = [pos + q, avg]
        fee = px * qty * (MAKER_BPS if maker else TAKER_BPS) / 1e4
        self.fees += fee
        self.cash[strat] -= q * px + fee
        self.n_fills += 1
        row = {"recv_ns": self.now, "exch_ns": self.now - 104_000_000, "symbol": sym, "side": "Buy" if buy else "Sell", "px": px,
               "qty": qty, "notional": round(px * qty, 6), "fee": round(fee, 8), "maker": int(maker), "strategy": strat,
               "order_id": 1_900_000_000_000_000 + self.n_fills, "exec_id": self.n_fills, "mid": round(self.mid[sym], 7),
               "position_after": pos + q}
        self.recent = [row, *self.recent][:20]
        return row

    def pnl_by_strategy(self) -> dict[str, float]:
        return {s: self.cash[s] + sum(self.pos[s, m[0]] * self.mid[m[0]] for m in MARKETS) for s in STRATEGIES}

    def equity_row(self) -> dict[str, Any]:
        by = self.pnl_by_strategy()
        equity = CAPITAL + sum(by.values())
        self.peak = max(self.peak, equity)
        net = {m[0]: sum(self.pos[s, m[0]] for s in STRATEGIES) * self.mid[m[0]] for m in MARKETS}
        return {"ts_ns": self.now, "equity": equity, "realized": self.realized,
                "unrealized": equity - CAPITAL - self.realized + self.fees + self.funding, "fees": self.fees, "funding": self.funding,
                "gross_exposure": sum(map(abs, net.values())), "net_exposure": sum(net.values()), "drawdown": self.peak - equity,
                "open_orders": 4, **{f"pnl_{s}": v for s, v in by.items()}}


def latency_table(rng: random.Random, n: int, slow: float) -> dict[str, dict[str, float]]:
    """Log-normal shapes with a heavier upper tail, in ns."""
    out = {}
    for stage, (median, spread, scale) in {
        "feed": (94e6, 0.16, 1), "parse": (680, 0.28, 1), "queue": (240, 0.55, 1), "book": (72, 0.30, 1), "features": (310, 0.22, 1),
        "decide": (190, 0.30, 1), "risk": (58, 0.25, 0.02), "submit": (130, 0.30, 0.02), "tick_to_order": (1850, 0.30, 0.02),
        "order_ack": (212e6, 0.12, 0.02),
    }.items():
        median *= slow if stage not in ("feed", "order_ack") else 1
        x = sorted(median * math.exp(rng.gauss(0, spread)) * (1 + 14 * (rng.random() < 0.002)) for _ in range(4000))
        count = max(int(n * scale), 1)
        out[stage] = {"count": count, "mean": sum(x) / len(x), "p50": x[2000], "p90": x[3600], "p99": x[3960], "p999": x[3995], "max": x[-1] * 1.8}
    return out


def state(sim: Sim, scenario: str, run_id: str, started: int, messages: int, now_ns: int) -> dict[str, Any]:
    row, stress, halted = sim.equity_row(), scenario == "stress", scenario == "halted"
    peak = row["equity"] + row["drawdown"]
    dd_limit = row["drawdown"] / 0.87 if stress else row["drawdown"] / 1.02 if halted else 0.02 * peak
    day_limit = dd_limit * 0.6
    day_loss = day_limit * (0.64 if stress else 1.04 if halted else 0.08)
    positions, orders, market = [], [], []
    for i, (sym, tick, _, _, spread) in enumerate(MARKETS):
        (q, avg), mid = sim.net[sym], sim.mid[sym]
        bid = round(math.floor(mid / tick) * tick, 6)
        ask = round(bid + spread * tick * (3 if stress and i == 1 else 1), 6)
        if q:
            positions.append({"symbol": sym, "qty": q, "avg_px": avg, "mark": mid, "notional": q * mid, "unrealized": q * (mid - avg)})
        for side, px in (("Buy", bid), ("Sell", ask)):
            if halted or (stress and i == 1):
                continue
            orders.append({"id": 1_900_000_000_900_000 + 2 * i + (side == "Sell"), "symbol": sym, "side": side, "px": px,
                           "qty": float(round(120 / px)), "filled": float(round(40 / px)) if i == 0 and side == "Buy" else 0.0, "state": "Live",
                           "strategy": "passive_maker", "age_ms": 1840 + 3121 * i + (700 if side == "Sell" else 0)})
        market.append({"symbol": sym, "bid": bid, "ask": ask, "spread_bps": (ask - bid) / mid * 1e4,
                       "regime": "WideSpread" if stress and i == 1 else "Normal", "book_valid": True, "age_ms": 38 + 41 * i})
    market.append({"symbol": "BTCUSDT", "bid": 44689.3, "ask": 44689.4, "spread_bps": 0.022, "regime": "HighVol" if stress else "Normal",
                   "book_valid": True, "age_ms": 12})
    by = sim.pnl_by_strategy()
    count = {s: sum(1 for f in sim.recent if f["strategy"] == s) for s in STRATEGIES}
    return {
        "schema": 1, "mode": "fixture", "run_id": run_id, "ts_ns": now_ns, "started_ns": started, "config_hash": "f1x70re000000000",
        "trading": {"capital": CAPITAL, "equity": row["equity"], "realized": row["realized"], "unrealized": row["unrealized"],
                    "fees": row["fees"], "funding": row["funding"], "fills": sim.n_fills, "win_rate": None, "profit_factor": None,
                    "positions": positions, "orders": orders,
                    "recent_fills": [{"ts_ns": f["recv_ns"], **{k: f[k] for k in ("symbol", "side", "px", "qty", "fee", "strategy")},
                                      "maker": bool(f["maker"])} for f in sim.recent]},
        "strategies": [{"name": s, "pnl": by[s], "fills": count[s] if scenario == "young" else round(sim.n_fills * (0.82 if i == 0 else 0.18)),
                        "enabled": not (halted or (stress and i == 1)),
                        "suspended_reason": "kill switch" if halted else "strategy loss limit" if stress and i == 1 else None}
                       for i, s in enumerate(STRATEGIES)],
        "risk": {
            "state": "Halted" if halted else "Normal", "kill_reason": "DailyLoss" if halted else "None",
            "limits": [
                {"name": "position_notional", "value": max((abs(p["notional"]) for p in positions), default=0), "limit": 1000, "unit": "USDT"},
                {"name": "gross_exposure", "value": row["gross_exposure"], "limit": 2000, "unit": "USDT"},
                {"name": "leverage", "value": row["gross_exposure"] / row["equity"], "limit": 1.0, "unit": "x"},
                {"name": "daily_loss", "value": day_loss, "limit": day_limit, "unit": "USDT"},
                {"name": "drawdown", "value": row["drawdown"] / peak * 100, "limit": dd_limit / peak * 100, "unit": "%"},
                {"name": "open_orders", "value": len(orders), "limit": 16, "unit": "orders"},
                {"name": "strategy_notional", "value": row["gross_exposure"] * 0.8, "limit": 1000, "unit": "USDT"},
                {"name": "strategy_daily_loss", "value": day_loss * 0.7, "limit": 50, "unit": "USDT"},
            ],
            "breakers": [{"name": "stale_data", "tripped": False}, {"name": "connectivity", "tripped": False},
                         {"name": "volatility", "tripped": stress}, {"name": "latency", "tripped": False}],
            "rejects": {"MaxPosition": 14, "MaxSpread": 203, "Volatility": 57} if stress else {"MaxPosition": 3}},
        "latency": latency_table(random.Random(7), messages, 2.4 if stress else 1.0),
        "market": market,
        "feed": {"connected": True, "reconnects": 3 if stress else 1, "gaps": 2 if stress else 0, "messages": messages, "clock_offset_ms": 1.8},
    }


def write_atomic(path: Path, obj: Any) -> None:
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(obj, allow_nan=False))
    os.replace(tmp, path)


def fmt(v: Any) -> Any:
    return f"{v:.8f}" if isinstance(v, float) else v


def generate(root: Path, scenario: str, days: float, seed: int, now_ns: int) -> tuple[Path, Sim, dict[str, Any]]:
    """Writes the complete run and returns what --follow needs to continue it."""
    step_s = 1.0 if scenario == "young" else 60.0
    steps = 1200 if scenario == "young" else int(days * 1440)
    start = now_ns - int(steps * step_s * NS)
    run_id = f"fixture-{scenario}"
    out = root / run_id
    out.mkdir(parents=True, exist_ok=True)
    for old in ("KILL", "state.json"):
        (out / old).unlink(missing_ok=True)
    sim = Sim(seed, start, step_s)
    meta = {"run_id": run_id, "mode": "fixture", "note": "invented data for dashboard development, not a trading result",
            "config_hash": "f1x70re000000000", "symbols": ["ADAUSDT", "DOGEUSDT", "BTCUSDT"], "start_ns": start, "end_ns": None, "seed": seed,
            "fees": {"maker_bps": MAKER_BPS, "taker_bps": TAKER_BPS}, "latency": {"feed_ms": 94, "order_ms": 106}, "data_files": [], "build": "fixture"}
    (out / "meta.json").write_text(json.dumps(meta, indent=1))
    (out / "config.ini").write_text("# Generated by dashboard/make_fixture.py. Not a trading configuration.\n")
    with open(out / "equity.csv", "w", newline="") as fe, open(out / "fills.csv", "w", newline="") as ff:
        eq = csv.DictWriter(fe, EQUITY_COLS + [f"pnl_{s}" for s in STRATEGIES], lineterminator="\n")
        fl = csv.DictWriter(ff, FILL_COLS, lineterminator="\n")
        eq.writeheader()
        fl.writeheader()
        eq.writerow({k: fmt(v) for k, v in sim.equity_row().items()})
        for i in range(steps):
            sim.loss_drift = 1.1 if scenario in ("stress", "halted") and i > steps - 420 else 0.0
            for f in sim.step():
                fl.writerow({k: fmt(v) for k, v in f.items()})
            eq.writerow({k: fmt(v) for k, v in sim.equity_row().items()})
    messages = int(steps * step_s * 23)
    st = state(sim, scenario, run_id, start, messages, now_ns)
    write_atomic(out / "state.json", st)
    write_atomic(out / "latency.json", st["latency"])
    write_atomic(out / "summary.json", {"fills": sim.n_fills, "orders": sim.n_fills * 9, "note": "fixture"})
    return out, sim, {"scenario": scenario, "run_id": run_id, "started": start, "messages": messages}


def follow(out: Path, sim: Sim, ctx: dict[str, Any]) -> None:
    """Behaves like an engine: state twice a second, an equity row per sampling interval, and it obeys
    the KILL file so that the whole request/acknowledge path can be exercised."""
    sim.loss_drift, next_row = 0.0, sim.now + int(sim.step_s * NS)
    while True:
        now = time.time_ns()
        if (out / "KILL").exists():
            ctx["scenario"] = "halted"
        if now >= next_row and ctx["scenario"] != "halted":
            fills = sim.step()
            sim.now = now
            with open(out / "equity.csv", "a") as f:
                f.write(",".join(str(fmt(v)) for v in sim.equity_row().values()) + "\n")
            with open(out / "fills.csv", "a") as f:
                for x in fills:
                    f.write(",".join(str(fmt(v)) for v in x.values()) + "\n")
            next_row = now + int(sim.step_s * NS)
        ctx["messages"] += 11
        write_atomic(out / "state.json", state(sim, ctx["scenario"], ctx["run_id"], ctx["started"], ctx["messages"], time.time_ns()))
        time.sleep(0.5)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--out", type=Path, default=Path("runs"), help="directory for run directories")
    p.add_argument("--scenario", choices=SCENARIOS, default="normal")
    p.add_argument("--days", type=float, default=9)
    p.add_argument("--seed", type=int, default=11)
    p.add_argument("--follow", action="store_true", help="keep updating until interrupted")
    a = p.parse_args()
    out, sim, ctx = generate(a.out, a.scenario, a.days, a.seed, time.time_ns())
    print(f"wrote {out} (invented data)", file=sys.stderr)
    if a.follow:
        try:
            follow(out, sim, ctx)
        except KeyboardInterrupt:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())

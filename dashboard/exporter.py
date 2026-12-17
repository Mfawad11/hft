"""Prometheus text exposition (format 0.0.4) of one run.

Two rules keep alerts honest:
  * a value the engine did not report is omitted, never exported as 0;
  * when the state is stale only the age, freshness and kill-request series are exported. Repeating
    the last PnL or breaker state would make dead data look current to Prometheus.
"""
from __future__ import annotations

from typing import Any

from rundata import RunData, num

QUANTILES = (("p50", "0.5"), ("p90", "0.9"), ("p99", "0.99"), ("p999", "0.999"))
RISK_STATES = ("Disarmed", "Normal", "ReduceOnly", "Halted")


def _label(v: Any) -> str:
    return str(v).replace("\\", "\\\\").replace("\n", "\\n").replace('"', '\\"')


class Exposition:
    def __init__(self, **common: str):
        self.common = common
        self.families: dict[str, tuple[str, str, list[str]]] = {}

    def add(self, name: str, kind: str, help_: str, value: Any, suffix: str = "", scale: float = 1.0, **labels: Any) -> None:
        if isinstance(value, bool):
            value = int(value)
        value = num(value)
        if value is None:
            return
        samples = self.families.setdefault(name, (kind, help_, []))[2]
        pairs = ",".join(f'{k}="{_label(v)}"' for k, v in {**self.common, **labels}.items())
        samples.append(f"{name}{suffix}{{{pairs}}} {value * scale if scale != 1.0 else value!r}" if pairs
                       else f"{name}{suffix} {value * scale if scale != 1.0 else value!r}")

    def text(self) -> str:
        out = []
        for name, (kind, help_, samples) in self.families.items():
            out += [f"# HELP {name} {help_}", f"# TYPE {name} {kind}", *samples]
        return "\n".join(out) + "\n"


def _d(x: Any) -> dict[str, Any]:
    return x if isinstance(x, dict) else {}


def _items(x: Any) -> list[dict[str, Any]]:
    return [i for i in x if isinstance(i, dict)] if isinstance(x, list) else []


def render(run: RunData | None, now_ns: int) -> str:
    if run is None:
        e = Exposition()
        e.add("hft_state_fresh", "gauge", "1 while the engine keeps its state file up to date.", 0)
        return e.text()

    mode, conflict = run.mode()
    fresh = run.freshness(now_ns)
    live = fresh["status"] == "running"
    e = Exposition(mode=mode)
    e.add("hft_state_fresh", "gauge", "1 while the engine keeps its state file up to date.", live)
    e.add("hft_state_age_seconds", "gauge", "Seconds since the engine last wrote its state.", fresh["age_s"])
    e.add("hft_mode_conflict", "gauge", "1 if the run's files disagree about its mode.", conflict is not None)
    kill = run.kill_status()
    e.add("hft_kill_requested", "gauge", "1 if a KILL file exists in the run directory.", kill["requested"])
    e.add("hft_kill_acknowledged", "gauge", "1 if the engine reported Halted after the request.", kill["acknowledged"])
    if not live:
        return e.text()

    s = run.state or {}
    e.add("hft_run_info", "gauge", "Identity of the running engine.", 1, run_id=run.id, config_hash=s.get("config_hash") or "")
    t = _d(s.get("trading"))
    for key, name, help_ in (
        ("capital", "hft_capital_usdt", "Initial capital."),
        ("equity", "hft_equity_usdt", "Capital plus net PnL."),
        ("realized", "hft_pnl_realized_usdt", "Realised PnL before fees and funding."),
        ("unrealized", "hft_pnl_unrealized_usdt", "Unrealised PnL at mark."),
        ("fees", "hft_fees_paid_usdt", "Net fees paid, negative after rebates."),
        ("funding", "hft_funding_paid_usdt", "Net funding paid."),
    ):
        e.add(name, "gauge", help_, t.get(key))
    if num(t.get("equity")) is not None and num(t.get("capital")) is not None:
        e.add("hft_pnl_net_usdt", "gauge", "Equity minus initial capital.", t["equity"] - t["capital"])
    e.add("hft_fills_total", "counter", "Fills since start.", t.get("fills"))
    if isinstance(t.get("orders"), list):
        e.add("hft_open_orders", "gauge", "Orders the engine considers open.", len(t["orders"]))
    for p in _items(t.get("positions")):
        e.add("hft_position_notional_usdt", "gauge", "Signed position value at mark.", p.get("notional"), symbol=p.get("symbol"))

    for x in _items(s.get("strategies")):
        n = x.get("name")
        e.add("hft_strategy_pnl_usdt", "gauge", "Net PnL by strategy.", x.get("pnl"), strategy=n)
        e.add("hft_strategy_fills_total", "counter", "Fills by strategy.", x.get("fills"), strategy=n)
        e.add("hft_strategy_enabled", "gauge", "0 while a strategy is suspended.", x.get("enabled"), strategy=n)

    r = _d(s.get("risk"))
    state = r.get("state")
    if state is not None:
        for known in RISK_STATES:
            e.add("hft_risk_state", "gauge", "Risk engine state, 1 for the current one.", known == state, state=known)
        e.add("hft_kill_switch_active", "gauge", "1 while the risk engine is halted.", state == "Halted")
    for x in _items(r.get("limits")):
        v, lim, name = num(x.get("value")), num(x.get("limit")), x.get("name")
        e.add("hft_risk_limit_value", "gauge", "Current value of a limited quantity.", v, limit=name, unit=x.get("unit") or "")
        e.add("hft_risk_limit_max", "gauge", "Configured hard limit.", lim, limit=name, unit=x.get("unit") or "")
        if v is not None and lim:
            e.add("hft_risk_limit_utilisation_ratio", "gauge", "Value divided by its limit.", abs(v) / abs(lim), limit=name)
    for x in _items(r.get("breakers")):
        e.add("hft_breaker_tripped", "gauge", "1 while a circuit breaker rejects new risk.", x.get("tripped"), breaker=x.get("name"))
    for reason, n in _d(r.get("rejects")).items():
        e.add("hft_risk_rejects_total", "counter", "Orders refused by the risk engine.", n, reason=reason)

    for stage, h in _d(s.get("latency")).items():
        h = _d(h)
        if not num(h.get("count")):
            continue
        family = ("hft_latency_seconds", "summary", "Latency by pipeline stage since start.")
        for key, q in QUANTILES:
            e.add(*family, h.get(key), scale=1e-9, stage=stage, quantile=q)
        if num(h.get("mean")) is not None:
            e.add(*family, h["mean"] * h["count"], "_sum", 1e-9, stage=stage)
        e.add(*family, h["count"], "_count", stage=stage)
        e.add("hft_latency_max_seconds", "gauge", "Largest latency seen since start.", h.get("max"), scale=1e-9, stage=stage)

    for m in _items(s.get("market")):
        sym = m.get("symbol")
        e.add("hft_book_valid", "gauge", "0 while the order book is known to be incomplete.", m.get("book_valid"), symbol=sym)
        e.add("hft_book_age_seconds", "gauge", "Time since the last market data message.", m.get("age_ms"), scale=1e-3, symbol=sym)
        e.add("hft_spread_bps", "gauge", "Quoted spread.", m.get("spread_bps"), symbol=sym)
    f = _d(s.get("feed"))
    e.add("hft_feed_connected", "gauge", "1 while the market data connection is up.", f.get("connected"))
    e.add("hft_feed_reconnects_total", "counter", "Market data reconnects since start.", f.get("reconnects"))
    e.add("hft_feed_gaps_total", "counter", "Sequence gaps since start.", f.get("gaps"))
    e.add("hft_feed_messages_total", "counter", "Market data messages since start.", f.get("messages"))
    e.add("hft_clock_offset_seconds", "gauge", "Venue clock minus local clock.", f.get("clock_offset_ms"), scale=1e-3)
    return e.text()

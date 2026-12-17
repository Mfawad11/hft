"""Evaluation report for one run directory.

    python -m research.report runs/<id> --trials 24 [--out results/<id>]

Writes report.md, its charts and metrics.json into one self-contained folder. The verdict applies
fixed criteria that do not depend on the outcome, and a loss is stated as plainly as a gain.
"""
from __future__ import annotations

import argparse
import json
import math
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import NamedTuple

import matplotlib.dates as mdates
import numpy as np
import polars as pl
from matplotlib.backends.backend_agg import FigureCanvasAgg
from matplotlib.figure import Figure
from matplotlib.patches import PathPatch
from matplotlib.path import Path as MplPath
from matplotlib.ticker import FuncFormatter, MaxNLocator

from . import metrics as mx
from . import stats
from .data import DAY_NS, HOUR_NS, ROOT, EventLog, MarketSummary, Run, load_run, market_summary
from .validation import read_accesses

CCY = "USDT"


@dataclass(frozen=True)
class Criteria:
    level: float = 0.95              # confidence of every interval
    min_dsr: float = 0.95
    min_trades: int = 400            # (1.96 / 0.1)^2: detects an edge of 0.1 standard deviations per trade
    max_participation: float = 0.05  # above this "our orders do not move the market" is not credible


class Check(NamedTuple):
    name: str
    required: str
    observed: str
    passed: bool


@dataclass(frozen=True)
class Evaluation:
    run: Run
    tracks: list[mx.Track]
    metrics: dict[str, dict[str, mx.Metric]]
    intervals: dict[str, dict[str, tuple[float, float]]]
    dsr: stats.DeflatedSharpe | None
    min_track_days: float | None  # days needed for significance at the observed Sharpe ratio
    n_trials: int | None
    integrity: list[Check]
    checks: list[Check]
    verdict: str
    reason: str
    curves: dict[str, mx.MarkoutCurve]
    participation: mx.Participation | None
    missing_files: list[str]


# --- Evaluation -----------------------------------------------------------------------------------


def load_market(run: Run) -> tuple[list[MarketSummary], list[str]]:
    """Market data of the traded symbols, from the event logs the run names. Also what is missing."""
    traded, found, missing = set(run.fills["symbol"].unique()), [], []
    for name in run.meta.get("data_files", []):
        path = next((p for p in (Path(name), ROOT / name) if p.exists()), None)
        if path is None:
            missing.append(name)
        elif path.suffix == ".evt" and EventLog(path).symbol in traded:
            found.append(market_summary(path))
    return found, missing


def check_integrity(run: Run) -> list[Check]:
    """Does the run agree with itself? A report on inconsistent books would be worthless."""
    e, f = run.equity, run.fills
    tol = max(0.01, 1e-6 * run.capital)
    off = float((e["equity"] - run.capital - e["realized"] - e["unrealized"] + e["fees"] + e["funding"]).abs().max())
    out = [Check("equity = capital + realized + unrealized - fees - funding", f"within {tol:.2f} {CCY}", f"largest error {off:.4f}", off <= tol)]
    seen = f.filter(pl.col("recv_ns") <= int(run.ts_ns[-1]))
    fee_off = abs(float(seen["fee"].sum()) - float(e["fees"][-1]))
    out.append(Check("fees in fills.csv match equity.csv", f"within {tol:.2f} {CCY}", f"difference {fee_off:.4f}", fee_off <= tol))
    if run.strategies:
        total = sum(float(e[f"pnl_{s}"][-1]) for s in run.strategies)
        diff = abs(total - (float(e["equity"][-1]) - run.capital))
        out.append(Check("strategy PnL adds up to portfolio net PnL", f"within {tol:.2f} {CCY}", f"difference {diff:.4f}", diff <= tol))
    if f.height:
        dup = f.height - f.select("symbol", "exec_id").n_unique()
        out.append(Check("execution ids are unique", "0 duplicates", f"{dup} duplicates", dup == 0))
        signed = pl.when(pl.col("side") == "Buy").then(pl.col("qty")).otherwise(-pl.col("qty"))
        pos = f.group_by("symbol").agg(signed.sum().alias("sum"), pl.col("position_after").last().alias("last"), pl.col("qty").sum().alias("vol"))
        worst = float(((pos["sum"] - pos["last"]).abs() / pos["vol"]).max())
        out.append(Check("fills add up to the reported position", "relative error below 1e-6", f"{worst:.1e}", worst < 1e-6))
    gaps = np.diff(run.ts_ns)
    late = int((gaps > 1.5 * np.median(gaps)).sum())
    out.append(Check("equity is sampled at a fixed interval", "no more than 1% late samples", f"{late} of {gaps.size}", late <= 0.01 * gaps.size))
    return out


def _money(v: float) -> str:
    return f"{v:,.2f} {CCY}"


def judge(m: dict[str, mx.Metric], ci: dict[str, tuple[float, float]], dsr: stats.DeflatedSharpe | None, n_trials: int | None,
          part: mx.Participation | None, integrity: list[Check], c: Criteria) -> tuple[list[Check], str, str]:
    """(criteria, verdict, reason). ACCEPT needs every criterion; a loss is a REJECT; the rest is INCONCLUSIVE."""
    net, trades = m["net_pnl"].value or 0.0, int(m["trades"].value or 0)
    band, pct = ci.get("net_pnl"), f"{c.level:.0%}"
    worst = max(part.by_symbol.values()) if part and part.by_symbol else None
    checks = [
        Check(f"Net PnL significantly positive ({pct} interval)", "lower bound > 0",
              f"{band[0]:,.2f} to {band[1]:,.2f} {CCY}" if band else "no interval: too little data", bool(band and band[0] > 0)),
        Check("Deflated Sharpe ratio", f"> {c.min_dsr}", "not computable" if dsr is None else f"{dsr.dsr:.3f} with {dsr.n_trials} trials" if n_trials else
              f"unknown: number of trials not declared (with a single trial it would be {dsr.dsr:.3f})", bool(dsr and n_trials and dsr.dsr > c.min_dsr)),
        Check("Closed trades", f">= {c.min_trades}", f"{trades:,}", trades >= c.min_trades),
        Check("Share of visible market volume", f"<= {c.max_participation:.1%} in every symbol",
              f"{worst:.2%} at most" if worst is not None else "unknown: no market data for the traded symbols", worst is not None and worst <= c.max_participation),
    ]
    broken = [i.name for i in integrity if not i.passed]
    span = f" ({pct} interval {band[0]:,.2f} to {band[1]:,.2f})" if band else ""
    if broken:
        return checks, "REJECT", f"The run's own numbers do not agree ({'; '.join(broken)}). Nothing below can be relied on."
    if trades == 0 and net == 0:
        return checks, "INCONCLUSIVE", "The strategy closed no trades, so there is nothing to judge."
    if net <= 0:
        sure = "The loss is statistically significant." if band and band[1] < 0 else "The loss is within noise, but nothing here suggests an edge."
        return checks, "REJECT", f"The run lost {_money(-net)} after costs{span}. {sure}"
    if worst is not None and worst > c.max_participation:
        return checks, "REJECT", f"The run made {_money(net)} after costs{span}, but took {worst:.1%} of market volume. At that size the simulated fills are not credible."
    if all(k.passed for k in checks):
        return checks, "ACCEPT", f"The run made {_money(net)} after costs{span} and meets every criterion."
    failed = "; ".join(k.name.split(" (")[0].lower() for k in checks if not k.passed)
    return checks, "INCONCLUSIVE", f"The run made {_money(net)} after costs{span}, but the evidence is insufficient. Not met: {failed}."


def evaluate(run: Run, *, n_trials: int | None = None, trial_sharpes=None, criteria: Criteria = Criteria(), n_boot: int = 2000,
             seed: int = 0, rf_annual: float = 0.0) -> Evaluation:
    tracks = mx.run_tracks(run)
    m = {t.name: mx.compute_metrics(t, rf_annual) for t in tracks}
    ci = {t.name: mx.metric_intervals(t, level=criteria.level, n_boot=n_boot, seed=seed, rf_annual=rf_annual) for t in tracks}
    r = tracks[0].returns(rf_annual)
    dsr = need = None
    if np.count_nonzero(r) >= mx.MIN_ACTIVE_BARS and r.std() > 0:
        dsr = stats.deflated_sharpe(r, n_trials or 1, trial_sharpes)
        length = stats.min_track_record_length(r)
        need = length * tracks[0].bar_ns / DAY_NS if length else None
    market, missing = load_market(run)
    curves, part = {}, None
    if market:
        part = mx.participation(run.fills, market, int(run.ts_ns[0]) - tracks[0].bar_ns, int(run.ts_ns[-1]))
        bps = mx.markouts(run.fills, market)
        maker = run.fills["maker"].to_numpy() == 1
        for name, sel in (("maker", maker), ("taker", ~maker)):
            if sel.any():
                curves[name] = mx.markout_curve(run.fills.filter(pl.Series(sel)), bps[sel], level=criteria.level, seed=seed)
    integrity = check_integrity(run)
    checks, verdict, reason = judge(m["portfolio"], ci["portfolio"], dsr, n_trials, part, integrity, criteria)
    return Evaluation(run, tracks, m, ci, dsr, need, n_trials, integrity, checks, verdict, reason, curves, part, missing)


# --- Charts ---------------------------------------------------------------------------------------
# Static light-mode images. Sizes are CSS pixels rendered at 2x; colours are slots 1, 2 and the
# blue/red diverging pair of the validated default palette.

BLUE, ORANGE, RED = "#257de0", "#f47230", "#ec4647"
INK, MUTED, GRID, AXIS = "#191919", "#666666", "#e7e7e7", "#c2c2c2"
PX = 0.75  # points per CSS pixel
WIDTH = 860


def _canvas(title: str, subtitle: str, height: int = 300, ratios: tuple[int, ...] = (1,), left: int = 72, right: int = 28, bottom: int = 36):
    fig = Figure(figsize=(WIDTH / 96, height / 96), dpi=192, facecolor="white")
    FigureCanvasAgg(fig)
    axes = fig.subplots(len(ratios), 1, sharex=True, squeeze=False, gridspec_kw={"height_ratios": ratios})[:, 0]
    fig.subplots_adjust(left=left / WIDTH, right=1 - right / WIDTH, top=1 - 66 / height, bottom=bottom / height, hspace=0.12)
    fig.text(16 / WIDTH, 1 - 24 / height, title, fontsize=15 * PX, fontweight="bold", color=INK)
    fig.text(16 / WIDTH, 1 - 44 / height, subtitle, fontsize=12 * PX, color=MUTED)
    for ax in axes:
        ax.set_axisbelow(True)
        ax.grid(axis="y", color=GRID, linewidth=PX)
        ax.tick_params(length=0, labelsize=11 * PX, labelcolor=MUTED, pad=5)
        for s in ax.spines.values():
            s.set_visible(False)
        ax.yaxis.set_major_locator(MaxNLocator(5))
        ax.yaxis.set_major_formatter(FuncFormatter(_tick))
    return fig, list(axes)


def _tick(v: float, _=None) -> str:
    if abs(v) >= 10_000:
        return f"{v / 1000:,.0f}K"
    return f"{v:,.10g}" if abs(v) >= 1 or v == 0 else f"{v:.3g}"


def _zero(ax) -> None:
    ax.axhline(0, color=AXIS, linewidth=PX, zorder=1.5)


def _reference(ax, value: float, label: str, vertical: bool = False) -> None:
    """Dashed reference line that carries its own name and number."""
    style = dict(color=MUTED, linewidth=1.5 * PX, linestyle=(0, (4, 2.7)), zorder=1.8)
    if vertical:
        ax.axvline(value, **style)
        ax.annotate(label, (value, 1), xycoords=("data", "axes fraction"), xytext=(4, -2), textcoords="offset points", fontsize=11 * PX, color=MUTED, va="top")
    else:
        ax.axhline(value, **style)
        ax.annotate(label, (1, value), xycoords=("axes fraction", "data"), xytext=(0, 3), textcoords="offset points", fontsize=11 * PX, color=MUTED, ha="right")


def _legend(fig, ax, handles) -> None:
    height = fig.get_figheight() * 96
    fig.legend(handles=handles, loc="upper right", bbox_to_anchor=(1 - 20 / WIDTH, 1 - 14 / height), ncols=len(handles), frameon=False,
               fontsize=12 * PX, labelcolor=INK, handlelength=1.4, columnspacing=1.4, borderaxespad=0)


def _bars(ax, at: np.ndarray, values: np.ndarray, colors: list[str], *, horizontal: bool = False, gap_px: float = 2.0) -> None:
    """Bars from zero with a rounded data end, at most 24 px thick. Axis limits must be final."""
    scale = ax.figure.dpi / 96
    to_px = ax.transData.transform
    slot = abs(np.diff(to_px([(0, 0), (1, 1)]), axis=0)[0][1 if horizontal else 0]) * (np.min(np.diff(at)) if len(at) > 1 else 1)
    thick = min(24 * scale, max(slot - gap_px * scale, scale))
    for x, v, c in zip(at, values, colors):
        if v == 0 or not np.isfinite(v):
            continue
        (cx, base), (_, end) = to_px([(x, 0), (x, v)]) if not horizontal else to_px([(0, x), (v, x)])[:, ::-1]
        r = math.copysign(min(4 * scale, abs(end - base), thick / 2), end - base)
        a, b, k = cx - thick / 2, cx + thick / 2, min(abs(r), thick / 2)
        pts = [(a, base), (a, end - r), (a, end), (a + k, end), (b - k, end), (b, end), (b, end - r), (b, base), (a, base)]
        codes = [MplPath.MOVETO, MplPath.LINETO, MplPath.CURVE3, MplPath.CURVE3, MplPath.LINETO, MplPath.CURVE3, MplPath.CURVE3, MplPath.LINETO, MplPath.CLOSEPOLY]
        ax.add_patch(PathPatch(MplPath([(q, p) for p, q in pts] if horizontal else pts, codes), facecolor=c, edgecolor="none", transform=None, zorder=2))


def _signed(values) -> list[str]:
    return [BLUE if v >= 0 else RED for v in values]


def _limits(values, pad: float = 0.12) -> tuple[float, float]:
    lo, hi = min(float(np.min(values)), 0.0), max(float(np.max(values)), 0.0)
    room = (hi - lo or 1.0) * pad
    return (lo - room if lo < 0 else 0.0, hi + room if hi > 0 else 0.0)


def chart_equity(t: mx.Track) -> Figure:
    fig, (ax, low) = _canvas("Cumulative PnL and drawdown", f"{CCY}, after costs (net) and before costs (gross); drawdown of net PnL below", 400, (3, 1), right=96)
    when = t.ts_ns.astype("datetime64[ns]")
    lines = [ax.plot(when, v, color=c, linewidth=2 * PX, solid_capstyle="round", label=n)[0] for n, v, c in (("Gross", t.gross, ORANGE), ("Net", t.net, BLUE))]
    _zero(ax)
    _legend(fig, ax, lines[::-1])
    ax.margins(x=0)
    fig.canvas.draw()
    ends = [ax.transData.transform((0, v[-1]))[1] for v in (t.gross, t.net)]
    if abs(ends[0] - ends[1]) > 32:  # two label heights at 2x
        for name, v in (("Gross", t.gross), ("Net", t.net)):
            ax.annotate(f"{name} {v[-1]:,.0f}" if abs(v[-1]) >= 100 else f"{name} {v[-1]:,.2f}", (when[-1], v[-1]), xytext=(6, 0), textcoords="offset points", va="center", fontsize=11 * PX, color=INK, annotation_clip=False)
    depth = -mx.drawdown(t.ts_ns, t.net, t.capital).depth
    low.fill_between(when, depth, 0, color=BLUE, alpha=0.1, linewidth=0)
    low.plot(when, depth, color=BLUE, linewidth=1.5 * PX)
    low.yaxis.set_major_locator(MaxNLocator(3))
    _zero(low)
    loc = mdates.AutoDateLocator(maxticks=9)
    low.xaxis.set_major_locator(loc)
    low.xaxis.set_major_formatter(mdates.ConciseDateFormatter(loc, show_offset=False))
    return fig


def chart_distribution(t: mx.Track, m: dict[str, mx.Metric]) -> tuple[Figure, str] | None:
    for bar, name in ((HOUR_NS, "hourly"), (HOUR_NS // 6, "10-minute"), (t.bar_ns, "one-bar")):
        b = t.bars(bar)
        x = b.pnl[b.coverage >= mx.FULL_DAY]
        if x.size >= 100 and x.std() > 0:
            break
    else:
        return None
    lo, hi = np.quantile(x, [0.002, 0.998])
    edges = np.linspace(lo, hi, 42)
    count, _ = np.histogram(np.clip(x, lo, hi), edges)
    fig, (ax,) = _canvas(f"Distribution of {name} net PnL", f"Number of observations per bin ({x.size:,} in total); {CCY}; the outermost bins include everything beyond them")
    ax.set_xlim(edges[0] - (edges[1] - edges[0]), edges[-1] + (edges[1] - edges[0]))
    ax.set_ylim(0, count.max() * 1.15)
    _bars(ax, (edges[:-1] + edges[1:]) / 2, count.astype(float), [BLUE] * count.size)
    _zero(ax)
    ax.xaxis.set_major_formatter(FuncFormatter(_tick))
    if bar == HOUR_NS and m["var_95_1h"].value is not None:
        _reference(ax, -m["var_95_1h"].value, f"95% VaR {m['var_95_1h'].value:,.2f}", vertical=True)
    return fig, name


def chart_markouts(curves: dict[str, mx.MarkoutCurve], fee_bps: dict[str, float]) -> Figure:
    fig, (ax,) = _canvas("Markout after our fills", "bps of fill price, notional-weighted, positive = market moved our way; bands are 95% intervals", 320)
    handles, x = [], np.arange(len(mx.MARKOUT_HORIZONS_S))
    for name, c in (("maker", BLUE), ("taker", ORANGE)):
        if name in curves:
            k = curves[name]
            ax.fill_between(x, k.lo, k.hi, color=c, alpha=0.1, linewidth=0)
            handles += ax.plot(x, k.mean_bps, color=c, linewidth=2 * PX, marker="o", markersize=8 * PX, markeredgecolor="white", markeredgewidth=2 * PX, label=f"{name.capitalize()} fills")
            _reference(ax, fee_bps[name], f"average {name} fee {fee_bps[name]:.2f}")
    _zero(ax)
    if len(handles) > 1:
        _legend(fig, ax, handles)
    ax.margins(x=0.03, y=0.12)
    ax.set_xticks(x, ["at fill"] + [f"{h:g} s" for h in mx.MARKOUT_HORIZONS_S[1:]])
    return fig


def chart_ranked(title: str, subtitle: str, names: list[str], values: np.ndarray) -> Figure:
    order = np.argsort(values)  # drawn bottom-up, so the largest ends on top
    fig, (ax,) = _canvas(title, subtitle, 110 + 34 * len(names), left=170, right=90)
    ax.grid(False)
    ax.set_ylim(-0.6, len(names) - 0.4)
    ax.set_xlim(*_limits(values))
    _bars(ax, np.arange(len(names)), values[order], _signed(values[order]), horizontal=True)
    ax.axvline(0, color=AXIS, linewidth=PX)
    ax.set_yticks(np.arange(len(names)), [names[i] for i in order])
    ax.yaxis.set_major_formatter(FuncFormatter(lambda v, _: names[order[int(round(v))]] if 0 <= round(v) < len(names) else ""))
    ax.tick_params(axis="y", labelcolor=INK, labelsize=12 * PX)
    ax.set_xticks([])
    for y, i in enumerate(order):
        v = values[i]
        ax.annotate(f"{v:,.2f}", (v, y), xytext=(5 if v >= 0 else -5, 0), textcoords="offset points", va="center", ha="left" if v >= 0 else "right", fontsize=11 * PX, color=INK)
    return fig


def chart_hours(pnl: np.ndarray) -> Figure:
    fig, (ax,) = _canvas("Net PnL by hour of day", f"{CCY}, sum over the run, UTC")
    ax.set_xlim(-0.6, 23.6)
    ax.set_ylim(*_limits(pnl))
    _bars(ax, np.arange(24), pnl, _signed(pnl))
    _zero(ax)
    ax.set_xticks(range(0, 24, 3), [f"{h:02d}:00" for h in range(0, 24, 3)])
    return fig


def chart_participation(p: mx.Participation, cap: float) -> Figure:
    fig, (ax,) = _canvas("Share of visible market volume", "% of traded notional per hour, all traded symbols")
    when, pct = p.hour_ns.astype("datetime64[ns]"), p.hourly * 100
    ax.fill_between(when, pct, 0, color=BLUE, alpha=0.1, linewidth=0)
    ax.plot(when, pct, color=BLUE, linewidth=2 * PX)
    _reference(ax, cap * 100, f"cap for the whole run {cap:.0%}")
    _zero(ax)
    ax.set_ylim(0, max(pct.max(), cap * 100) * 1.2)
    ax.margins(x=0)
    loc = mdates.AutoDateLocator(maxticks=9)
    ax.xaxis.set_major_locator(loc)
    ax.xaxis.set_major_formatter(mdates.ConciseDateFormatter(loc, show_offset=False))
    return fig


# --- Markdown -------------------------------------------------------------------------------------

TITLES = {
    "Return": {"net_pnl": "Net PnL", "gross_pnl": "Gross PnL", "total_return": "Return on capital", "ann_volatility": "Annualised volatility",
               "sharpe_gross": "Sharpe ratio, gross", "sortino": "Sortino ratio", "calmar": "Calmar ratio", "recovery_factor": "Recovery factor"},
    "Risk": {"max_drawdown": "Maximum drawdown", "max_drawdown_quote": "Maximum drawdown, amount", "avg_drawdown": "Average drawdown",
             "var_95_1h": "Value at risk, 95%, 1 h", "es_95_1h": "Expected shortfall, 95%, 1 h", "var_99_1h": "Value at risk, 99%, 1 h", "es_99_1h": "Expected shortfall, 99%, 1 h",
             "worst_hour": "Worst hour", "worst_day": "Worst day", "skew_1h": "Skewness, hourly", "excess_kurtosis_1h": "Excess kurtosis, hourly", "tail_ratio_1h": "Tail ratio, hourly"},
    "Trades": {"trades": "Closed trades", "win_rate": "Win rate", "profit_factor": "Profit factor", "avg_win": "Average win", "avg_loss": "Average loss",
               "ev_per_trade": "Expected value per trade", "ev_per_trade_bps": "Expected value per trade, bps", "worst_trade": "Worst trade"},
    "Costs and activity": {"gross_edge_bps": "Gross edge", "cost_bps": "Costs", "net_edge_bps": "Net edge", "traded_notional": "Traded notional", "turnover": "Turnover",
                           "exposure_mean": "Average exposure", "exposure_max": "Maximum exposure", "time_in_market": "Time in market"},
}


def fmt(v: float | None, unit: str) -> str:
    if v is None:
        return "n/a"
    return {"fraction": f"{v:.3%}", "quote": f"{v:,.2f} {CCY}", "bps": f"{v:.3f} bps", "count": f"{v:,.0f}", "per_day": f"{v:,.2f} per day"}.get(unit, f"{v:,.3f}")


def _row(title: str, m: mx.Metric, ci: tuple[float, float] | None) -> str:
    band = f"{fmt(ci[0], m.unit)} to {fmt(ci[1], m.unit)}" if ci else ""
    return f"| {title} | {fmt(m.value, m.unit)} | {band} | {m.note} |"


def _table(head: list[str], rows: list[list[str]]) -> str:
    return "\n".join(["| " + " | ".join(head) + " |", "|" + "---|" * len(head), *("| " + " | ".join(map(str, r)) + " |" for r in rows)])


def _utc(ns: int) -> str:
    return str(np.datetime64(int(ns), "ns").astype("datetime64[s]")).replace("T", " ") + " UTC"


def by_hour(t: mx.Track) -> np.ndarray:
    b = t.bars(HOUR_NS)
    return np.bincount((b.start_ns // HOUR_NS % 24).astype(int), weights=b.pnl, minlength=24)


def by_regime(run: Run) -> dict[str, float]:
    """Net PnL by the regime at the start of each sampling interval, if the run recorded one."""
    if "regime" not in run.equity.columns:
        return {}
    pnl = np.diff(run.equity["equity"].to_numpy())
    d = pl.DataFrame({"r": run.equity["regime"][:-1].cast(pl.String), "p": pnl}).group_by("r").agg(pl.col("p").sum())
    return dict(zip(d["r"].to_list(), d["p"].to_list()))


def write_report(ev: Evaluation, out: Path, criteria: Criteria = Criteria()) -> Path:
    out.mkdir(parents=True, exist_ok=True)
    run, port = ev.run, ev.tracks[0]
    m, ci, meta = ev.metrics["portfolio"], ev.intervals["portfolio"], run.meta
    doc: list[str] = []
    add = doc.append

    def figure(fig: Figure, name: str, alt: str) -> None:
        fig.savefig(out / f"{name}.png", dpi=fig.dpi)
        add(f"![{alt}]({name}.png)")

    mode = str(meta.get("mode", "unknown"))
    add(f"# Evaluation of run `{meta.get('run_id', run.path.name)}` ({mode})")
    add(f"**{ev.verdict}.** {ev.reason}")
    add(_table(["Criterion", "Required", "Observed", "Met"], [[c.name, c.required, c.observed, "yes" if c.passed else "**no**"] for c in ev.checks]))
    overlap = [a for a in read_accesses() if a["start_ns"] < run.ts_ns[-1] and a["end_ns"] > run.ts_ns[0]]
    if overlap:
        add(f"This run covers the locked test period `{overlap[-1]['name']}`, which has been opened {len(overlap)} time(s). Every look counts as a trial.")

    add("## Sharpe ratio")
    rows = []
    for key, title in (("sharpe", "**Lo-adjusted, 1-minute returns (headline)**" if port.bar_ns == mx.RETURN_BAR_NS else "**Lo-adjusted (headline)**"), ("sharpe_naive", "Naive, sqrt(N)"), ("sharpe_daily", "Daily returns, sqrt(365)")):
        band = ci.get(key)
        rows.append([title, fmt(m[key].value, ""), f"{band[0]:.2f} to {band[1]:.2f}" if band else "", m[key].note])
    add(_table(["Annualised", "Value", f"{criteria.level:.0%} interval", "Note"], rows))
    add("The Lo-adjusted figure is the headline because it corrects for autocorrelation, which makes the naive one wrong, and uses every bar, while the daily one rests on as many points as there are days.")
    if ev.dsr:
        d = ev.dsr
        psr = stats.probabilistic_sharpe(port.returns())
        add(_table(["Significance (not annualised)", "Value"], [
            ["Sharpe ratio per bar", f"{d.sharpe:.5f} (std. error {d.se:.5f})"],
            ["Probability that the true Sharpe ratio is positive", f"{psr:.3f}"],
            ["Best Sharpe ratio expected from luck alone", f"{d.threshold:.5f} among {d.n_trials} trials" if ev.n_trials else "trials not declared; pass --trials"],
            ["Deflated Sharpe ratio", f"{d.dsr:.3f}" if ev.n_trials else "not reported without a trial count"],
            ["Days needed for 95% confidence at this Sharpe ratio", f"{ev.min_track_days:,.1f} (have {port.days:.1f})" if ev.min_track_days else "none: the estimate is not positive"]]))

    add("## Performance")
    for section, names in TITLES.items():
        add(f"### {section}")
        add("\n".join([f"| Metric | Value | {criteria.level:.0%} interval | Note |", "|---|---|---|---|", *(_row(t, m[k], ci.get(k)) for k, t in names.items())]))
    figure(chart_equity(port), "equity", "Cumulative net and gross PnL with drawdown")
    if dist := chart_distribution(port, m):
        figure(dist[0], "distribution", f"Histogram of {dist[1]} net PnL")

    add("## Execution quality")
    if ev.curves:
        fees = {}
        for name in ev.curves:
            f = run.fills.filter(pl.col("maker") == (1 if name == "maker" else 0))
            fees[name] = float(f["fee"].sum() / f["notional"].sum() * 1e4)
        figure(chart_markouts(ev.curves, fees), "markouts", "Average markout by horizon for maker and taker fills")
        add(_table(["Fills", *("at fill" if h == 0 else f"{h:g} s" for h in mx.MARKOUT_HORIZONS_S), "Average fee"],
                   [[f"{n} ({int(c.fills.max()):,})", *(f"{a:.2f} ({b:.2f} to {d:.2f})" if np.isfinite(b) else f"{a:.2f}" for a, b, d in zip(c.mean_bps, c.lo, c.hi)), f"{fees[n]:.2f}"] for n, c in ev.curves.items()]))
        add("A fill earns money if its markout exceeds its fee. The value at the fill is the spread captured (maker) or paid (taker); the decline after it is adverse selection.")
    else:
        add("Markouts need the event logs named in `meta.json`; none was available for the traded symbols." if run.fills.height else "No fills.")
    if ev.participation and ev.participation.hour_ns.size:
        p = ev.participation
        figure(chart_participation(p, criteria.max_participation), "participation", "Hourly share of visible market volume")
        add(_table(["Symbol", "Share of visible market volume"], [[s, f"{v:.3%}"] for s, v in p.by_symbol.items()]))
        add(f"Busiest hour: {p.hourly.max():.2%}. Simulated orders do not move the simulated market, so results lose credibility as this share grows.")
    else:
        add("**Participation rate unknown**: no market data was available for the traded symbols.")

    add("## Breakdown")
    strategies = ev.tracks[1:]
    if strategies:
        add(_table(["Strategy", "Net PnL", f"{criteria.level:.0%} interval", "Sharpe (Lo)", "Max drawdown", "Trades", "Win rate", "Net edge"], [
            [t.name, fmt(s["net_pnl"].value, "quote"), "{:,.2f} to {:,.2f}".format(*ev.intervals[t.name]["net_pnl"]) if "net_pnl" in ev.intervals[t.name] else "",
             fmt(s["sharpe"].value, ""), fmt(s["max_drawdown"].value, "fraction"), fmt(s["trades"].value, "count"), fmt(s["win_rate"].value, "fraction"), fmt(s["net_edge_bps"].value, "bps")]
            for t in strategies for s in (ev.metrics[t.name],)]))
        if len(strategies) > 1:
            figure(chart_ranked("Net PnL by strategy", f"{CCY}, after costs", [t.name for t in strategies], np.array([t.net[-1] for t in strategies])), "strategies", "Net PnL by strategy")
    hours = by_hour(port)
    figure(chart_hours(hours), "hours", "Net PnL by hour of day")
    add(_table(["Hour (UTC)", "Net PnL"], [[f"{h:02d}:00", f"{v:,.2f}"] for h, v in enumerate(hours)]))
    if regimes := by_regime(run):
        if len(regimes) > 1:
            figure(chart_ranked("Net PnL by market regime", f"{CCY}, after costs", list(regimes), np.array(list(regimes.values()))), "regimes", "Net PnL by market regime")
        add(_table(["Regime", "Net PnL"], [[k, f"{v:,.2f}"] for k, v in sorted(regimes.items(), key=lambda kv: -kv[1])]))
    if occupancy := run.summary.get("regime_occupancy"):
        add(_table(["Regime", "Share of time"], [[k, f"{v:.1%}"] for k, v in occupancy.items()]))

    add("## Integrity checks")
    add(_table(["Check", "Required", "Found", "Passed"], [[c.name, c.required, c.observed, "yes" if c.passed else "**no**"] for c in ev.integrity]))

    add("## Provenance")
    files = meta.get("data_files", [])
    add(_table(["Item", "Value"], [
        ["Mode", mode], ["Period", f"{_utc(run.ts_ns[0])} to {_utc(run.ts_ns[-1])} ({port.days:.2f} days)"], ["Initial capital", _money(run.capital)],
        ["Config hash", f"`{meta.get('config_hash')}` (exact configuration in `config.ini` of the run)"], ["Seed", meta.get("seed")],
        ["Fees", f"`{json.dumps(meta.get('fees'))}`"], ["Latency model", f"`{json.dumps(meta.get('latency'))}`"], ["Build", meta.get("build")],
        ["Engine counters", ", ".join(f"{k} {run.summary[k]:,}" for k in ("orders", "acks", "rejects", "cancels", "fills") if k in run.summary)],
        ["Data files", "<br>".join(f"`{f}`" + (" (missing)" if f in ev.missing_files else "") for f in files) or "none listed"]]))

    add("## Limits of this evaluation")
    limits = [f"{port.days:.1f} days are a small sample. The standard error of any annualised Sharpe ratio over this span is about {math.sqrt(365 / port.days):.1f}.",
              "The report cannot know whether this period was used to choose or fit the strategy. Only the declared number of trials accounts for that.",
              "Per-trade figures are net of fees but not of funding, which fills.csv does not attribute. A trade is one closing order at average cost; the engine's own console summary counts flat-to-flat round trips instead, so its win rate differs."]
    if mode != "live":
        limits.insert(1, "Fills are simulated. Queue position is estimated from 100 ms book updates, and our orders do not affect other participants.")
    add("\n".join(f"- {x}" for x in limits))
    (out / "report.md").write_text("\n\n".join(doc) + "\n")

    machine = {"run_id": meta.get("run_id"), "mode": mode, "config_hash": meta.get("config_hash"), "verdict": ev.verdict, "reason": ev.reason, "n_trials": ev.n_trials,
               "criteria": asdict(criteria), "checks": [c._asdict() for c in ev.checks], "integrity": [c._asdict() for c in ev.integrity],
               "deflated_sharpe": ev.dsr._asdict() if ev.dsr else None, "participation": ev.participation.by_symbol if ev.participation else None,
               "metrics": {n: {k: asdict(v) | {"interval": ev.intervals[n].get(k)} for k, v in d.items()} for n, d in ev.metrics.items()}}
    (out / "metrics.json").write_text(json.dumps(machine, indent=1, allow_nan=False, default=lambda o: o.item()) + "\n")
    return out / "report.md"


def main(argv: list[str] | None = None) -> None:
    p = argparse.ArgumentParser(prog="python -m research.report", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    c = Criteria()
    p.add_argument("run", type=Path, help="run directory")
    p.add_argument("--trials", type=int, help="number of configurations ever evaluated on this data, this one included; without it the verdict cannot be ACCEPT")
    p.add_argument("--trial-sharpes", type=Path, help="JSON list of the trials' per-bar Sharpe ratios (metrics.json: deflated_sharpe.sharpe)")
    p.add_argument("--out", type=Path, help="output folder (default results/<run id>)")
    p.add_argument("--min-trades", type=int, default=c.min_trades)
    p.add_argument("--max-participation", type=float, default=c.max_participation)
    p.add_argument("--rf", type=float, default=0.0, help="annual risk-free rate, e.g. 0.04")
    p.add_argument("--boot", type=int, default=2000, help="bootstrap replications")
    p.add_argument("--seed", type=int, default=0)
    a = p.parse_args(argv)
    if a.trials is not None and a.trials < 1:
        p.error("--trials must be at least 1")
    criteria = Criteria(min_trades=a.min_trades, max_participation=a.max_participation)
    run = load_run(a.run)
    trial_sharpes = json.loads(a.trial_sharpes.read_text()) if a.trial_sharpes else None
    ev = evaluate(run, n_trials=a.trials, trial_sharpes=trial_sharpes, criteria=criteria, n_boot=a.boot, seed=a.seed, rf_annual=a.rf)
    path = write_report(ev, a.out or ROOT / "results" / run.path.resolve().name, criteria)
    print(f"{ev.verdict}: {ev.reason}\n{path}")


if __name__ == "__main__":
    main()

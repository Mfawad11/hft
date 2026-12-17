"""Performance metrics for a trading run, at portfolio and strategy level.

Every figure is net of fees and funding unless its name says gross. A metric that cannot be supported
by the sample is None with the reason in `note`; it is never replaced by a number. Returns are PnL
divided by the fixed initial capital (no compounding), because position limits do not scale with
equity. Formulas and the reasons behind each choice: docs/metrics.md.
"""
from __future__ import annotations

import math
from dataclasses import dataclass
from typing import NamedTuple

import numpy as np
import polars as pl

from . import stats
from .data import DAY_NS, HOUR_NS, MINUTE_NS, SECOND_NS, MarketSummary, Run, as_of

YEAR_NS = 365 * DAY_NS  # crypto trades every day

RETURN_BAR_NS = MINUTE_NS  # sampling of returns for Sharpe, Sortino and volatility
RISK_BAR_NS = HOUR_NS      # horizon of VaR, expected shortfall and tail statistics
MIN_DAYS_TO_ANNUALISE = 5.0
MIN_DAILY_RETURNS = 10
MIN_ACTIVE_BARS = 30       # bars with non-zero PnL
MIN_TAIL_OBS = 5           # observations at or beyond the VaR quantile
FULL_DAY = 0.95            # share of a UTC day that must be covered for a daily return


@dataclass(frozen=True)
class Metric:
    value: float | None
    unit: str = ""  # "", fraction, quote, bps, count, seconds, per_day
    note: str = ""  # reason when value is None, otherwise a caveat or context

    @staticmethod
    def of(value: float, unit: str = "", note: str = "") -> Metric:
        return Metric(float(value), unit, note) if math.isfinite(value) else Metric(None, unit, "undefined (not finite)")

    @staticmethod
    def refuse(reason: str, unit: str = "") -> Metric:
        return Metric(None, unit, reason)


# --- Building blocks ------------------------------------------------------------------------------


class Bars(NamedTuple):
    start_ns: np.ndarray
    pnl: np.ndarray
    coverage: np.ndarray  # share of the bar that lies inside the sample


def bar_pnl(ts_ns: np.ndarray, cum: np.ndarray, bar_ns: int, start_value: float | None = None) -> Bars:
    """PnL per UTC-aligned bar. Bars at both ends may be partial, so the bars always sum to the total."""
    if ts_ns.size < 2:
        raise ValueError("need at least two samples")
    t0, t1 = int(ts_ns[0]), int(ts_ns[-1])
    # The first sample closes an interval that began at start_value. Its length is unknown when sampling is
    # irregular; the shortest spacing is the choice that never invents an earlier, empty bar.
    opened = t0 - int(np.diff(ts_ns).min()) if start_value is not None else t0
    edges = np.arange(opened // bar_ns * bar_ns, t1 + bar_ns, bar_ns)
    at = np.searchsorted(ts_ns, edges, side="right") - 1
    level = np.where(at >= 0, cum[np.maximum(at, 0)], cum[0] if start_value is None else start_value)
    cover = (np.minimum(edges[1:], t1) - np.maximum(edges[:-1], opened)) / bar_ns
    return Bars(edges[:-1], np.diff(level), np.clip(cover, 0.0, 1.0))


def lo_eta(rho: np.ndarray, q: float) -> float:
    """Lo (2002) scaling of a one-period Sharpe ratio to q periods, given autocorrelations rho_1...

    eta(q) = q / sqrt(q + 2 * sum_{k<q} (q-k) rho_k), which is sqrt(q) for uncorrelated returns.
    """
    k = np.arange(1, rho.size + 1)
    return q / math.sqrt(q + 2 * float(np.maximum(q - k, 0) @ rho))


def annualisation(returns: np.ndarray, q: float) -> tuple[float, int]:
    """(eta(q), lags) with sample autocorrelations up to an automatic lag.

    Bartlett weights keep the variance non-negative for any sample: the product of the two
    triangular weights is itself a positive definite sequence.
    """
    lags = min(stats.nw_lags(returns), max(int(q) - 1, 0))
    g = stats.autocov(returns, lags)
    return lo_eta((1 - np.arange(1, g.size) / (lags + 1)) * g[1:] / g[0], q), lags


class Drawdown(NamedTuple):
    depth: np.ndarray     # peak minus current cumulative PnL, quote currency, >= 0
    fraction: np.ndarray  # depth / peak equity
    longest_ns: int       # longest time from a peak until it is exceeded (or the sample ends)


def drawdown(ts_ns: np.ndarray, cum_pnl: np.ndarray, capital: float) -> Drawdown:
    peak = np.maximum(np.maximum.accumulate(cum_pnl), 0.0)  # the starting capital is the first peak
    depth = peak - cum_pnl
    at_peak = np.flatnonzero(depth <= 0)
    marks = np.r_[ts_ns[0], ts_ns[at_peak], ts_ns[-1]]
    return Drawdown(depth, depth / (capital + peak), int(np.diff(marks).max()))


def var_es(pnl: np.ndarray, level: float) -> tuple[float, float, int]:
    """Historical value at risk and expected shortfall as positive losses, and the tail count.

    VaR is an order statistic and ES the mean of all outcomes at or beyond it, so ES >= VaR always.
    """
    x = np.sort(stats.as_series(pnl, 1))
    k = max(int(math.ceil((1 - level) * x.size - 1e-9)), 1)
    return float(-x[k - 1]), float(-x[:k].mean()), k


# --- Trades from fills ----------------------------------------------------------------------------

TRADE_SCHEMA = {
    "strategy": pl.String, "symbol": pl.String, "order_id": pl.UInt64, "close_ns": pl.Int64, "direction": pl.Int8,
    "qty": pl.Float64, "entry_px": pl.Float64, "exit_px": pl.Float64, "entry_notional": pl.Float64,
    "gross_pnl": pl.Float64, "fees": pl.Float64, "net_pnl": pl.Float64, "net_bps": pl.Float64, "hold_s": pl.Float64,
}
OPEN_SCHEMA = {"strategy": pl.String, "symbol": pl.String, "position": pl.Float64, "avg_px": pl.Float64, "entry_fees": pl.Float64}
EXPOSURE_SCHEMA = {"recv_ns": pl.Int64, "strategy": pl.String, "gross": pl.Float64}


class Ledger(NamedTuple):
    trades: pl.DataFrame    # one row per closing order
    open: pl.DataFrame      # positions still open after the last fill
    exposure: pl.DataFrame  # each strategy's gross exposure after each of its fills


def build_ledger(fills: pl.DataFrame) -> Ledger:
    """Average-cost accounting per (strategy, symbol).

    A trade is everything ONE closing order realises against the average entry. Partial fills of an
    order are one decision, so counting them separately would inflate the sample. Entry and exit fees
    are both charged to the trade. Funding is not: fills do not say which position paid it.
    """
    book: dict[tuple[str, str], list[float]] = {}     # position, average price, entry fee per unit, average entry time
    closed: dict[tuple[str, str, int], list[float]] = {}  # last close, direction, qty, entry, exit, fees, qty*hold
    notional: dict[tuple[str, str], float] = {}
    gross: dict[str, float] = {}
    exposure = []
    cols = [fills[c].to_list() for c in ("recv_ns", "symbol", "side", "px", "qty", "fee", "strategy", "order_id", "mid")]
    for t, symbol, side, px, qty, fee, strategy, order_id, mid in zip(*cols):
        if not qty > 0:
            raise ValueError(f"fill with non-positive quantity in order {order_id}")
        key = (strategy, symbol)
        pos, avg, unit_fee, t_in = book.get(key, (0.0, 0.0, 0.0, 0.0))
        signed, fee_rate = (qty if side == "Buy" else -qty), fee / qty
        if pos * signed >= 0:  # opens or adds
            w = qty / (abs(pos) + qty)
            pos += signed
            avg, unit_fee, t_in = avg + (px - avg) * w, unit_fee + (fee_rate - unit_fee) * w, t_in + (t - t_in) * w
        else:
            c, d = min(qty, abs(pos)), (1.0 if pos > 0 else -1.0)
            row = closed.setdefault((strategy, symbol, order_id), [0, d, 0.0, 0.0, 0.0, 0.0, 0.0])
            row[0] = t
            for i, v in enumerate((c, avg * c, px * c, (unit_fee + fee_rate) * c, (t - t_in) * c), start=2):
                row[i] += v
            pos += signed
            if abs(pos) <= 1e-9 * qty:
                pos = avg = unit_fee = t_in = 0.0
            elif pos * d < 0:  # flipped: the rest opens a new position
                avg, unit_fee, t_in = px, fee_rate, t
        book[key] = [pos, avg, unit_fee, t_in]
        now = abs(pos) * (mid if mid and mid > 0 else px)
        gross[strategy] = gross.get(strategy, 0.0) + now - notional.get(key, 0.0)
        notional[key] = now
        exposure.append((t, strategy, max(gross[strategy], 0.0)))
    rows = []
    for (strategy, symbol, order_id), (t, d, q, entry, exit_, fees, hold) in closed.items():
        pnl = d * (exit_ - entry)
        rows.append((strategy, symbol, order_id, t, int(d), q, entry / q, exit_ / q, entry, pnl, fees, pnl - fees, (pnl - fees) / entry * 1e4, hold / q / SECOND_NS))
    still_open = [(*k, p, a, f * abs(p)) for k, (p, a, f, _) in book.items() if p != 0]
    return Ledger(pl.DataFrame(rows, schema=TRADE_SCHEMA, orient="row").sort("close_ns", maintain_order=True),
                  pl.DataFrame(still_open, schema=OPEN_SCHEMA, orient="row"),
                  pl.DataFrame(exposure, schema=EXPOSURE_SCHEMA, orient="row"))


# --- Tracks: the portfolio or one strategy --------------------------------------------------------


@dataclass(frozen=True)
class Track:
    name: str
    capital: float           # same base for strategies and portfolio, so their returns add up
    ts_ns: np.ndarray        # equity sampling times
    net: np.ndarray          # cumulative PnL after fees and funding
    gross: np.ndarray        # cumulative PnL before fees (and before funding where it is known)
    exposure_ns: np.ndarray  # gross exposure holds from each of these times until the next
    exposure: np.ndarray     # quote currency
    fills: pl.DataFrame
    trades: pl.DataFrame

    @property
    def span_ns(self) -> int:
        return int(self.ts_ns[-1] - self.ts_ns[0] + np.median(np.diff(self.ts_ns)))

    @property
    def days(self) -> float:
        return self.span_ns / DAY_NS

    @property
    def bar_ns(self) -> int:
        return max(RETURN_BAR_NS, int(np.median(np.diff(self.ts_ns))))

    def bars(self, bar_ns: int | None = None, gross: bool = False) -> Bars:
        return bar_pnl(self.ts_ns, self.gross if gross else self.net, bar_ns or self.bar_ns, 0.0)

    def returns(self, rf_annual: float = 0.0, gross: bool = False) -> np.ndarray:
        return self.bars(gross=gross).pnl / self.capital - rf_annual * self.bar_ns / YEAR_NS


def run_tracks(run: Run) -> list[Track]:
    """The portfolio first, then every strategy that has a pnl_ column."""
    e, ts, ledger = run.equity, run.ts_ns, build_ledger(run.fills)
    col = lambda c: e[c].to_numpy()  # noqa: E731
    out = [Track("portfolio", run.capital, ts, col("equity") - run.capital, col("realized") + col("unrealized"),
                 ts, col("gross_exposure"), run.fills, ledger.trades)]
    for s in run.strategies:
        mine = pl.col("strategy") == s
        fills, expo, net = run.fills.filter(mine), ledger.exposure.filter(mine), col(f"pnl_{s}")
        paid = np.r_[0.0, np.cumsum(fills["fee"].to_numpy())][np.searchsorted(fills["recv_ns"].to_numpy(), ts, side="right")]
        out.append(Track(s, run.capital, ts, net, net + paid, np.r_[ts[0], expo["recv_ns"].to_numpy()],
                         np.r_[0.0, expo["gross"].to_numpy()], fills, ledger.trades.filter(mine)))
    return out


# --- The metrics ----------------------------------------------------------------------------------


def _cannot_annualise(t: Track, returns: np.ndarray) -> str | None:
    if t.days < MIN_DAYS_TO_ANNUALISE:
        return f"{t.days:.2f} days of data; annualising needs at least {MIN_DAYS_TO_ANNUALISE:g}"
    active = int(np.count_nonzero(np.abs(returns - np.median(returns)) > 0))
    if active < MIN_ACTIVE_BARS:
        return f"only {active} bars with PnL; needs at least {MIN_ACTIVE_BARS}"
    return None


def sharpe_metrics(t: Track, rf_annual: float = 0.0) -> dict[str, Metric]:
    """Three annualisations side by side. `sharpe` is the headline: the Lo-adjusted one.

    The naive version is wrong whenever returns are autocorrelated. The daily version is robust to
    intraday dependence but rests on as many points as there are days. The Lo version corrects for
    dependence and uses every bar. A large gap between it and the daily version signals dependence
    beyond the lag window.
    """
    r, q = t.returns(rf_annual), YEAR_NS / t.bar_ns
    reason = _cannot_annualise(t, r)
    if reason:
        out = {k: Metric.refuse(reason) for k in ("sharpe", "sharpe_naive")}
    else:
        sr = stats.sharpe_ratio(r)
        eta, lags = annualisation(r, q)
        out = {
            "sharpe": Metric.of(sr * eta, "", f"headline; std. error {stats.sharpe_se(r) * eta:.2f}; {lags} lags, dependence factor {eta / math.sqrt(q):.2f}"),
            "sharpe_naive": Metric.of(sr * math.sqrt(q), "", "assumes uncorrelated returns"),
        }
    daily = t.bars(DAY_NS)
    d = daily.pnl[daily.coverage >= FULL_DAY] / t.capital - rf_annual / 365
    if d.size < MIN_DAILY_RETURNS:
        out["sharpe_daily"] = Metric.refuse(f"{d.size} complete UTC days; needs at least {MIN_DAILY_RETURNS}")
    elif d.std() == 0:
        out["sharpe_daily"] = Metric.refuse("daily PnL never varies")
    else:
        out["sharpe_daily"] = Metric.of(stats.sharpe_ratio(d) * math.sqrt(365), "", f"{d.size} daily returns; std. error about {math.sqrt(365 / d.size):.1f}")
    return out


def compute_metrics(t: Track, rf_annual: float = 0.0) -> dict[str, Metric]:
    """All metrics of one track. Keys are stable and documented in docs/metrics.md."""
    net, gross, years = float(t.net[-1]), float(t.gross[-1]), t.span_ns / YEAR_NS
    r, q = t.returns(rf_annual), YEAR_NS / t.bar_ns
    dd = drawdown(t.ts_ns, t.net, t.capital)
    max_dd, max_dd_frac = float(dd.depth.max()), float(dd.fraction.max())
    m: dict[str, Metric] = {
        "net_pnl": Metric.of(net, "quote", f"over {t.days:.2f} days"),
        "gross_pnl": Metric.of(gross, "quote", "before fees and funding"),
        "total_return": Metric.of(net / t.capital, "fraction", "on initial capital, not annualised"),
        **sharpe_metrics(t, rf_annual),
    }
    reason = _cannot_annualise(t, r)
    if reason:
        m |= {k: Metric.refuse(reason, u) for k, u in (("sharpe_gross", ""), ("sortino", ""), ("calmar", ""), ("ann_volatility", "fraction"))}
    else:
        eta, _ = annualisation(r, q)
        downside = math.sqrt(float(np.mean(np.minimum(r, 0.0) ** 2)))
        g = t.returns(rf_annual, gross=True)
        m["sharpe_gross"] = (Metric.of(stats.sharpe_ratio(g) * annualisation(g, q)[0], "", "before fees and funding; the gap to the headline is what costs take")
                             if g.std() > 0 else Metric.refuse("gross PnL never varies"))
        m["sortino"] = Metric.of(r.mean() / downside * eta, "", "same dependence factor as the headline Sharpe") if downside > 0 else Metric.refuse("no losing bar")
        m["calmar"] = Metric.of(net / t.capital / years / max_dd_frac, "", "a short sample understates the drawdown") if max_dd_frac > 0 else Metric.refuse("no drawdown")
        m["ann_volatility"] = Metric.of(float(r.std(ddof=1)) * q / eta, "fraction", "adjusted for autocorrelation")
    m["max_drawdown"] = Metric.of(max_dd_frac, "fraction", f"of peak equity; longest {dd.longest_ns / HOUR_NS:.1f} h under water")
    m["max_drawdown_quote"] = Metric.of(max_dd, "quote")
    m["avg_drawdown"] = Metric.of(float(dd.fraction.mean()), "fraction", "time-weighted")
    m["recovery_factor"] = Metric.of(net / max_dd, "", "net PnL / max drawdown") if max_dd > 0 else Metric.refuse("no drawdown")
    return m | _trade_metrics(t.trades["net_pnl"].to_numpy(), t.trades["net_bps"].to_numpy()) | _activity_metrics(t, net, gross) | _tail_metrics(t)


def _trade_metrics(pnl: np.ndarray, bps: np.ndarray) -> dict[str, Metric]:
    n, win, loss = pnl.size, pnl[pnl > 0], pnl[pnl < 0]
    none = Metric.refuse
    return {
        "trades": Metric.of(n, "count", "closing orders"),
        "win_rate": Metric.of(win.size / n, "fraction", f"{win.size} of {n}") if n else none("no closed trades", "fraction"),
        "profit_factor": Metric.of(win.sum() / -loss.sum()) if loss.size else none("no losing trade" if n else "no closed trades"),
        "avg_win": Metric.of(win.mean(), "quote") if win.size else none("no winning trade", "quote"),
        "avg_loss": Metric.of(loss.mean(), "quote") if loss.size else none("no losing trade", "quote"),
        "ev_per_trade": Metric.of(pnl.mean(), "quote", "after fees; funding is not attributable to a trade") if n else none("no closed trades", "quote"),
        "ev_per_trade_bps": Metric.of(bps.mean(), "bps", "of entry notional, after fees") if n else none("no closed trades", "bps"),
        "worst_trade": Metric.of(pnl.min(), "quote") if n else none("no closed trades", "quote"),
    }


def _activity_metrics(t: Track, net: float, gross: float) -> dict[str, Metric]:
    traded = float(t.fills["notional"].sum())
    end = t.ts_ns[-1]
    held = np.maximum(np.diff(np.r_[t.exposure_ns, max(end, t.exposure_ns[-1])]), 0).astype(float)
    if held.sum() == 0:
        held[:] = 1.0
    out = {
        "traded_notional": Metric.of(traded, "quote"),
        "turnover": Metric.of(traded / t.capital / t.days, "per_day", "times capital per day"),
        "exposure_mean": Metric.of(np.average(t.exposure, weights=held) / t.capital, "fraction", "time-weighted gross exposure / capital"),
        "exposure_max": Metric.of(t.exposure.max() / t.capital, "fraction"),
        "time_in_market": Metric.of(np.average(t.exposure > 0, weights=held), "fraction"),
    }
    if traded > 0:
        out["gross_edge_bps"] = Metric.of(gross / traded * 1e4, "bps", "per traded notional: the all-in cost at which the strategy breaks even")
        out["cost_bps"] = Metric.of((gross - net) / traded * 1e4, "bps", "fees and funding per traded notional")
        out["net_edge_bps"] = Metric.of(net / traded * 1e4, "bps", "what remains after transaction costs")
    else:
        out |= {k: Metric.refuse("nothing traded", "bps") for k in ("gross_edge_bps", "cost_bps", "net_edge_bps")}
    return out


def _tail_metrics(t: Track) -> dict[str, Metric]:
    hourly = t.bars(RISK_BAR_NS)
    x = hourly.pnl[hourly.coverage >= FULL_DAY]
    out: dict[str, Metric] = {}
    for level in (0.95, 0.99):
        tag, need = f"{level * 100:.0f}_1h", math.ceil(MIN_TAIL_OBS / (1 - level) - 1e-9)
        if x.size < need:
            why = f"{x.size} hourly observations; needs {need} for {MIN_TAIL_OBS} in the tail"
            out[f"var_{tag}"] = out[f"es_{tag}"] = Metric.refuse(why, "quote")
        else:
            var, es, k = var_es(x, level)
            out[f"var_{tag}"], out[f"es_{tag}"] = Metric.of(var, "quote", "loss, historical"), Metric.of(es, "quote", f"mean of the {k} worst hours")
    if x.size >= MIN_ACTIVE_BARS and x.std() > 0:
        z = (x - x.mean()) / x.std()
        lo, hi = np.quantile(x, [0.05, 0.95])
        out["skew_1h"] = Metric.of(np.mean(z**3))
        out["excess_kurtosis_1h"] = Metric.of(np.mean(z**4) - 3)
        out["tail_ratio_1h"] = Metric.of(hi / -lo, "", "95th percentile gain / 5th percentile loss") if lo < 0 else Metric.refuse("5th percentile is not a loss")
    else:
        out |= {k: Metric.refuse(f"{x.size} usable hourly observations") for k in ("skew_1h", "excess_kurtosis_1h", "tail_ratio_1h")}
    out["worst_hour"] = Metric.of(x.min(), "quote") if x.size else Metric.refuse("no complete hour", "quote")
    daily = t.bars(DAY_NS)
    full = daily.pnl[daily.coverage >= FULL_DAY]
    out["worst_day"] = Metric.of(full.min(), "quote", f"of {full.size} complete days") if full.size else Metric.refuse("no complete UTC day", "quote")
    return out


# --- Bootstrap intervals --------------------------------------------------------------------------


def metric_intervals(t: Track, *, level: float = 0.95, n_boot: int = 2000, seed: int = 0, rf_annual: float = 0.0) -> dict[str, tuple[float, float]]:
    """Percentile intervals for the sampled metrics, keyed like compute_metrics.

    Return-based metrics resample minute bars jointly with their turnover and exposure (stationary
    bootstrap, blocks long enough for volatility clusters). Trade-based metrics resample the sequence
    of trades. The annualisation factor is held at its estimate: its own error is second order
    compared with that of the mean. Metrics that compute_metrics refuses get no interval.
    """
    point = compute_metrics(t, rf_annual)
    bars = t.bars()
    per_hour = max(RISK_BAR_NS // t.bar_ns, 1)
    n = bars.pnl.size // per_hour * per_hour
    out: dict[str, np.ndarray] = {}
    if n >= 10 and bars.pnl.std() > 0:
        pnl, start = bars.pnl[:n], bars.start_ns[:n]
        gross = t.bars(gross=True).pnl[:n]
        bin_of = np.searchsorted(start, t.fills["recv_ns"].to_numpy(), side="right") - 1
        keep = (bin_of >= 0) & (bin_of < n)
        traded = np.bincount(bin_of[keep], weights=t.fills["notional"].to_numpy()[keep], minlength=n)
        expo = np.nan_to_num(as_of(t.exposure_ns, t.exposure, start))
        excess = pnl - rf_annual * t.bar_ns / YEAR_NS * t.capital
        q, scale = YEAR_NS / t.bar_ns, bars.pnl.size / n  # bars cut off to fill whole hours
        eta = annualisation(excess, q)[0]
        eta_gross = annualisation(gross, q)[0] if gross.std() > 0 else 0.0
        years = t.span_ns / YEAR_NS
        parts: dict[str, list[np.ndarray]] = {}
        for idx in stats.bootstrap_index_chunks(n, stats.volatility_aware_block_length(pnl), n_boot, seed, max_cells=1_000_000):
            x = pnl[idx]
            total = x.sum(axis=1) * scale
            cum = np.cumsum(x, axis=1)
            peak = np.maximum(np.maximum.accumulate(cum, axis=1), 0.0)
            depth = peak - cum
            frac = depth / (t.capital + peak)
            e = excess[idx]
            down = np.sqrt(np.mean(np.minimum(e, 0.0) ** 2, axis=1))
            vol = traded[idx].sum(axis=1) * scale
            hours = np.sort(x.reshape(x.shape[0], -1, per_hour).sum(axis=2), axis=1)
            gross_total = gross[idx].sum(axis=1) * scale
            with np.errstate(divide="ignore", invalid="ignore"):
                draw = {
                    "net_pnl": total, "gross_pnl": gross_total, "total_return": total / t.capital,
                    "sharpe": stats.sharpe_rows(e) * eta, "sharpe_naive": stats.sharpe_rows(e) * math.sqrt(q),
                    "sharpe_gross": stats.sharpe_rows(gross[idx]) * eta_gross, "sortino": e.mean(axis=1) / down * eta,
                    "ann_volatility": e.std(axis=1, ddof=1) / t.capital * q / eta,
                    "max_drawdown": frac.max(axis=1), "max_drawdown_quote": depth.max(axis=1), "avg_drawdown": frac.mean(axis=1),
                    "calmar": total / t.capital / years / frac.max(axis=1), "recovery_factor": total / depth.max(axis=1),
                    "turnover": vol / t.capital / t.days, "exposure_mean": expo[idx].mean(axis=1) / t.capital,
                    "time_in_market": (expo[idx] > 0).mean(axis=1),
                    "gross_edge_bps": gross_total / vol * 1e4, "net_edge_bps": total / vol * 1e4, "cost_bps": (gross_total - total) / vol * 1e4,
                }
                for lv in (0.95, 0.99):
                    k = max(int(math.ceil((1 - lv) * hours.shape[1] - 1e-9)), 1)
                    draw[f"var_{lv * 100:.0f}_1h"], draw[f"es_{lv * 100:.0f}_1h"] = -hours[:, k - 1], -hours[:, :k].mean(axis=1)
            for name, v in draw.items():
                parts.setdefault(name, []).append(v)
        out |= {name: np.concatenate(v) for name, v in parts.items()}
        # Means and Sharpe ratios have robust standard errors; use them to repair the bootstrap scale.
        total_se = math.sqrt(stats.long_run_variance(pnl) * n) * scale
        out["net_pnl"] = stats.widen(out["net_pnl"], total_se)
        out["total_return"] = out["net_pnl"] / t.capital
        sr_se = stats.sharpe_se(excess)
        out["sharpe"] = stats.widen(out["sharpe"], sr_se * eta)
        out["sharpe_naive"] = stats.widen(out["sharpe_naive"], sr_se * math.sqrt(q))
    trade_pnl, trade_bps = t.trades["net_pnl"].to_numpy(), t.trades["net_bps"].to_numpy()
    if trade_pnl.size >= MIN_ACTIVE_BARS and trade_pnl.std() > 0:
        parts = {}
        for idx in stats.bootstrap_index_chunks(trade_pnl.size, stats.volatility_aware_block_length(trade_pnl), n_boot, seed + 1, max_cells=1_000_000):
            x = trade_pnl[idx]
            win, loss = np.where(x > 0, x, 0.0), np.where(x < 0, -x, 0.0)
            with np.errstate(divide="ignore", invalid="ignore"):
                draw = {"win_rate": (x > 0).mean(axis=1), "profit_factor": win.sum(axis=1) / loss.sum(axis=1), "ev_per_trade": x.mean(axis=1),
                        "avg_win": win.sum(axis=1) / (x > 0).sum(axis=1), "avg_loss": -loss.sum(axis=1) / (x < 0).sum(axis=1),
                        "ev_per_trade_bps": trade_bps[idx].mean(axis=1)}
            for name, v in draw.items():
                parts.setdefault(name, []).append(v)
        out |= {name: np.concatenate(v) for name, v in parts.items()}
    tail = [(1 - level) / 2, (1 + level) / 2]
    ci = {}
    for name, draws in out.items():
        if name in point and point[name].value is not None and np.isfinite(draws).mean() > 0.99:
            lo, hi = np.quantile(draws[np.isfinite(draws)], tail)
            ci[name] = (float(lo), float(hi))
    return ci


# --- Execution quality against the market ---------------------------------------------------------

MARKOUT_HORIZONS_S = (0.0, 0.1, 1.0, 5.0, 10.0, 30.0, 60.0)


def markouts(fills: pl.DataFrame, market: list[MarketSummary], horizons_s=MARKOUT_HORIZONS_S) -> np.ndarray:
    """(fills, horizons) matrix in bps: side * (mid(t + h) - fill price) / fill price.

    Positive = the market moved our way after the fill. Before fees, measured in exchange time. NaN
    where no market data covers t + h.
    """
    out = np.full((fills.height, len(horizons_s)), np.nan)
    t, px = fills["exch_ns"].to_numpy(), fills["px"].to_numpy()
    sign = np.where(fills["side"].to_numpy() == "Buy", 1.0, -1.0)
    symbol = fills["symbol"].to_numpy()
    for m in market:
        mine = np.flatnonzero(symbol == m.symbol)
        for j, h in enumerate(horizons_s):
            at = t[mine] + int(h * SECOND_NS)
            inside = (at >= m.first_ns) & (at <= m.last_ns)
            i = mine[inside]
            out[i, j] = sign[i] * (as_of(m.mid_ns, m.mid, at[inside]) - px[i]) / px[i] * 1e4
    return out


class MarkoutCurve(NamedTuple):
    horizons_s: np.ndarray
    mean_bps: np.ndarray  # notional-weighted
    lo: np.ndarray
    hi: np.ndarray
    fills: np.ndarray     # usable fills per horizon


def markout_curve(fills: pl.DataFrame, bps: np.ndarray, horizons_s=MARKOUT_HORIZONS_S, *, level: float = 0.95, n_boot: int = 1000, seed: int = 0) -> MarkoutCurve:
    """Notional-weighted mean markout with intervals that resample whole minutes of fills.

    Fills within a minute share the same price path, so treating them as independent would make the
    intervals far too narrow.
    """
    ok = np.isfinite(bps)
    w = np.where(ok, fills["notional"].to_numpy()[:, None], 0.0)
    _, minute = np.unique(fills["exch_ns"].to_numpy() // MINUTE_NS, return_inverse=True)
    n, h = int(minute.max()) + 1 if minute.size else 0, bps.shape[1]
    num, den = np.zeros((n, h)), np.zeros((n, h))
    np.add.at(num, minute, np.where(ok, bps, 0.0) * w)
    np.add.at(den, minute, w)
    with np.errstate(invalid="ignore", divide="ignore"):
        mean = num.sum(axis=0) / den.sum(axis=0)
        if n >= 10:
            block = max(stats.optimal_block_length(num[:, j]) for j in range(h))
            boot = stats.bootstrap_means(np.hstack([num, den]), block, n_boot, seed)
            lo, hi = np.nanquantile(boot[:, :h] / boot[:, h:], [(1 - level) / 2, (1 + level) / 2], axis=0)
        else:
            lo = hi = np.full(h, np.nan)
    return MarkoutCurve(np.asarray(horizons_s, float), mean, lo, hi, ok.sum(axis=0))


class Participation(NamedTuple):
    by_symbol: dict[str, float]  # our notional / visible market notional over the covered period
    hour_ns: np.ndarray
    hourly: np.ndarray           # the same ratio per UTC hour, over all traded symbols with data


def participation(fills: pl.DataFrame, market: list[MarketSummary], start_ns: int, end_ns: int) -> Participation:
    """Our share of visible traded volume. Simulated fills are not part of the market volume."""
    ours: dict[int, float] = {}
    theirs: dict[int, float] = {}
    by_symbol = {}
    for symbol in fills["symbol"].unique().sort().to_list():
        files = [m for m in market if m.symbol == symbol]
        mine = fills.filter(pl.col("symbol") == symbol)
        t, notional = mine["exch_ns"].to_numpy(), mine["notional"].to_numpy()
        a = b = 0.0
        for m in files:
            in_run = (m.minute_ns >= start_ns // MINUTE_NS * MINUTE_NS) & (m.minute_ns <= end_ns)
            in_file = (t >= m.first_ns) & (t <= m.last_ns)
            a, b = a + notional[in_file].sum(), b + m.minute_notional[in_run].sum()
            for acc, hours, w in ((ours, t[in_file] // HOUR_NS, notional[in_file]), (theirs, m.minute_ns[in_run] // HOUR_NS, m.minute_notional[in_run])):
                for h, v in zip(*_sum_by(hours, w)):
                    acc[h] = acc.get(h, 0.0) + v
        if b > 0:
            by_symbol[symbol] = float(a / b)
    hours = np.array(sorted(theirs), dtype=np.int64)
    return Participation(by_symbol, hours * HOUR_NS, np.array([ours.get(h, 0.0) / theirs[h] for h in hours.tolist()]))


def _sum_by(key: np.ndarray, w: np.ndarray) -> tuple[list[int], list[float]]:
    k, inv = np.unique(key, return_inverse=True)
    return k.tolist(), np.bincount(inv, weights=w, minlength=k.size).tolist()

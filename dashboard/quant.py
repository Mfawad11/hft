"""Risk-adjusted performance statistics for the dashboard (standard library only).

Same definitions as research/metrics.py, so that the console and the research report never disagree
about a run; tests/python/test_dashboard.py compares the two. This copy exists because the dashboard
must run on a bare Python next to the trading process.

  returns    PnL per UTC-aligned bar divided by the fixed initial capital (limits do not compound)
  year       365 full days: the venue trades around the clock
  losses     VaR, expected shortfall and drawdown are positive sizes

Why the Sharpe ratio is not mean/std*sqrt(N): that scaling assumes uncorrelated returns. Lo (2002)
replaces sqrt(N) by a factor computed from the autocorrelations. The naive figure is kept in `detail`,
which makes the size of the correction visible. The standard error shrinks only with calendar time
(about sqrt(365/days)), so it is always reported next to the value.

Every statistic is {"value", "reason", "n", "detail"}: a number, or None and why there is none.
"""
from __future__ import annotations

import math
from typing import Any, Sequence

YEAR_S = 365 * 86_400

# Minimum samples. They bound how misleading a number can be; they do not make it precise.
MIN_DAYS = 5.0          # before annualising anything
MIN_ACTIVE = 30         # bars in which PnL moved
TAIL_LEVEL = 0.95
MIN_HOURS_TAIL = 100    # five observations in the 5% tail
MIN_TRADES = 20
MIN_BARS_HIST = 30
MAX_HIST_BINS = 48
MAX_LAGS = 1000         # bounds the cost of one evaluation; far beyond any plausible dependence

Metric = dict[str, Any]


def ok(value: float, n: int, **detail: Any) -> Metric:
    return {"value": value, "reason": None, "n": n, "detail": detail}


def missing(reason: str, n: int = 0) -> Metric:
    return {"value": None, "reason": reason, "n": n, "detail": {}}


# --- dependence -----------------------------------------------------------------------------------


def _centred(x: Sequence[float]) -> list[float]:
    m = math.fsum(x) / len(x)
    return [v - m for v in x]


def autocov(d: Sequence[float], lags: int) -> list[float]:
    """gamma_0..gamma_lags of a centred series, normalised by 1/n."""
    n = len(d)
    return [math.sumprod(d[:n - k], d[k:]) / n for k in range(min(lags, n - 1) + 1)]


def bandwidth(d: Sequence[float]) -> int:
    """Newey-West (1994) plug-in lag length, floored at the rule of thumb 4(n/100)^(2/9)."""
    n = len(d)
    rule = int(4 * (n / 100) ** (2 / 9))
    g = autocov(d, rule)
    s0 = g[0] + 2 * math.fsum(g[1:])
    s1 = 2 * math.fsum(k * v for k, v in enumerate(g[1:], 1))
    plug_in = int(1.1447 * ((s1 / s0) ** 2 * n) ** (1 / 3)) if s0 > 0 else 0
    return min(max(rule, plug_in), n // 4, MAX_LAGS)


def annualisation(r: Sequence[float], per_year: float) -> tuple[float, int]:
    """Lo's eta(q): the factor from a per-bar to an annual Sharpe ratio, sqrt(q) if uncorrelated.
    Bartlett weights keep the implied variance non-negative."""
    d = _centred(r)
    lags = min(bandwidth(d), max(int(per_year) - 1, 0))
    g = autocov(d, lags)
    s = math.fsum((per_year - k) * (1 - k / (lags + 1)) * v / g[0] for k, v in enumerate(g[1:], 1))
    return per_year / math.sqrt(per_year + 2 * s), lags


def sharpe_std_error(r: Sequence[float]) -> float:
    """Of the per-bar ratio. Allows for skewness and fat tails (Mertens) and for dependence."""
    n, d = len(r), _centred(r)
    sd = math.sqrt(math.sumprod(d, d) / n)
    sr = math.fsum(r) / n / sd
    psi = _centred([z - 0.5 * sr * (z * z - 1) for z in (v / sd for v in d)])
    lags = bandwidth(psi)
    g = autocov(psi, lags)
    lrv = g[0] + 2 * math.fsum((1 - k / (lags + 1)) * v for k, v in enumerate(g[1:], 1))
    return math.sqrt(max(lrv, 0.0) / (n - 1))


# --- statistics ----------------------------------------------------------------------------------


def ratios(pnl: Sequence[float], bar_s: float, days: float, capital: float, net: float, max_drawdown: float | None,
           risk_free: float = 0.0) -> dict[str, Metric]:
    """Sharpe, Sortino, Calmar and volatility from PnL per bar. max_drawdown: fraction of peak equity."""
    keys, n = ("sharpe", "sortino", "calmar", "volatility"), len(pnl)

    def refuse(why: str) -> dict[str, Metric]:
        return {k: missing(why, n) for k in keys}

    if capital <= 0:
        return refuse("initial capital is not positive")
    if days < MIN_DAYS:
        return refuse(f"annualising needs {MIN_DAYS:g} days of data, have {days:.2f}")
    per_year = YEAR_S / bar_s
    r = [p / capital - risk_free / per_year for p in pnl]
    median = sorted(r)[n // 2]
    active = sum(v != median for v in r)
    if active < MIN_ACTIVE:
        return refuse(f"PnL moved in only {active} periods, needs {MIN_ACTIVE}")
    mean = math.fsum(r) / n
    sd = math.sqrt(math.fsum((v - mean) ** 2 for v in r) / (n - 1))
    eta, lags = annualisation(r, per_year)
    down = math.sqrt(math.fsum(v * v for v in r if v < 0) / n)
    common = {"bar_s": bar_s, "lags": lags}
    return {
        "sharpe": ok(mean / sd * eta, n, std_error=sharpe_std_error(r) * eta, naive=mean / sd * math.sqrt(per_year),
                     risk_free=risk_free, **common),
        "sortino": ok(mean / down * eta, n, **common) if down > 0 else missing("no losing period yet, the ratio is undefined", n),
        "volatility": ok(sd * per_year / eta, n, **common),
        "calmar": ok(net / capital * 365 / days / max_drawdown, n, annual_return=net / capital * 365 / days)
        if max_drawdown else missing("no drawdown yet, the ratio is undefined", n),
    }


def tail_risk(hourly_pnl: Sequence[float], capital: float) -> dict[str, Metric]:
    """Historical value at risk and expected shortfall over one hour, in quote currency."""
    n = len(hourly_pnl)
    if n < MIN_HOURS_TAIL:
        m = missing(f"needs {MIN_HOURS_TAIL} complete hours, have {n}", n)
        return {"value_at_risk": m, "expected_shortfall": m}
    k = max(math.ceil((1 - TAIL_LEVEL) * n - 1e-9), 1)
    worst = sorted(hourly_pnl)[:k]
    es = -math.fsum(worst) / k
    return {"value_at_risk": ok(-worst[-1], n, level=TAIL_LEVEL, bps=-worst[-1] / capital * 1e4),
            "expected_shortfall": ok(es, n, level=TAIL_LEVEL, bps=es / capital * 1e4, tail_hours=k)}


def nice_step(x: float) -> float:
    """Smallest of 1, 2, 2.5, 5 times a power of ten that is >= x."""
    base = 10.0 ** math.floor(math.log10(x))
    return next(m * base for m in (1, 2, 2.5, 5, 10, 20) if m * base >= x * (1 - 1e-12))


def histogram(r: Sequence[float], bar_s: int) -> dict[str, Any]:
    """Counts of returns in basis points. Zero is always a bin edge, so gains and losses never share
    a bar, and the range covers every observation: a clipped tail is exactly what must be seen."""
    n = len(r)
    if n < MIN_BARS_HIST:
        return {"reason": f"needs {MIN_BARS_HIST} returns, have {n}", "bar_s": bar_s, "n": n}
    x = sorted(v * 1e4 for v in r)
    span = x[-1] - x[0]
    if span <= 1e-12:
        return {"reason": "equity did not move", "bar_s": bar_s, "n": n}
    iqr = x[(3 * n) // 4] - x[n // 4]
    width = nice_step(max(2 * iqr / n ** (1 / 3), span / (MAX_HIST_BINS - 2)))
    lo, hi = math.floor(x[0] / width), math.floor(x[-1] / width)
    counts = [0] * (hi - lo + 1)
    for v in x:
        counts[min(max(math.floor(v / width) - lo, 0), hi - lo)] += 1
    return {"reason": None, "bar_s": bar_s, "n": n, "width_bps": width, "start_bps": lo * width, "counts": counts,
            "mean_bps": math.fsum(x) / n, "min_bps": x[0], "max_bps": x[-1]}

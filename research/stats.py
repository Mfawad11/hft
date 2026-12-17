"""Inference for dependent, heavy-tailed return series.

Conventions
- Sharpe ratios here are per observation, never annualised. Annualisation lives in metrics.py.
- Every random procedure takes `seed` and owns its generator, so results reproduce exactly.
- Unusable input raises ValueError. Nothing returns a number computed from garbage.
- Standard errors are robust to autocorrelation (Newey-West, Bartlett kernel) unless lags=0 is asked
  for, in which case the classical iid formulas are reproduced.
"""
from __future__ import annotations

import math
from collections.abc import Callable, Iterator
from typing import NamedTuple

import numpy as np
from scipy import stats as sps

EULER_GAMMA = 0.5772156649015329


def as_series(x, min_n: int = 2) -> np.ndarray:
    a = np.asarray(x, dtype=np.float64).ravel()
    if a.size < min_n:
        raise ValueError(f"need at least {min_n} observations, got {a.size}")
    if not np.isfinite(a).all():
        raise ValueError("series contains NaN or infinity")
    return a


# --- Dependence -----------------------------------------------------------------------------------


def autocov(x, max_lag: int) -> np.ndarray:
    """gamma_0..gamma_max_lag with the 1/n normalisation, which keeps Bartlett sums non-negative."""
    d = as_series(x)
    d = d - d.mean()
    n = d.size
    return np.array([d[: n - k] @ d[k:] for k in range(min(max_lag, n - 1) + 1)]) / n


def nw_lags(x) -> int:
    """Newey-West (1994) plug-in bandwidth, floored at the usual 4(n/100)^(2/9) rule of thumb."""
    d = as_series(x)
    n = d.size
    rule = int(4 * (n / 100) ** (2 / 9))
    g = autocov(d, rule)
    s0 = g[0] + 2 * g[1:].sum()
    s1 = 2 * (np.arange(1, g.size) @ g[1:])
    plug_in = int(1.1447 * ((s1 / s0) ** 2 * n) ** (1 / 3)) if s0 > 0 else 0
    return min(max(rule, plug_in), n // 4)


def long_run_variance(x, lags: int | None = None) -> float:
    """Bartlett-kernel estimate of lim n*Var(mean). lags=None selects the bandwidth from the data."""
    d = as_series(x)
    m = nw_lags(d) if lags is None else lags
    g = autocov(d, m)
    w = 1 - np.arange(1, g.size) / (m + 1)
    return max(float(g[0] + 2 * (w @ g[1:])), 0.0)


class TStat(NamedTuple):
    mean: float
    se: float
    t: float
    p_value: float  # two-sided
    lags: int


def newey_west_tstat(x, lags: int | None = None, null_mean: float = 0.0) -> TStat:
    """t-test of the mean under autocorrelation and heteroskedasticity.

    For overlapping h-step targets pass lags >= 2h: the Bartlett taper with only h-1 lags
    understates the variance of an overlapping sum by about a third.
    """
    d = as_series(x)
    m = nw_lags(d) if lags is None else lags
    se = math.sqrt(long_run_variance(d, m) / d.size)
    if se == 0:
        raise ValueError("zero variance: the t-statistic is undefined")
    t = (d.mean() - null_mean) / se
    return TStat(float(d.mean()), se, float(t), float(2 * sps.t.sf(abs(t), d.size - 1)), m)


# --- Sharpe ratio inference -----------------------------------------------------------------------


def sharpe_ratio(x) -> float:
    d = as_series(x)
    sd = d.std(ddof=1)
    if sd <= 1e-14 * max(1.0, abs(d.mean())):
        raise ValueError("zero variance: the Sharpe ratio is undefined")
    return float(d.mean() / sd)


def sharpe_se(x, lags: int | None = None) -> float:
    """Standard error of the per-observation Sharpe ratio.

    Uses the influence function psi = z - SR/2 (z^2 - 1), z = (x - mean)/sd. Its plain variance is
    1 - skew*SR + (kurt-1)/4 SR^2, the Mertens / Bailey-Lopez de Prado expression, so lags=0 gives
    exactly the published formula. Its long-run variance extends that to dependent returns.
    """
    d = as_series(x)
    sd = d.std()
    if sd == 0:
        raise ValueError("zero variance: the Sharpe ratio is undefined")
    z = (d - d.mean()) / sd
    sr = d.mean() / sd
    psi = z - 0.5 * sr * (z * z - 1)
    return math.sqrt(long_run_variance(psi, lags) / (d.size - 1))


def probabilistic_sharpe(x, benchmark: float = 0.0, lags: int | None = None) -> float:
    """P(true Sharpe > benchmark), per observation (Bailey and Lopez de Prado 2012)."""
    return float(sps.norm.cdf((sharpe_ratio(x) - benchmark) / sharpe_se(x, lags)))


def expected_max_sharpe(n_trials: int, sharpe_var: float) -> float:
    """Expected best Sharpe among n_trials strategies without skill (False Strategy theorem)."""
    if n_trials < 1:
        raise ValueError("n_trials must be at least 1")
    if n_trials == 1:
        return 0.0
    ppf = sps.norm.ppf
    z = (1 - EULER_GAMMA) * ppf(1 - 1 / n_trials) + EULER_GAMMA * ppf(1 - 1 / (n_trials * math.e))
    return float(math.sqrt(sharpe_var) * z)


class DeflatedSharpe(NamedTuple):
    dsr: float        # P(true Sharpe > best Sharpe expected from luck alone)
    sharpe: float     # per observation
    se: float
    threshold: float  # the expected maximum under no skill
    n_trials: int
    sharpe_var: float


def deflated_sharpe(x, n_trials: int, trial_sharpes=None, lags: int | None = None) -> DeflatedSharpe:
    """Deflated Sharpe ratio (Bailey and Lopez de Prado 2014).

    `n_trials` counts every configuration ever evaluated on this data, not only the reported ones.
    `trial_sharpes` are their per-observation Sharpe ratios at the same bar size. Without them the
    spread between trials is taken to be this estimate's own sampling variance: exact for independent
    trials without skill, and stricter than the truth when trials are variants of one idea.
    """
    sr, se = sharpe_ratio(x), sharpe_se(x, lags)
    if trial_sharpes is None:
        var = se * se
    else:
        trials = as_series(trial_sharpes)
        if trials.size > n_trials:
            raise ValueError(f"n_trials={n_trials} but {trials.size} trial Sharpe ratios were given")
        var = float(trials.var(ddof=1))
    threshold = expected_max_sharpe(n_trials, var)
    return DeflatedSharpe(float(sps.norm.cdf((sr - threshold) / se)), sr, se, threshold, n_trials, var)


def min_track_record_length(x, benchmark: float = 0.0, alpha: float = 0.05, lags: int | None = None) -> float | None:
    """Observations needed to conclude Sharpe > benchmark at level alpha if the estimate persists.

    None when the estimate does not exceed the benchmark: no sample length would be enough.
    """
    d = as_series(x)
    gap = sharpe_ratio(d) - benchmark
    if gap <= 0:
        return None
    unit_var = sharpe_se(d, lags) ** 2 * (d.size - 1)
    return float(1 + unit_var * (sps.norm.ppf(1 - alpha) / gap) ** 2)


# --- Stationary bootstrap -------------------------------------------------------------------------


def optimal_block_length(x) -> float:
    """Mean block length for the stationary bootstrap of the mean.

    Politis and White (2004) with the correction of Patton, Politis and White (2009).
    """
    d = as_series(x, 10)
    n = d.size
    k_n = max(5, int(math.log10(n)))
    m_max = min(int(math.ceil(math.sqrt(n))) + k_n, n - 1)
    g = autocov(d, m_max)
    if g[0] == 0:
        return 1.0
    small = np.abs(g[1:] / g[0]) < 2 * math.sqrt(math.log10(n) / n)
    # m = last lag before the first run of k_n consecutive insignificant autocorrelations.
    runs = np.convolve(small, np.ones(k_n, dtype=int), mode="valid") == k_n
    m = 2 * max(int(np.argmax(runs)), 1) if runs.any() else m_max
    m = min(m, m_max)
    k = np.arange(1, m + 1)
    taper = np.minimum(1.0, 2 * (1 - k / m))  # flat-top lag window
    spectrum0 = g[0] + 2 * (taper @ g[1 : m + 1])
    curvature = 2 * (taper * k) @ g[1 : m + 1]
    if spectrum0 <= 0:
        return 1.0
    b = (curvature**2 / spectrum0**2 * n) ** (1 / 3)
    return float(min(max(b, 1.0), math.ceil(min(3 * math.sqrt(n), n / 3))))


def volatility_aware_block_length(x) -> float:
    """Block length long enough for dependence in both levels and squares.

    Returns are often nearly uncorrelated while their volatility clusters. Statistics that depend on
    the variance or the tails need blocks that preserve the clusters too.
    """
    d = as_series(x, 10)
    return max(optimal_block_length(d), optimal_block_length((d - d.mean()) ** 2))


def stationary_bootstrap_indices(n: int, block: float, n_boot: int, rng: np.random.Generator) -> np.ndarray:
    """(n_boot, n) indices: blocks of geometric length with mean `block`, wrapping at the end."""
    if n < 1 or block < 1:
        raise ValueError("need n >= 1 and block >= 1")
    if block == 1:
        return rng.integers(0, n, (n_boot, n))
    total = n * n_boot
    lengths = rng.geometric(1.0 / block, int(1.2 * total / block) + 64)
    while lengths.sum() < total:
        lengths = np.r_[lengths, rng.geometric(1.0 / block, lengths.size)]
    starts = np.cumsum(lengths) - lengths
    # Geometric lengths are memoryless: cutting blocks at row boundaries leaves their law unchanged.
    is_start = np.zeros(total, dtype=bool)
    is_start[starts[starts < total]] = True
    is_start[::n] = True
    starts = np.flatnonzero(is_start)
    origin = rng.integers(0, n, starts.size)
    idx = np.repeat(origin - starts, np.diff(np.r_[starts, total])) + np.arange(total)
    idx -= n * (idx >= n)
    return idx.reshape(n_boot, n)


def bootstrap_index_chunks(n: int, block: float, n_boot: int, seed: int, max_cells: int = 2_000_000) -> Iterator[np.ndarray]:
    """Index matrices totalling n_boot rows, each small enough to keep peak memory bounded."""
    rng = np.random.default_rng(seed)
    step = max(1, max_cells // n)
    for done in range(0, n_boot, step):
        yield stationary_bootstrap_indices(n, block, min(step, n_boot - done), rng)


def bootstrap_means(f: np.ndarray, block: float, n_boot: int, seed: int) -> np.ndarray:
    """(n_boot, k) column means of (n, k) data under joint resampling of its rows."""
    n, k = f.shape
    out, row = np.empty((n_boot, k)), 0
    for idx in bootstrap_index_chunks(n, block, n_boot, seed):
        m = idx.shape[0]
        counts = np.bincount((idx + n * np.arange(m)[:, None]).ravel(), minlength=m * n).reshape(m, n)
        out[row : row + m] = counts @ f / n
        row += m
    return out


class Interval(NamedTuple):
    estimate: float
    lo: float
    hi: float
    level: float
    block: float
    n_boot: int


def widen(draws: np.ndarray, se: float) -> np.ndarray:
    """Spreads bootstrap draws to at least the given standard error, keeping their shape.

    Cutting a dependent series into blocks loses the dependence across the cuts, so the stationary
    bootstrap understates the variance by roughly (correlation time / block length). An
    autocorrelation-robust standard error, where one exists, repairs the scale.
    """
    sd, centre = draws.std(), draws.mean()
    return centre + (draws - centre) * max(1.0, se / sd) if sd > 0 else draws


def bootstrap_ci(x, statistic: Callable[[np.ndarray], np.ndarray], *, level: float = 0.95, n_boot: int = 2000,
                 block: float | None = None, seed: int = 0, se: float = 0.0) -> Interval:
    """Percentile interval from the stationary bootstrap.

    `statistic` maps an (m, n) matrix of resampled series to m values. `se` is an optional robust
    standard error of the statistic, used as a lower bound on the spread (see `widen`).
    """
    d = as_series(x, 10)
    b = volatility_aware_block_length(d) if block is None else block
    draws = np.concatenate([statistic(d[idx]) for idx in bootstrap_index_chunks(d.size, b, n_boot, seed)])
    draws = widen(draws, se)
    lo, hi = np.quantile(draws, [(1 - level) / 2, (1 + level) / 2])
    return Interval(float(statistic(d[None, :])[0]), float(lo), float(hi), level, b, n_boot)


def mean_rows(a: np.ndarray) -> np.ndarray:
    return a.mean(axis=1)


def sharpe_rows(a: np.ndarray) -> np.ndarray:
    sd = a.std(axis=1, ddof=1)
    return np.divide(a.mean(axis=1), sd, out=np.zeros(a.shape[0]), where=sd > 0)


def bootstrap_mean_ci(x, *, block: float | None = None, **kw) -> Interval:
    se = math.sqrt(long_run_variance(x) / np.size(x))
    return bootstrap_ci(x, mean_rows, block=optimal_block_length(x) if block is None else block, se=se, **kw)


def bootstrap_sharpe_ci(x, **kw) -> Interval:
    """Interval for the per-observation Sharpe ratio."""
    return bootstrap_ci(x, sharpe_rows, se=sharpe_se(x), **kw)


# --- Forecast comparison and multiple testing -----------------------------------------------------


class DieboldMariano(NamedTuple):
    mean_diff: float  # mean(loss_a - loss_b); negative favours A
    stat: float
    p_value: float    # two-sided
    horizon: int


def diebold_mariano(loss_a, loss_b, horizon: int = 1) -> DieboldMariano:
    """Equal predictive accuracy, with the Harvey-Leybourne-Newbold (1997) small-sample correction.

    `horizon` is the forecast horizon in sampling steps: targets sampled every step overlap for
    horizon-1 lags. The textbook variance uses exactly those lags with a flat kernel. It can turn
    negative, and it misses volatility clustering, so the larger of it and the automatic Newey-West
    estimate is used.
    """
    a, b = as_series(loss_a, 8), as_series(loss_b, 8)
    if a.size != b.size:
        raise ValueError("loss series differ in length")
    d = a - b
    n, h = d.size, horizon
    if not 1 <= h < n / 2:
        raise ValueError("horizon must be at least 1 and below half the sample")
    g = autocov(d, h - 1)
    flat = float(g[0] + 2 * g[1:].sum())
    var = max(flat, long_run_variance(d)) / n
    if var <= 0:
        raise ValueError("the two forecasts have identical losses")
    stat = d.mean() / math.sqrt(var) * math.sqrt((n + 1 - 2 * h + h * (h - 1) / n) / n)
    return DieboldMariano(float(d.mean()), float(stat), float(2 * sps.t.sf(abs(stat), n - 1)), h)


class Adjusted(NamedTuple):
    p_adjusted: np.ndarray
    reject: np.ndarray


def _p_values(p) -> np.ndarray:
    a = as_series(p, 1)
    if ((a < 0) | (a > 1)).any():
        raise ValueError("p-values must lie in [0, 1]")
    return a


def benjamini_hochberg(p, q: float = 0.05) -> Adjusted:
    """Controls the expected share of false discoveries (independent or positively dependent tests)."""
    a = _p_values(p)
    n = a.size
    order = np.argsort(a)
    scaled = a[order] * n / np.arange(1, n + 1)
    adj = np.empty(n)
    adj[order] = np.minimum(np.minimum.accumulate(scaled[::-1])[::-1], 1.0)
    return Adjusted(adj, adj <= q)


def holm(p, alpha: float = 0.05) -> Adjusted:
    """Controls the probability of any false rejection, under arbitrary dependence."""
    a = _p_values(p)
    n = a.size
    order = np.argsort(a)
    adj = np.empty(n)
    adj[order] = np.minimum(np.maximum.accumulate(a[order] * np.arange(n, 0, -1)), 1.0)
    return Adjusted(adj, adj <= alpha)


class SpaResult(NamedTuple):
    stat: float
    p_value: float          # Hansen's consistent p-value: the one to use
    p_lower: float          # liberal bound
    p_upper: float          # conservative bound
    p_reality_check: float  # White (2000), not studentised
    best: int               # column with the largest studentised performance
    block: float


def spa_test(performance, *, n_boot: int = 2000, block: float | None = None, seed: int = 0) -> SpaResult:
    """Superior predictive ability of the best of k candidates over a benchmark (Hansen 2005).

    `performance` is (n, k): per-period performance minus the benchmark's, larger is better. Include
    every candidate that was tried; dropping the losers is the bias this test exists to remove.
    H0: no candidate beats the benchmark.
    """
    f = np.asarray(performance, dtype=np.float64)
    if f.ndim == 1:
        f = f[:, None]
    n, k = f.shape
    if n < 20 or not np.isfinite(f).all():
        raise ValueError("need at least 20 finite rows")
    b = max(optimal_block_length(f[:, j]) for j in range(k)) if block is None else block
    boot = bootstrap_means(f, b, n_boot, seed)
    mean = f.mean(axis=0)
    root_n = math.sqrt(n)
    omega = root_n * boot.std(axis=0)
    if ((omega == 0) & (mean != 0)).any():
        raise ValueError("a candidate has constant non-zero performance")
    omega = np.where(omega == 0, np.inf, omega)  # identical to the benchmark: contributes nothing
    t = root_n * mean / omega
    stat = max(float(t.max()), 0.0)

    def p(recentre: np.ndarray) -> float:
        draws = np.maximum((root_n * (boot - recentre) / omega).max(axis=1), 0.0)
        return float((1 + (draws >= stat).sum()) / (n_boot + 1))

    poor = t < -math.sqrt(2 * math.log(math.log(n)))  # clearly inferior: must not inflate the null
    rc = root_n * (boot - mean).max(axis=1)
    return SpaResult(stat, p(np.where(poor, 0.0, mean)), p(np.maximum(mean, 0.0)), p(mean),
                     float((1 + (rc >= root_n * mean.max()).sum()) / (n_boot + 1)), int(t.argmax()), b)

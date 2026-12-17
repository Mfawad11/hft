import math

import numpy as np
import pytest
import statsmodels.api as sm
from hypothesis import given, settings
from hypothesis import strategies as st
from scipy import stats as sps
from scipy.signal import lfilter
from statsmodels.stats.multitest import multipletests

from research import stats as S


def ar1(phi, shape, seed):
    e = np.random.default_rng(seed).standard_normal((*shape[:-1], shape[-1] + 200))
    return lfilter([1], [1, -phi], e, axis=-1)[..., 200:]


# --- Known answers --------------------------------------------------------------------------------


@pytest.mark.parametrize("lags", [0, 1, 7, 30])
def test_newey_west_matches_statsmodels(lags):
    x = ar1(0.4, (1500,), 1) + 0.05
    ref = sm.OLS(x, np.ones_like(x)).fit(cov_type="HAC", cov_kwds={"maxlags": lags, "use_correction": False})
    got = S.newey_west_tstat(x, lags)
    assert got.se == pytest.approx(ref.bse[0], rel=1e-12)
    assert got.t == pytest.approx(ref.tvalues[0], rel=1e-12)


def test_sharpe_se_reproduces_published_formula():
    x = np.random.default_rng(2).standard_t(5, 800) * 0.01 + 0.001
    sr, skew, kurt = x.mean() / x.std(), sps.skew(x), sps.kurtosis(x, fisher=False)
    expected = math.sqrt((1 - skew * sr + (kurt - 1) / 4 * sr**2) / (x.size - 1))
    assert S.sharpe_se(x, lags=0) == pytest.approx(expected, rel=1e-12)
    assert S.probabilistic_sharpe(x, 0.02, lags=0) == pytest.approx(sps.norm.cdf((x.mean() / x.std(ddof=1) - 0.02) / expected), rel=1e-12)


def test_min_track_record_is_the_length_at_which_psr_reaches_the_level():
    x = np.random.default_rng(3).standard_normal(2000) * 0.01 + 0.0008
    n = S.min_track_record_length(x, alpha=0.05)
    se_at_n = S.sharpe_se(x) * math.sqrt((x.size - 1) / (n - 1))
    assert sps.norm.cdf(S.sharpe_ratio(x) / se_at_n) == pytest.approx(0.95, abs=1e-9)
    assert S.min_track_record_length(-x) is None


def test_expected_max_sharpe_matches_simulation():
    z = np.random.default_rng(4).standard_normal((20000, 50)).max(axis=1).mean()
    assert S.expected_max_sharpe(50, 1.0) == pytest.approx(z, rel=0.02)
    assert S.expected_max_sharpe(1, 1.0) == 0.0


def test_deflated_sharpe_definition():
    x = np.random.default_rng(5).standard_normal(1000) * 0.01 + 0.0006
    assert S.deflated_sharpe(x, 1).dsr == pytest.approx(S.probabilistic_sharpe(x))
    trials = [0.01, 0.03, -0.02, 0.05]
    d = S.deflated_sharpe(x, 10, trials)
    assert d.sharpe_var == pytest.approx(np.var(trials, ddof=1))
    assert d.dsr == pytest.approx(S.probabilistic_sharpe(x, S.expected_max_sharpe(10, d.sharpe_var)))
    assert S.deflated_sharpe(x, 100).dsr < S.deflated_sharpe(x, 10).dsr
    with pytest.raises(ValueError, match="n_trials"):
        S.deflated_sharpe(x, 2, trials)


def test_block_length_matches_ar1_theory():
    for phi in (0.3, 0.6):
        theory = (2 * phi / (1 - phi**2)) ** (2 / 3) * 4000 ** (1 / 3)
        assert np.mean([S.optimal_block_length(x) for x in ar1(phi, (30, 4000), 6)]) == pytest.approx(theory, rel=0.2)
    assert np.median([S.optimal_block_length(x) for x in ar1(0.0, (30, 4000), 7)]) < 3


def test_volatility_clusters_lengthen_blocks():
    rng = np.random.default_rng(8)
    vol = np.exp(ar1(0.97, (4000,), 8) * 0.2)
    x = vol * rng.standard_normal(4000)
    assert S.volatility_aware_block_length(x) > 3 * S.optimal_block_length(x)


@pytest.mark.parametrize("method,fn", [("fdr_bh", S.benjamini_hochberg), ("holm", S.holm)])
@given(p=st.lists(st.floats(0, 1), min_size=1, max_size=40))
@settings(max_examples=60, deadline=None)
def test_multiple_testing_matches_statsmodels(method, fn, p):
    reject, adjusted, *_ = multipletests(p, 0.05, method)
    got = fn(p, 0.05)
    np.testing.assert_allclose(got.p_adjusted, adjusted, atol=1e-12)
    clear = np.abs(adjusted - 0.05) > 1e-9  # ties at the threshold are decided by rounding
    np.testing.assert_array_equal(got.reject[clear], reject[clear])


# --- Bootstrap mechanics --------------------------------------------------------------------------


@pytest.mark.parametrize("block", [1.0, 4.0, 25.0])
def test_bootstrap_indices_follow_the_stationary_scheme(block):
    n = 300
    idx = S.stationary_bootstrap_indices(n, block, 2000, np.random.default_rng(9))
    assert idx.shape == (2000, n) and idx.min() >= 0 and idx.max() < n
    continued = ((np.diff(idx, axis=1) % n) == 1).mean()
    assert continued == pytest.approx(1 - 1 / block + 1 / block / n, abs=0.01)
    share = np.bincount(idx.ravel(), minlength=n) / idx.size * n
    assert abs(share - 1).max() < 0.25  # every observation equally likely


def test_bootstrap_is_seeded_and_chunking_bounds_memory():
    x = ar1(0.3, (400,), 10)
    assert S.bootstrap_mean_ci(x, seed=1, n_boot=200) == S.bootstrap_mean_ci(x, seed=1, n_boot=200)
    assert S.bootstrap_mean_ci(x, seed=1, n_boot=200) != S.bootstrap_mean_ci(x, seed=2, n_boot=200)
    shapes = [i.shape for i in S.bootstrap_index_chunks(400, 3.0, 25, 0, max_cells=4000)]
    assert shapes == [(10, 400), (10, 400), (5, 400)]
    explicit = np.concatenate([x[i].mean(axis=1) for i in S.bootstrap_index_chunks(400, 5.0, 60, 3)])
    np.testing.assert_allclose(S.bootstrap_means(x[:, None], 5.0, 60, 3)[:, 0], explicit, atol=1e-12)


def test_garbage_is_refused():
    for bad in ([1.0, np.nan, 2.0], [1.0], []):
        with pytest.raises(ValueError):
            S.newey_west_tstat(bad)
    for fn in (S.sharpe_ratio, S.sharpe_se):
        with pytest.raises(ValueError, match="zero variance"):
            fn(np.ones(50))


# --- Calibration by simulation --------------------------------------------------------------------


@pytest.mark.parametrize("phi", [0.0, 0.3])
def test_interval_coverage_is_near_nominal(phi):
    mean, runs = 0.05, 300
    sharpe = mean * math.sqrt(1 - phi**2)
    hit = np.zeros(2)
    for k, x in enumerate(ar1(phi, (runs, 600), 11) + mean):
        a, b = S.bootstrap_mean_ci(x, n_boot=300, seed=k), S.bootstrap_sharpe_ci(x, n_boot=300, seed=k)
        hit += (a.lo <= mean <= a.hi, b.lo <= sharpe <= b.hi)
    assert (hit / runs > 0.90).all() and (hit / runs < 0.985).all(), hit / runs


@pytest.mark.parametrize("phi", [0.0, 0.3, 0.6])
def test_psr_false_positive_rate_survives_autocorrelation(phi):
    paths = ar1(phi, (1200, 1000), 12)
    robust = np.mean([S.probabilistic_sharpe(x) > 0.95 for x in paths])
    assert 0.03 < robust < 0.08, robust
    if phi == 0.6:  # what the textbook iid formula would do
        assert np.mean([S.probabilistic_sharpe(x, lags=0) > 0.95 for x in paths]) > 0.15


def test_deflated_sharpe_rejects_the_best_of_many_lucky_strategies():
    psr = dsr = 0
    for returns in np.random.default_rng(13).standard_normal((150, 100, 500)) * 0.01:
        best = returns[np.argmax(returns.mean(axis=1) / returns.std(axis=1))]
        psr += S.probabilistic_sharpe(best) > 0.95
        dsr += S.deflated_sharpe(best, 100).dsr > 0.95
    assert psr / 150 > 0.9, "selection should fool the undeflated ratio"
    assert dsr / 150 <= 0.05


def test_deflated_sharpe_still_accepts_a_real_edge():
    x = np.random.default_rng(14).standard_normal(3000) + 0.12
    assert S.deflated_sharpe(x, 100).dsr > 0.95


def test_bh_controls_false_discoveries():
    rng = np.random.default_rng(15)
    false_share, any_null, power = [], 0, []
    for _ in range(1000):
        z = rng.standard_normal(50)
        any_null += S.benjamini_hochberg(2 * sps.norm.sf(np.abs(z)), 0.1).reject.any()
        z[:10] += 4
        r = S.benjamini_hochberg(2 * sps.norm.sf(np.abs(z)), 0.1).reject
        false_share.append(r[10:].sum() / max(r.sum(), 1))
        power.append(r[:10].mean())
    assert any_null / 1000 < 0.13
    assert np.mean(false_share) < 0.1
    assert np.mean(power) > 0.8


def test_diebold_mariano_size_and_power_with_overlapping_targets():
    h, rejections = 10, 0
    for seed in range(400):
        rng = np.random.default_rng(seed)
        shock = rng.standard_normal(1209)
        y = np.convolve(shock, np.ones(h), mode="valid")  # an h-step sum sampled every step
        a, b = rng.standard_normal((2, y.size))
        rejections += S.diebold_mariano((y - a) ** 2, (y - b) ** 2, h).p_value < 0.05
    assert rejections / 400 < 0.08
    good = S.diebold_mariano((y - 0.5 * y) ** 2, y**2, h)
    assert good.mean_diff < 0 and good.p_value < 0.01
    flipped = S.diebold_mariano(y**2, (y - 0.5 * y) ** 2, h)
    assert flipped.stat == pytest.approx(-good.stat) and flipped.p_value == pytest.approx(good.p_value)


def test_spa_size_and_power():
    rejected = 0
    for seed in range(120):
        f = np.random.default_rng(seed).standard_normal((300, 15))
        rejected += S.spa_test(f, n_boot=300, seed=seed).p_value < 0.05
    assert rejected / 120 < 0.12
    f = np.random.default_rng(99).standard_normal((600, 15))
    f[:, 7] += 0.25
    f[:, 3] -= 3  # a hopeless candidate must not hide the good one
    r = S.spa_test(f, n_boot=500)
    assert r.best == 7 and r.p_value < 0.01
    assert r.p_lower <= r.p_value <= r.p_upper
    same_as_benchmark = np.c_[f[:, 7], np.zeros(600)]
    assert S.spa_test(same_as_benchmark, n_boot=200).best == 0

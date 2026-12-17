import json

import numpy as np
import pytest
from hypothesis import given, settings
from hypothesis import strategies as st

from research import validation as V
from research.data import DAY_NS, HOUR_NS, MINUTE_NS, SECOND_NS

T0 = V.day_start_ns("2026-12-01")


@given(
    gaps=st.lists(st.integers(0, 5 * HOUR_NS), min_size=2, max_size=300), offset=st.integers(0, DAY_NS), horizon=st.integers(1, 30 * HOUR_NS),
    embargo=st.integers(0, 10 * HOUR_NS), train_days=st.integers(1, 5), test_days=st.integers(1, 3), mode=st.sampled_from(["expanding", "rolling"]),
    tail=st.one_of(st.none(), st.integers(0, 10)),
)
@settings(deadline=None, max_examples=300)
def test_walk_forward_never_leaks(gaps, offset, horizon, embargo, train_days, test_days, mode, tail):
    ts = T0 + offset + np.cumsum(gaps)
    end = None if tail is None else int(ts[-1]) - tail * HOUR_NS
    tested = []
    for f in V.walk_forward(ts, horizon_ns=horizon, train_days=train_days, test_days=test_days, embargo_ns=embargo, mode=mode, end_ns=end):
        assert f.train.size and f.test.size
        assert ts[f.train].max() + horizon + embargo <= f.test_start_ns <= ts[f.test].min(), "a training label reaches the test block"
        assert ts[f.test].max() < f.test_end_ns
        assert f.test_start_ns % DAY_NS == 0
        if mode == "rolling":
            assert ts[f.train].min() >= f.test_start_ns - train_days * DAY_NS
        if end is not None:
            assert ts[f.test].max() + horizon <= end, "a label reaches the protected period"
        tested.append(f.test)
    if tested:
        rows = np.concatenate(tested)
        assert np.unique(rows).size == rows.size and (np.diff(rows) > 0).all(), "test blocks overlap"


def test_walk_forward_known_answer():
    ts = T0 + HOUR_NS * np.arange(5 * 24)
    folds = list(V.walk_forward(ts, horizon_ns=2 * HOUR_NS, train_days=2, embargo_ns=HOUR_NS))
    assert len(folds) == 3
    assert (folds[0].train[-1], folds[0].test[0], folds[0].test[-1]) == (45, 48, 71)  # 45h + 2h + 1h = 48h
    assert [f.train[0] for f in folds] == [0, 0, 0]
    assert [f.train[0] for f in V.walk_forward(ts, horizon_ns=HOUR_NS, train_days=2, mode="rolling")] == [0, 24, 48]


@pytest.mark.parametrize("kw", [{"horizon_ns": 0, "train_days": 1}, {"horizon_ns": 1, "train_days": 0}, {"horizon_ns": 1, "train_days": 1, "mode": "random"}])
def test_walk_forward_rejects_bad_arguments(kw):
    with pytest.raises(ValueError):
        list(V.walk_forward(T0 + np.arange(10), **kw))
    with pytest.raises(ValueError, match="ascending"):
        list(V.walk_forward(np.array([2, 1]), horizon_ns=1, train_days=1))


def test_locked_test_set_records_every_look(tmp_path, capsys):
    log = tmp_path / "access.jsonl"
    lock = V.LockedTestSet(T0 + DAY_NS, T0 + 2 * DAY_NS, log=log)
    ts = T0 + HOUR_NS * np.arange(72)
    dev = lock.development_mask(ts, 3 * HOUR_NS)
    assert dev.sum() == 22 and not log.exists(), "development rows need no access"
    assert (ts[dev] + 3 * HOUR_NS).max() <= lock.start_ns
    assert lock.select(ts, "final evaluation", config_hash="abc").sum() == 24
    assert capsys.readouterr().err == ""
    assert lock.open("just one more look") == 2
    assert "opened for the 2. time" in capsys.readouterr().err
    entries = [json.loads(x) for x in log.read_text().splitlines()]
    assert [(e["access"], e["reason"]) for e in entries] == [(1, "final evaluation"), (2, "just one more look")]
    assert V.LockedTestSet(0, 1, name="other", log=log).accesses() == []
    with pytest.raises(ValueError, match="why"):
        lock.open("  ")


def knn_score(train_of):
    """Out-of-sample R^2 of nearest-neighbour regression on time alone: it can only exploit leakage."""
    n = 1500
    t = np.arange(n)

    def score(y):
        errors = base = 0.0
        for test in np.array_split(t, 10)[2:]:
            train = train_of(t, test)
            nearest = train[np.abs(train[None, :] - test[:, None]).argmin(axis=1)]
            errors += ((y[test] - y[nearest]) ** 2).sum()
            base += ((y[test] - y[train].mean()) ** 2).sum()
        return 1 - errors / base

    return score


def test_leakage_check_finds_overlapping_labels_but_passes_a_purged_split():
    h = 50
    y = np.convolve(np.random.default_rng(1).standard_normal(1500 + h - 1), np.ones(h), mode="valid")  # overlapping h-step labels
    leaky = knn_score(lambda t, test: np.setdiff1d(t, test[::2]))  # interleaved: neighbours share most of the label
    purged = knn_score(lambda t, test: t[t + h <= test[0]])
    bad = V.leakage_check(leaky, y, n_draws=30)
    good = V.leakage_check(purged, y, n_draws=30)
    assert not bad.passed and bad.null_scores.mean() > 0.5
    assert good.passed and good.null_scores.mean() < 0.05
    # Shuffling destroys the overlap, so it only sees test rows that are also training rows.
    shared = knn_score(lambda t, test: t)
    assert not V.leakage_check(shared, y, method="shuffle", n_draws=10).passed
    assert V.leakage_check(purged, y, method="shuffle", n_draws=10).passed


def test_leakage_check_keeps_real_skill_distinct_from_noise():
    rng = np.random.default_rng(3)
    x = rng.standard_normal(2000)
    y = 0.3 * x + rng.standard_normal(2000)

    def score(labels):
        beta = (x[:1000] @ labels[:1000]) / (x[:1000] @ x[:1000])
        return float(np.corrcoef(beta * x[1000:], labels[1000:])[0, 1])

    r = V.leakage_check(score, y, n_draws=99)
    assert r.score > 0.2 and r.p_value == pytest.approx(0.01)
    with pytest.raises(ValueError, match="method"):
        V.leakage_check(score, y, method="magic")


def test_day_start():
    assert V.day_start_ns("1970-01-02") == DAY_NS and T0 % DAY_NS == 0
    assert MINUTE_NS == 60 * SECOND_NS

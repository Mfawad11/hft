"""Dashboard: what it shows for real engine output and invented runs, and the access rules around it.

The server runs in-process on an ephemeral port. Engine output comes from a short real backtest when the
binary and one day of event logs exist; otherwise that test is skipped, never faked.
"""
from __future__ import annotations

import http.client
import json
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "dashboard"))

import exporter  # noqa: E402
import make_fixture  # noqa: E402
from rundata import RunData  # noqa: E402
from server import Dashboard, Settings  # noqa: E402

VIEW = "v" * 32
KILL = "k" * 32
BACKTEST = ROOT / "build-main/backtest"
DAY = "2026-11-25"


def fixture(root: Path, scenario: str) -> Path:
    out, _, _ = make_fixture.generate(root, scenario, 1.0, 11, time.time_ns())
    return out


class Server:
    def __init__(self, runs: Path, **kw):
        self.srv = Dashboard(Settings(runs, port=0, **kw))
        self.port = self.srv.server_address[1]
        self.t = threading.Thread(target=self.srv.serve_forever, daemon=True)
        self.t.start()

    def request(self, method: str, path: str, headers: dict | None = None, body: bytes | None = None):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        h = {"Host": f"127.0.0.1:{self.port}", **(headers or {})}
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, data

    def close(self):
        self.srv.shutdown()
        self.srv.server_close()


@pytest.fixture
def server(tmp_path):
    made = []

    def make(**kw):
        s = Server(tmp_path, **kw)
        made.append(s)
        return s
    yield make
    for s in made:
        s.close()


# --- invented runs ---------------------------------------------------------------------------------

def test_fixture_mode_is_never_shown_as_trading(tmp_path, server):
    fixture(tmp_path, "normal")
    status, body = server().request("GET", "/api/state?run=fixture-normal")
    assert status == 200
    run = json.loads(body)["run"]
    assert run["mode"] == "fixture" and run["mode_conflict"] is None


def test_stale_state_is_reported_stale(tmp_path):
    out = fixture(tmp_path, "normal")
    run = RunData(out, stale_after_s=5.0)
    run.refresh()
    later = time.time_ns() + 60 * 1_000_000_000
    assert run.freshness(later)["status"] == "stale"
    text = exporter.render(run, later)
    # stale: no PnL or risk-state series that would look current
    assert "hft_equity" not in text and "hft_net_pnl" not in text


def test_young_run_says_why_statistics_are_missing(tmp_path):
    out = fixture(tmp_path, "young")
    run = RunData(out, stale_after_s=5.0)
    run.refresh()
    q = run.quant(0.0)
    # a statistic that cannot be computed is null with its reason, never a number from too little data
    for name in ("sharpe", "sortino", "value_at_risk"):
        assert q[name]["value"] is None and q[name]["reason"]


# --- access control --------------------------------------------------------------------------------

def test_unknown_host_header_is_refused(tmp_path, server):
    fixture(tmp_path, "normal")
    s = server()
    status, _ = s.request("GET", "/api/runs", {"Host": "evil.example"})
    assert status == 421


def test_view_token_required_when_configured(tmp_path, server):
    fixture(tmp_path, "normal")
    s = server(view_token=VIEW)
    assert s.request("GET", "/api/runs")[0] == 401
    assert s.request("GET", "/api/runs", {"Authorization": f"Bearer {VIEW}"})[0] == 200
    assert s.request("GET", "/healthz")[0] in (200, 503)  # public, and says nothing about positions


def test_non_loopback_without_token_refuses_to_start(tmp_path):
    with pytest.raises(ValueError):
        Dashboard(Settings(tmp_path, host="0.0.0.0", port=0))


def test_kill_disabled_without_token(tmp_path, server):
    out = fixture(tmp_path, "normal")
    s = server()
    status, _ = s.request("POST", "/api/kill", {"Content-Type": "application/json", "Origin": f"http://127.0.0.1:{s.port}"},
                          json.dumps({"run": "fixture-normal"}).encode())
    assert status == 403
    assert not (out / "KILL").exists()


def test_kill_needs_token_and_same_origin(tmp_path, server):
    out = fixture(tmp_path, "normal")
    s = server(kill_token=KILL)
    body = json.dumps({"run": "fixture-normal", "reason": "test"}).encode()
    origin = f"http://127.0.0.1:{s.port}"
    base = {"Content-Type": "application/json", "Content-Length": str(len(body))}
    assert s.request("POST", "/api/kill", {**base, "Origin": "http://evil.example", "X-Kill-Token": KILL}, body)[0] == 403
    assert s.request("POST", "/api/kill", {**base, "Origin": origin, "X-Kill-Token": "wrong" * 8}, body)[0] == 401
    assert not (out / "KILL").exists()
    status, reply = s.request("POST", "/api/kill", {**base, "Origin": origin, "X-Kill-Token": KILL}, body)
    assert status == 200 and json.loads(reply)["created"]
    assert (out / "KILL").exists()


# --- real engine output ----------------------------------------------------------------------------

@pytest.fixture(scope="module")
def backtest_run(tmp_path_factory):
    if not BACKTEST.exists() or not (ROOT / f"data/events/ADAUSDT_{DAY}.evt").exists():
        pytest.skip("needs build-main/backtest and the event logs of " + DAY)
    out = tmp_path_factory.mktemp("runs") / "bt-short"
    cmd = [str(BACKTEST), "--config", str(ROOT / "configs/backtest.ini"), "--run-dir", str(out),
           "--set", f"data.from={DAY}", "--set", f"data.to={DAY}",
           "--set", f"replay.start={DAY}T00:00:00Z", "--set", f"replay.end={DAY}T01:00:00Z"]
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=600)
    assert r.returncode == 0, r.stderr[-2000:]
    return out


def test_dashboard_reads_real_backtest_output(backtest_run, server):
    s = server()
    shutil.copytree(backtest_run, s.srv.store.root / backtest_run.name)
    status, body = s.request("GET", f"/api/state?run={backtest_run.name}")
    assert status == 200
    run = json.loads(body)["run"]
    assert run["mode"] == "backtest" and run["meta_error"] is None and run["symbols"] == ["ADAUSDT", "DOGEUSDT", "BTCUSDT"]
    status, body = s.request("GET", f"/api/equity?run={backtest_run.name}&points=50")
    assert status == 200
    eq = json.loads(body)
    assert eq["mode"] == "backtest" and eq["reason"] is None
    status, text = s.request("GET", f"/metrics?run={backtest_run.name}")
    assert status == 200 and b"# TYPE" in text


def test_backtest_kill_is_refused(backtest_run, tmp_path):
    shutil.copytree(backtest_run, tmp_path / backtest_run.name)
    s = Server(tmp_path, kill_token=KILL)
    try:
        body = json.dumps({"run": backtest_run.name}).encode()
        status, _ = s.request("POST", "/api/kill", {"Content-Type": "application/json", "Content-Length": str(len(body)),
                                                    "Origin": f"http://127.0.0.1:{s.port}", "X-Kill-Token": KILL}, body)
        assert status == 409
    finally:
        s.close()


# --- the dashboard's standard-library statistics agree with the research code ---------------------

def test_quant_matches_research_metrics():
    import numpy as np
    import quant
    from research import metrics

    rng = np.random.default_rng(3)
    e = rng.standard_normal(3000)
    r = np.convolve(e, [1.0, 0.6, 0.3])[:3000] * 1e-4  # autocorrelated, as bar returns are
    for q in (24.0, 365.0, 8760.0):
        eta_d, lags_d = quant.annualisation(r.tolist(), q)
        eta_r, lags_r = metrics.annualisation(r, q)
        assert lags_d == lags_r
        assert eta_d == pytest.approx(eta_r, rel=1e-9)
    pnl = rng.standard_t(3, 500) * 10.0
    tail = quant.tail_risk(pnl.tolist(), 10_000.0)
    var, es, k = metrics.var_es(pnl, quant.TAIL_LEVEL)
    assert tail["value_at_risk"]["value"] == pytest.approx(var, rel=1e-12)
    assert tail["expected_shortfall"]["value"] == pytest.approx(es, rel=1e-12)
    assert tail["expected_shortfall"]["detail"]["tail_hours"] == k

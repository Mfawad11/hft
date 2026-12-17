#!/usr/bin/env python3
"""Operator dashboard for one trading engine. Standard library only, separate process, read-only.

  dashboard/server.py --runs runs                      # picks the most relevant run
  dashboard/server.py --runs runs --run 20261216-paper # pins one run

It only reads files the engine writes, so it can crash, hang or be restarted without touching
trading. The single exception is the kill request, which is off unless HFT_DASHBOARD_KILL_TOKEN is set.

Access control
  * Loopback by default. Any other address needs HFT_DASHBOARD_TOKEN, sent as HTTP Basic password or
    Bearer token. There is no TLS here: put a TLS proxy or an SSH tunnel in front.
  * The Host header must be an IP literal, localhost or an --allow-host name. Otherwise a web page
    could rebind its own DNS name to 127.0.0.1 and read positions through the operator's browser.
  * The kill request needs its own token in a custom header and a matching Origin, so neither a
    foreign page nor a view-only user can send it. Failed attempts are logged but never rate limited:
    a lockout would let anyone block the kill switch.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import hmac
import ipaddress
import json
import os
import re
import sys
import threading
import time
from dataclasses import dataclass, field
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import parse_qs, urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parent))

import exporter  # noqa: E402
import quant  # noqa: E402
from rundata import RunData, RunStore, js_safe, num  # noqa: E402

PAGE = Path(__file__).resolve().parent / "index.html"
MIN_TOKEN = 24
MAX_BODY = 4096
COMPARE_BUDGET_S = 1.5  # time one /api/runs call may spend reading files; the rest follows on later calls


def is_loopback(host: str) -> bool:
    if host == "localhost":
        return True
    try:
        return ipaddress.ip_address(host).is_loopback
    except ValueError:
        return False


@dataclass
class Settings:
    runs: Path
    run: str | None = None
    host: str = "127.0.0.1"
    port: int = 8787
    stale_after_s: float = 5.0
    risk_free: float = 0.0
    view_token: str | None = None
    kill_token: str | None = None
    allow_hosts: frozenset[str] = field(default_factory=frozenset)

    def validate(self) -> None:
        for name, token in (("HFT_DASHBOARD_TOKEN", self.view_token), ("HFT_DASHBOARD_KILL_TOKEN", self.kill_token)):
            if token is not None and len(token) < MIN_TOKEN:
                raise ValueError(f"{name} must have at least {MIN_TOKEN} characters (try: openssl rand -hex 24)")
        if self.view_token and self.view_token == self.kill_token:
            raise ValueError("the view token and the kill token must differ")
        if not is_loopback(self.host) and not self.view_token:
            raise ValueError(f"refusing to listen on {self.host} without HFT_DASHBOARD_TOKEN")


class Page:
    """index.html plus a Content-Security-Policy that allows exactly its own inline script and style."""

    def __init__(self, path: Path = PAGE):
        self.path, self.mtime = path, 0
        self.body, self.csp = b"", ""

    def load(self) -> tuple[bytes, str]:
        mtime = self.path.stat().st_mtime_ns
        if mtime != self.mtime:
            self.body, self.mtime = self.path.read_bytes(), mtime

            def hashes(tag: str) -> str:
                found = re.findall(rf"<{tag}>(.*?)</{tag}>".encode(), self.body, re.S)
                return " ".join(f"'sha256-{base64.b64encode(hashlib.sha256(x).digest()).decode()}'" for x in found)

            self.csp = (f"default-src 'none'; script-src {hashes('script')}; style-src {hashes('style')}; img-src data:; "
                        "connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'")
        return self.body, self.csp


def state_view(store: RunStore, run: RunData, settings: Settings, now_ns: int) -> dict[str, Any]:
    mode, conflict = run.mode()
    fresh = run.freshness(now_ns)
    recorded = run.state is None and fresh["status"] == "finished"
    others = [r for r in store.scan(now_ns) if r["id"] != run.id and (
        r["status"] == "running" or r["status"] == "stale" and r["mode"] in ("live", "paper")
        and now_ns - r["last_ns"] < store.CRASH_INTEREST_S * 1_000_000_000)]
    return {
        "server_ns": now_ns,
        "run": {"id": run.id, "mode": mode, "mode_conflict": conflict, "symbols": run.meta.get("symbols"),
                "start_ns": run.meta.get("start_ns"), "end_ns": run.meta.get("end_ns"), "status": fresh["status"],
                "status_reason": fresh["reason"], "meta_error": run.meta_error},
        "age_s": fresh["age_s"], "stale_after_s": settings.stale_after_s, "stale": fresh["status"] in ("stale", "no_state"),
        "state": run.recorded_state() if recorded else run.state,
        "state_source": "recorded files" if recorded else "state.json" if run.state else None,
        "state_error": None if recorded else run.state_error,
        "quant": run.quant(settings.risk_free),
        "kill": {"enabled": settings.kill_token is not None and mode != "backtest", **run.kill_status()},
        "warnings": run.warnings(),
        "other_engines": others,
    }


def run_summary(run: RunData, settings: Settings, now_ns: int, deadline: float) -> dict[str, Any]:
    with run.lock:
        run.refresh(max(deadline - time.monotonic(), 0.05))
        mode, conflict = run.mode()
        eq, q = run.equity, run.quant(settings.risk_free)
        net = eq.last[0] - eq.capital if eq.last else None
        start = eq.first_ts or num(run.meta.get("start_ns"))
        end = eq.last_ts or num(run.meta.get("end_ns"))
        return {
            "id": run.id, "mode": mode, "mode_conflict": conflict, "status": run.freshness(now_ns)["status"],
            "complete": run.progress() >= 1,
            "symbols": run.meta.get("symbols"), "config_hash": run.meta.get("config_hash"), "start_ns": start, "end_ns": end,
            "days": (end - start) / 1e9 / 86400 if start and end else None, "capital": eq.capital, "net_pnl": net,
            "return": net / eq.capital if net is not None and eq.capital else None,
            "fills": run.fills.n if run.tails[1].exists else None,
            "max_drawdown": q["max_drawdown"], "sharpe": q["sharpe"], "expected_shortfall": q["expected_shortfall"],
        }


class Comparison:
    """Summaries of all runs. Those of finished runs are remembered until their files change, so a
    long list costs its reading time once."""

    def __init__(self) -> None:
        self.done: dict[str, tuple[Any, dict[str, Any]]] = {}

    @staticmethod
    def signature(path: Path) -> tuple[Any, ...]:
        sig = []
        for name in ("meta.json", "equity.csv", "fills.csv"):
            try:
                st = os.stat(path / name)
                sig.append((st.st_ino, st.st_size, st.st_mtime_ns))
            except OSError:
                sig.append(None)
        return tuple(sig)

    def rows(self, store: RunStore, settings: Settings, now_ns: int) -> list[dict[str, Any]]:
        deadline = time.monotonic() + COMPARE_BUDGET_S
        out = []
        for head in store.scan(now_ns):
            rid = head["id"]
            sig = self.signature(store.root / rid)
            if rid in self.done and self.done[rid][0] == sig:
                out.append({**self.done[rid][1], "status": head["status"]})
            elif time.monotonic() < deadline and (run := store.get(rid)) is not None:
                row = run_summary(run, settings, now_ns, deadline)
                if row["complete"] and head["status"] != "running":
                    self.done[rid] = (sig, row)
                out.append(row)
            else:
                out.append({"id": rid, "mode": head["mode"], "status": head["status"], "start_ns": head["last_ns"], "complete": False})
        return sorted(out, key=lambda r: -(r["start_ns"] or 0))


class Handler(BaseHTTPRequestHandler):
    server_version = "hft-dashboard"
    sys_version = ""
    protocol_version = "HTTP/1.1"
    timeout = 15  # drop connections that stop talking
    server: "Dashboard"

    # --- plumbing -------------------------------------------------------------------------------
    def log_message(self, fmt: str, *args: Any) -> None:
        """One line per request would bury the audit trail at one poll per second: see log_request."""
        sys.stderr.write(f"{time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())} {self.client_address[0]} {fmt % args}\n")

    def log_request(self, code: Any = "-", size: Any = "-") -> None:
        if int(code) >= 400:
            self.log_message("%s %s -> %s", self.command, repr(self.path)[:200], int(code))

    def reply(self, status: int, body: bytes, ctype: str, extra: dict[str, str] | None = None) -> None:
        self.send_response(status)
        headers = {
            "Content-Type": ctype, "Content-Length": str(len(body)), "Cache-Control": "no-store",
            "X-Content-Type-Options": "nosniff", "Referrer-Policy": "no-referrer", "X-Frame-Options": "DENY",
            "Cross-Origin-Resource-Policy": "same-origin", "Cross-Origin-Opener-Policy": "same-origin", **(extra or {}),
        }
        for k, v in headers.items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def reply_json(self, status: int, obj: Any, extra: dict[str, str] | None = None) -> None:
        body = json.dumps(js_safe(obj), allow_nan=False, separators=(",", ":")).encode()
        self.reply(status, body, "application/json", extra)

    def fail(self, status: HTTPStatus, message: str, extra: dict[str, str] | None = None) -> None:
        self.close_connection = True  # a rejected request may have an unread body
        self.reply_json(status, {"error": message}, {"Connection": "close", **(extra or {})})

    def host_allowed(self) -> bool:
        try:
            name = urlsplit("//" + self.headers.get("Host", "")).hostname or ""
        except ValueError:
            return False
        if name == "localhost" or name in self.server.settings.allow_hosts:
            return True
        try:
            ipaddress.ip_address(name)
            return True
        except ValueError:
            return False

    def view_authorised(self) -> bool:
        want = self.server.settings.view_token
        if want is None:
            return True
        kind, _, value = self.headers.get("Authorization", "").partition(" ")
        if kind.lower() == "basic":
            try:
                value = base64.b64decode(value, validate=True).decode().partition(":")[2]
            except ValueError:
                return False
        elif kind.lower() != "bearer":
            return False
        return hmac.compare_digest(value.encode(), want.encode())

    def gate(self, public: bool = False) -> bool:
        if not self.host_allowed():
            self.fail(HTTPStatus.MISDIRECTED_REQUEST, "unknown Host header; start the server with --allow-host to accept it")
            return False
        if not public and not self.view_authorised():
            self.fail(HTTPStatus.UNAUTHORIZED, "authentication required", {"WWW-Authenticate": 'Basic realm="hft-dashboard"'})
            return False
        return True

    def pick_run(self, query: dict[str, list[str]]) -> RunData | None:
        """Resolves ?run=, replying 404 itself when there is nothing to show."""
        store = self.server.store
        rid = query.get("run", [None])[0] or store.default_id(time.time_ns())
        run = store.get(rid) if rid else None
        if run is None:
            self.fail(HTTPStatus.NOT_FOUND, "no such run" if rid else f"no runs in {store.root.name}/ yet")
        return run

    # --- routes ---------------------------------------------------------------------------------
    def do_GET(self) -> None:
        url = urlsplit(self.path)
        if not self.gate(public=url.path == "/healthz"):
            return
        try:
            query = parse_qs(url.query, max_num_fields=8)
        except ValueError:
            return self.fail(HTTPStatus.BAD_REQUEST, "bad query")
        route = {"/": self.get_page, "/api/state": self.get_state, "/api/equity": self.get_equity, "/api/runs": self.get_runs,
                 "/metrics": self.get_metrics, "/healthz": self.get_health}.get(url.path)
        if route is None:
            return self.fail(HTTPStatus.METHOD_NOT_ALLOWED if url.path == "/api/kill" else HTTPStatus.NOT_FOUND,
                             "use POST" if url.path == "/api/kill" else "not found")
        route(query)

    do_HEAD = do_GET

    def get_page(self, query: dict[str, list[str]]) -> None:
        body, csp = self.server.page.load()
        self.reply(200, body, "text/html; charset=utf-8", {"Content-Security-Policy": csp})

    def get_state(self, query: dict[str, list[str]]) -> None:
        if (run := self.pick_run(query)) is None:
            return
        with run.lock:
            run.refresh()
            view = state_view(self.server.store, run, self.server.settings, time.time_ns())
        self.reply_json(200, view)

    def get_equity(self, query: dict[str, list[str]]) -> None:
        if (run := self.pick_run(query)) is None:
            return
        try:
            points = int(query.get("points", ["600"])[0])
            window = float(query.get("window", ["0"])[0])
        except ValueError:
            return self.fail(HTTPStatus.BAD_REQUEST, "points and window must be numbers")
        if not 2 <= points <= 2000 or not 0 <= window <= 10 * quant.YEAR_S:
            return self.fail(HTTPStatus.BAD_REQUEST, "points must be 2..2000 and window non-negative seconds")
        with run.lock:
            run.refresh()
            reason = run.equity.error or (None if run.tails[0].exists else "equity.csv does not exist")
            self.reply_json(200, {"run": run.id, "mode": run.mode()[0], "reason": reason, "progress": run.progress(),
                                  **run.equity.series(window or None, points)})

    def get_runs(self, query: dict[str, list[str]]) -> None:
        store, now = self.server.store, time.time_ns()
        groups: dict[str, list[Any]] = {}
        with self.server.comparison_lock:
            for r in self.server.comparison.rows(store, self.server.settings, now):
                groups.setdefault(r["mode"], []).append(r)  # grouped, so paper is never ranked against live
        self.reply_json(200, {"default": store.default_id(now), "modes": groups})

    def get_metrics(self, query: dict[str, list[str]]) -> None:
        store = self.server.store
        rid = query.get("run", [None])[0] or store.default_id(time.time_ns())
        run = store.get(rid) if rid else None
        if run is None:
            text = exporter.render(None, time.time_ns())
        else:
            with run.lock:
                run.refresh_state()
                text = exporter.render(run, time.time_ns())
        self.reply(200, text.encode(), "text/plain; version=0.0.4; charset=utf-8")

    def get_health(self, query: dict[str, list[str]]) -> None:
        """Unauthenticated for probes, so it says nothing about positions or run names."""
        store = self.server.store
        rid = store.default_id(time.time_ns())
        run = store.get(rid) if rid else None
        if run is None:
            return self.reply_json(503, {"status": "no run", "age_s": None})
        with run.lock:
            run.refresh_state()
            fresh = run.freshness(time.time_ns())
        self.reply_json(200 if fresh["status"] == "running" else 503, {"status": fresh["status"], "age_s": fresh["age_s"]})

    def do_POST(self) -> None:
        url = urlsplit(self.path)
        if not self.gate():
            return
        if url.path != "/api/kill":
            return self.fail(HTTPStatus.NOT_FOUND, "not found")
        token = self.server.settings.kill_token
        if token is None:
            return self.fail(HTTPStatus.FORBIDDEN, "the kill request is disabled: set HFT_DASHBOARD_KILL_TOKEN and restart the dashboard")
        origin = self.headers.get("Origin", "")
        host = self.headers.get("Host", "")
        if origin not in (f"http://{host}", f"https://{host}") or self.headers.get("Sec-Fetch-Site", "same-origin") != "same-origin":
            return self.deny_kill(HTTPStatus.FORBIDDEN, "cross-origin request refused")
        if not hmac.compare_digest(self.headers.get("X-Kill-Token", "").encode(), token.encode()):
            return self.deny_kill(HTTPStatus.UNAUTHORIZED, "wrong kill token")
        if self.headers.get_content_type() != "application/json":
            return self.deny_kill(HTTPStatus.UNSUPPORTED_MEDIA_TYPE, "send application/json")
        length = self.headers.get("Content-Length", "")
        if not length.isdigit() or int(length) > MAX_BODY:
            return self.deny_kill(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, f"body must be at most {MAX_BODY} bytes")
        try:
            body = json.loads(self.rfile.read(int(length)))
            rid, reason = body["run"], str(body.get("reason") or "")[:500]
        except (ValueError, KeyError, TypeError, AttributeError):
            return self.deny_kill(HTTPStatus.BAD_REQUEST, 'expected {"run": "<id>", "reason": "..."}')
        run = self.server.store.get(rid) if isinstance(rid, str) else None
        if run is None:
            return self.deny_kill(HTTPStatus.NOT_FOUND, "no such run")
        with run.lock:
            run.refresh_state()
            if run.mode()[0] == "backtest":
                return self.deny_kill(HTTPStatus.CONFLICT, "a backtest has nothing to stop")
            detail = {"requested_ns": time.time_ns(), "source": "dashboard", "client": self.client_address[0], "reason": reason}
            try:
                created = run.request_kill(detail)
            except OSError as e:
                self.log_message("KILL REQUEST FAILED run=%s: %s", run.id, e)
                return self.fail(HTTPStatus.INTERNAL_SERVER_ERROR,
                                 f"could not write the KILL file ({e.strerror}). Stop the engine from a shell now.")
            status = run.kill_status()
        self.log_message("KILL REQUEST run=%s new=%s reason=%r", run.id, created, reason)
        self.reply_json(200, {"created": created, **status})

    def deny_kill(self, status: HTTPStatus, message: str) -> None:
        self.log_message("KILL REQUEST DENIED %s: %s", int(status), message)
        self.fail(status, message)


class Dashboard(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, settings: Settings):
        settings.validate()
        self.settings = settings
        self.store = RunStore(settings.runs, settings.run, settings.stale_after_s)
        self.page = Page()
        self.comparison, self.comparison_lock = Comparison(), threading.Lock()
        super().__init__((settings.host, settings.port), Handler)


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(description="Operator dashboard", epilog="Tokens come from the environment: HFT_DASHBOARD_TOKEN "
                                "(view, required off loopback) and HFT_DASHBOARD_KILL_TOKEN (enables the kill request).")
    p.add_argument("--runs", type=Path, default=Path("runs"), help="directory that contains the run directories")
    p.add_argument("--run", help="always show this run id")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8787)
    p.add_argument("--stale-after", type=float, default=5.0, metavar="S", help="state older than this is stale (default 5)")
    p.add_argument("--risk-free", type=float, default=0.0, metavar="R", help="annual risk-free rate for the ratios, e.g. 0.04")
    p.add_argument("--allow-host", action="append", default=[], metavar="NAME", help="extra DNS name accepted in the Host header")
    a = p.parse_args(argv)
    settings = Settings(a.runs, a.run, a.host, a.port, a.stale_after, a.risk_free, os.environ.get("HFT_DASHBOARD_TOKEN") or None,
                        os.environ.get("HFT_DASHBOARD_KILL_TOKEN") or None, frozenset(h.lower() for h in a.allow_host))
    try:
        srv = Dashboard(settings)
    except (ValueError, OSError) as e:
        print(f"dashboard: {e}", file=sys.stderr)
        return 2
    kill = "enabled" if settings.kill_token else "disabled"
    print(f"dashboard on http://{a.host}:{srv.server_address[1]}/ reading {a.runs}/, kill request {kill}", file=sys.stderr)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())

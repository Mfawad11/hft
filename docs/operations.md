# Operations

How to build, run, watch and stop the system, and what to do when it stops itself. Only backtest and paper
modes exist; live trading has no program (see [security.md](security.md) §1).

## 1. Setup (once)

```
python3 -m venv .venv && .venv/bin/pip install numpy==2.5.5 scipy==1.18.1 polars==2.2.0 scikit-learn==1.10.0 \
    lightgbm==4.7.0 statsmodels==0.15.0 matplotlib==3.11.2 websockets==17.4 pytest==9.2.0 hypothesis==6.176.1 \
    cmake==4.5.1 ninja==1.13.2
make build      # GCC 13 or newer, OpenSSL headers (libssl-dev)
make test       # ctest and pytest; both must pass before any run counts
```

The build is fixed at `-march=x86-64-v3` (Haswell or newer) so that results are the same on any such machine.

## 2. Modes

| Mode | Program | Market data | Venue | Money |
|---|---|---|---|---|
| backtest | `build-main/backtest` | recorded event logs (`data/events`) | simulator | none |
| paper | `build-main/paper` | live Bybit public stream | simulator | none |
| live | none | | | not built |

Every run writes a directory under `runs/`, and the dashboard labels each run with its mode. The mode comes
from the program, not from a configuration key the dashboard could misread: `meta.json` → `mode`.

## 3. Paper session

```
make paper DURATION=600                     # or:
build-main/paper --config configs/paper.ini --run-dir runs/<id> --duration-s 600 [--set key=value]...
```

At start the program:

1. Checks tick and lot sizes against the venue's REST API and refuses to start if they have changed.
2. Measures the clock offset to the venue (20 samples).
3. Subscribes to depth 200, the depth the research data used, plus trades.

The engine stays `Disarmed` until warm-up is over. A **paper fill is simulated**: the venue's queue is
modelled, not observed. Paper results are therefore subject to the same queue assumptions as backtests, and
are evidence of operational stability, not of profitability.

The run directory contains:

| File | Content |
|---|---|
| `config.ini` | the resolved configuration, overrides included |
| `meta.json` | mode, configuration hash, start and end, data source |
| `state.json` | live state, rewritten every 500 ms (positions, orders, risk state, latencies, feed health) |
| `events.jsonl` | fills, risk transitions, kill reasons, shutdown |
| `fills.csv`, `equity.csv` | one row per fill; equity every `engine.equity_interval_s` |
| `latency.json` | per-stage latency histograms (p50 to p99.9) at the end |
| `summary.json` | PnL decomposition, feed faults, records lost |
| `journal.bin` | the order journal |

The exit code is 0 when the program ends with no open orders, 3 if orders are still open after the 5 s
drain, and 1 on an error.

## 4. Stopping

| Action | Effect |
|---|---|
| `Ctrl-C` / `SIGTERM` | kill switch (cancel all, block new orders), wait up to 5 s for cancels, write summaries, exit |
| `touch runs/<id>/KILL` | kill switch within 100 ms; the process **keeps running, halted**, so its state can be inspected |
| dashboard kill button | writes the same KILL file; needs `HFT_DASHBOARD_KILL_TOKEN` |

With `risk.flatten_on_halt = true`, a halt also closes positions with reduce-only IOC orders, capped by
`max_slippage_bps` and `max_order_notional`. The default is `false`: closing at market in a disorderly market
can cost more than holding. Positions the system cannot confirm (`PositionMismatch`) are **never** flattened,
because it does not know what it holds.

## 5. Automatic halts, breakers and what to do

**Latched halts.** The risk engine latches `Halted` for any of the reasons below. Clearing a halt needs an
operator re-arm with a fresh, reconciled account snapshot (`RiskEngine::rearm_after_halt`). **The paper
program does not expose a re-arm**: after a halt, end the run, find the cause, and start a new run.

| Kill reason | Meaning | First check |
|---|---|---|
| `Manual` | KILL file, dashboard button, or shutdown | none |
| `DailyLoss`, `Drawdown` | loss limit reached (`max_daily_loss`, `strategy_max_daily_loss`, `max_drawdown`) | Was it market movement or a model defect? Do not raise the limit to resume. |
| `PositionMismatch` | the engine's position differs from the venue's after `oms.mismatch_confirm_ms` | Missing fill report, duplicate, or manual activity on the account. Reconcile by hand. |
| `RejectStorm` | `reject_storm_count` rejects in `reject_storm_window_s` | Rate limits, price bands, a tick-size change, or account restrictions. |
| `InternalError` | an invariant failed (for example a non-finite funding amount) | A bug. Keep the run directory and journal. |

`StaleData`, `Connectivity` and `ModelInstability` are declared kill reasons, but no code path uses them
today. Those conditions are handled by the breakers below.

**Breakers (clear by themselves).** These cancel the affected orders and reject new ones until the condition
has been gone for `breaker_cooldown_ms`:

* stale data: book older than `max_data_age_ms`, or feed delay above `max_feed_delay_ms`;
* connectivity: feed or order link down;
* volatility: above `max_vol_bps`, and also before the first volatility estimate;
* latency: slow tick-to-order decisions outnumber fast ones by `latency_breaches`.

Per-order checks (spread, price band, slippage, size, position, exposure, rate) reject a single order and
have no state of their own.

**Soft state.** `ReduceOnly` starts when the drawdown passes `soft_drawdown` and ends after
`breaker_cooldown_ms` once the drawdown is back within it.

**Allocator.** It can suspend a single strategy on its own evidence (its realised markouts). Research runs
turn this off with `allocator.suspend_t=1e9`, and the override is recorded in `config.ini`.

## 6. Dashboard

```
make dashboard        # http://127.0.0.1:8787, loopback only
HFT_DASHBOARD_TOKEN=... .venv/bin/python dashboard/server.py --runs runs --host 0.0.0.0   # remote, behind TLS
```

It reads only run files, so it can be restarted at any time without touching trading. It marks state older
than 5 s as **stale** instead of showing old numbers as current. `/metrics` serves Prometheus text format, and
when the state is stale it omits the stale values rather than repeating them.

## 7. Crash recovery

The engine can rebuild orders, fills and positions from `journal.bin` (`Engine::recover_from`; tested in
`tests/cpp/test_engine.cpp`, "crash recovery"). The paper program does not yet use it: each start is a new
run, and the simulated venue starts empty, so there is nothing to recover. A live program would have to
recover first and then reconcile against the venue before arming.

## 8. Research pipeline (reproducing the reported numbers)

```
make data       # 20 days of Bybit archives → data/events (checksums in data/manifest.jsonl)
make prepare    # feature dumps and probe runs, training and validation
make gate1      # pre-registered fits and gate-1 tests (docs/hypotheses.md)
make final REASON="..."   # the ONE opening of the locked test period; the opening is recorded
```

Outputs go to `results/*.json`. A second `make final` is possible, but it is recorded in
`results/test_set_access.jsonl`, and any result after the first opening is no longer a clean out-of-sample
test.

## 9. Host tuning (optional, needs root)

None of the reported measurements used it; this laptop has no root access. On a dedicated host, for lower
tail latency:

* isolate two cores (`isolcpus`, `nohz_full`) and set `paper.cpu` and `feed.cpu` to them, with
  `paper.spin = true` and `feed.spin = true`;
* use the `performance` CPU governor and disable deep C-states;
* keep the clock synchronised with chrony.

Re-measure after every change: tuning without a before-and-after measurement is not evidence.

# HFT research platform

A low-latency trading engine for Bybit USDT perpetuals (ADAUSDT, DOGEUSDT; BTCUSDT as a signal-only leader),
with an event-driven backtester, an independent fail-closed risk engine, paper trading on live public data,
and a pre-registered research programme that tests whether any strategy has an edge after fees, latency
and queueing.

**Status: no strategy has passed validation, and nothing here trades real money.** The pre-registered
tests are finished: one inconclusive, three rejected ([docs/results.md](docs/results.md)). Live order entry is
compiled out by default and gated at run time ([docs/security.md](docs/security.md)). The research results,
including the rejected hypotheses, are in [docs/hypotheses.md](docs/hypotheses.md) and `results/*.json`.
Nothing in this repository promises a profit.

## What is in it

| Part | Where | Notes |
|---|---|---|
| Engine: market data, book, features, strategies, execution, risk | `include/hft/` (header-only C++20) | one engine thread; the same `Engine` runs backtest and paper |
| Programs | `apps/` | `backtest`, `paper`, `record`, `convert`, `feature_dump` |
| Venue simulator | `include/hft/sim/` | conservative queue model, latency and fault injection |
| Bybit adapters | `include/hft/net/` | public feed (in use); order gateway (tested against a mock only) |
| Research | `research/` | metrics, PSR/DSR, bootstrap, purged walk-forward, locked test set, experiments |
| Dashboard | `dashboard/` | read-only, standard library only, Prometheus `/metrics` |
| Tests | `tests/cpp`, `tests/python` | doctest and pytest |

## Quick start

```
python3 -m venv .venv && .venv/bin/pip install numpy==2.5.5 scipy==1.18.1 polars==2.2.0 scikit-learn==1.10.0 \
    lightgbm==4.7.0 statsmodels==0.15.0 matplotlib==3.11.2 websockets==17.4 pytest==9.2.0 hypothesis==6.176.1 \
    cmake==4.5.1 ninja==1.13.2          # the pins of pyproject.toml
make build                   # build-main/: every program, test and benchmark
make test                    # C++ and Python tests
make demo                    # invented 2-hour dataset and a backtest on it: no download needed
make data                    # 20 days of public Bybit archives → data/events (7 GB)
build-main/backtest --config configs/backtest.ini --run-dir runs/first --set data.from=2026-11-25 --set data.to=2026-11-25
make paper DURATION=600      # live public data, simulated venue, no orders leave the machine
make dashboard               # http://127.0.0.1:8787
```

Requirements: Linux, GCC 13 or newer, OpenSSL headers, Python 3.12, an x86-64-v3 CPU (Haswell or newer).
`make help` lists every target. Example strategy configurations are in `configs/examples/`. Running, stopping and recovery are covered in
[docs/operations.md](docs/operations.md).

## Documents

| Document | Content |
|---|---|
| [docs/research_survey.md](docs/research_survey.md) | 16 approaches surveyed, with sources and what could not be verified |
| [docs/architecture.md](docs/architecture.md) | design decisions, latency budget, unresolved risks |
| [docs/contracts.md](docs/contracts.md) | module contracts: time, units, order life cycle, risk, simulator, file formats |
| [docs/modules.md](docs/modules.md) | per-module reference: types, configuration keys, failure behaviour, tests |
| [docs/strategies.md](docs/strategies.md) | the mathematics of the features, models and strategies |
| [docs/results.md](docs/results.md) | evaluation report: verdicts, what they mean, how to reproduce |
| [docs/hypotheses.md](docs/hypotheses.md) | pre-registered hypotheses, rules, results and change log |
| [docs/metrics.md](docs/metrics.md) | definitions of every performance and risk metric |
| [docs/benchmarks.md](docs/benchmarks.md) | latency measurements and how they were taken |
| [docs/venue_bybit.md](docs/venue_bybit.md) | venue facts the code relies on |
| [docs/operations.md](docs/operations.md) | running, stopping, halts, dashboard, reproducing results |
| [docs/security.md](docs/security.md) | live-trading gate, credentials, TLS, what is not built |
| [docs/limitations.md](docs/limitations.md) | what the evidence here cannot show |
| [docs/known_issues.md](docs/known_issues.md) | defects found in review and their status |

## Principles the code enforces

* **Fail closed.** If data is missing or stale, the account is unreconciled, or a number is not finite, the
  order is refused. The kill switch latches.
* **No look-ahead.** A simulated aggressive order meets the next book after its own latency, never the last
  one seen. Passive orders queue behind all displayed size.
* **Evidence before claims.**
  * Hypotheses and their rejection criteria are written down before testing.
  * The final test period is opened once, and the opening is recorded.
  * Every reported number comes from a script in `research/experiments/` and lands in `results/`.

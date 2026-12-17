# Architecture and design decisions

Written before implementation; numbers marked *measured* were taken on the development machine. Later
changes are listed at the end rather than edited in silently.

## 1. What we are building, and for which market

| Question | Decision | Why |
|---|---|---|
| Venue | Bybit USDT linear perpetuals | Free, complete history of 100 ms L2 deltas with matching-engine timestamps and gap-checkable update ids, plus every trade. Without that, queue and latency effects cannot be tested at all. Public live feed uses the same message format, so one parser serves both. |
| Traded instruments | ADAUSDT, DOGEUSDT | Large relative tick: the spread was 8.3 bps on ADA and 2.3 bps on DOGE when measured (2026-12-16). Passive trading can only pay if half the spread exceeds the maker fee. |
| Signal-only leader | BTCUSDT (trades only) | Spread about 0.02 bps, so it cannot be traded at base-tier fees, but it reveals market-wide moves first. Its trade prints (about two million a day) carry the price. Its book archive (300 to 400 MB a day) was not downloaded, so the engine ignores leader book messages unless `engine.leader_quotes = true`. |
| Fees | maker 2.0 bps, taker 5.5 bps (base tier) | What a new account actually pays. Better tiers are a scenario, never the headline. |
| Holding period | seconds to minutes | See latency below. |

**Latency reality** (*measured*): the application-level round trip to the venue from this machine is
211 ms at best and about 330 ms at the median while other traffic shares the link. Our own processing is
measured in single microseconds. Local optimisation therefore cannot make this deployment fast; only
co-location (AWS Singapore) can. This drives three decisions:

1. Strategies must be evaluated at the latency they would really have, and the result reported as a
   function of latency.
2. Optimise local code where a co-located deployment would feel it, and stop there.
3. Never quote a microsecond figure without naming what it excludes.

## 2. Latency budget

Two columns because they answer different questions. The local targets apply to the unpinned
development laptop; measured values are in [benchmarks.md](benchmarks.md).

| # | Stage | Local target (p99) | From this laptop | Co-located (typical) |
|---|---|---|---|---|
| 1 | Feed: matching engine to our socket | not ours | 100 ms or more | 1 to 5 ms |
| 2 | Decode JSON | 5 µs | same | same |
| 3 | Book update | 1 µs | same | same |
| 4 | Features, regime, decision | 3 µs | same | same |
| 5 | Risk validation | 1 µs | same | same |
| 6 | Order construction | 2 µs | same | same |
| 7 | Transmission (TLS write) | 20 µs | same | same |
| 8 | Order entry to acknowledgement | not ours | 200 ms or more | 2 to 10 ms |
| 9 | Fill notification | not ours | 100 ms or more | 1 to 5 ms |

The co-located column is an assumption taken into simulation scenarios. We have not measured it.

## 3. Shape of the system

```mermaid
flowchart LR
  subgraph venue[Venue]
    PUB[public stream]
    ORD[order entry + private stream]
  end
  subgraph io[I/O thread]
    WS[TLS WebSocket] --> PARSE[parser + sequence check]
  end
  subgraph hot[Engine thread: single-threaded, no locks, no allocation]
    BOOK[L2 book] --> FEAT[features] --> REG[regime] --> STRAT[strategies] --> ALLOC[allocator] --> EXEC[execution engine] --> RISK{{risk gate}}
    OMS[order manager + ledger]
    RISKSTATE[(risk's own positions)]
  end
  subgraph cold[Background threads and processes]
    LOG[journal, JSONL log]
    STATE[state.json] --> DASH[dashboard, Prometheus]
  end
  PUB --> WS
  PARSE -->|SPSC ring, in place| BOOK
  RISK -->|only path out| GW[gateway: simulator or venue adapter] --> ORD
  ORD --> GW -->|exec reports| OMS
  GW --> RISKSTATE
  OMS --> LOG
  OMS --> STATE
```

The same engine object runs in backtest, paper and live. Only two things differ: the driver that calls it
(replay or sockets) and the `IOrderGateway` behind it. Research features come from the same C++ code through
`feature_dump`, so there is no second Python implementation to drift from production.

| Spec component | Where |
|---|---|
| 1 Market data gateway, 12 exchange adapters | `include/hft/net/` |
| 2 Normalisation, 3 order book manager | `include/hft/md/` |
| 4 Features, 5 regime detector, 7 predictive models | `include/hft/signal/` |
| 6 Strategy engine, 8 allocation | `include/hft/strategy/` |
| 9 Portfolio, 11 execution, 13 order management | `include/hft/exec/` |
| 10 Independent risk engine | `include/hft/risk/` |
| 14 Historical store | `data/events/*.evt` via `apps/convert.cpp`, `scripts/fetch_data.py` |
| 15 Backtesting | `include/hft/sim/`, `apps/backtest.cpp` |
| 16 Analytics | `research/` |
| 17 Monitoring | `dashboard/`, `deploy/` |
| 18 Configuration | `include/hft/core/config.hpp`, `configs/` |

## 4. Decisions

Each entry: choice, reason, what was rejected, what would change our mind.

**D1. C++20 for the trading path, Python for research.** C++ gives control of layout and allocation, and the
venue's JSON, TLS and intrinsics are all directly usable. Rust would be an equally sound choice and safer in
the concurrent parts; we keep concurrency to SPSC rings so that the advantage is small here. Python never
touches the trading path.

**D2. One engine thread.** Book, signal, risk and execution for all instruments run on one thread: total work
per message is a few microseconds, and the venue sends a few hundred messages per second. Handing work
between threads would add latency and reordering to solve a throughput problem we do not have.
Reconsider above roughly 50k messages per second per thread.

**D3. Integer ticks and lots.** Equality and ordering of prices must be exact. A price that is not a multiple of the
tick is a metadata error and is rejected.

**D4. Book as two sorted contiguous arrays, best level last.** Updates cluster at the touch, so the
shifted tail is short. Benchmarked against `std::map`; see benchmarks.

**D5. A specialised JSON scanner with simdjson as reference.** The grammar is fixed. The general parser
remains as the oracle in differential tests and as the benchmark baseline. The live feed adds a
speculative SIMD decoder (`md/bybit_simd.hpp`). It compares the constant bytes of a message 32 at a time,
and any deviation falls back to the strict scanner, so the two accept exactly the same messages.

**D6. Binary event log, not Parquet or a database, for replay.** The on-disk record equals the
in-memory message, so replay is a pointer walk over an mmap. Parquet's advantages (column pruning,
ad-hoc SQL) matter for analysis, which numpy and polars cover from the same files. Time-series databases,
Arrow Flight, Kafka: no consumer here needs them.

**D7. Conservative queue model instead of "fill when touched".** 100 ms snapshots do not reveal queue position. We
assume we join the back and that cancellations happen behind us. That biases fills, and therefore
PnL, downwards, which is the direction in which an error is affordable.

**D8. Aggressive orders meet the next book, never the last one seen.** The last known book is stale by the order's
own latency; filling against it is the classic way to manufacture profit in a simulator.

**D9. Linear models first; gradient boosting must earn its place.** A standardised linear model costs tens of
nanoseconds, is inspectable and degrades predictably. Trees are trained offline as a challenger on the same
splits. They are deployed only if they beat the linear model out of sample after costs.

**D10. Risk keeps its own books.** The risk engine derives positions from execution reports itself. If it shared the
order manager's state, one bug could corrupt both the action and its check.

**D11. No naked market orders.** An aggressive order carries its worst acceptable price.

**D12. Dependencies.** Trading path: simdjson (reference parser), OpenSSL. Tests: doctest. Dashboard: Python standard
library. No Boost, no web framework, no Grafana requirement: the dashboard also exports Prometheus
metrics, so an existing Grafana can consume them.

**D13. Not used, with reasons.** Kernel bypass (DPDK, ef_vi), hardware timestamps, PTP, NUMA placement and FPGA:
the venue is reached through a public TLS endpoint behind a CDN, the machine has one NUMA node and a
consumer NIC, and the network contributes over 99.9% of tick-to-trade time. io_uring: one socket with a
few hundred messages per second gains nothing over `poll` and `read`. Reinforcement learning: it needs a
market simulator whose queue and impact model we know to be approximate, so it would learn the
simulator's errors. Deep networks: no evidence yet that the linear model leaves capacity on the table.

## 5. Risk design

Independent gate, checked last, fail closed; full table in [contracts.md](contracts.md). Three rules matter most:

- Exposure is judged as if every outstanding order on the worse side fills.
- The system starts disarmed, and arms only against a complete account snapshot that matches its own state.
- The kill switch latches. Nothing automatic can clear it.
- Flatten on halt is optional (`risk.flatten_on_halt`, default off). When it is on, it uses reduce-only IOC
  orders within the slippage and size limits, and only once the cancel sweep has finished. A position the
  system cannot confirm (`PositionMismatch`) is never flattened.

Live trading is off at compile time, off in configuration, and additionally requires a capital-capped, expiring
authorization file tied to the exact configuration hash.

## 6. How a strategy earns the right to trade

1. Hypothesis and rejection criteria written down before the test ([hypotheses.md](hypotheses.md)).
2. Predictive value beyond simple baselines in purged walk-forward validation.
3. Net profit in the event-driven backtest with fees, latency and queueing.
4. Survives the locked final period, opened once, with a deflated Sharpe ratio that counts every variant tried.
5. Paper trading agrees with a replay of the same period.
6. Only then: restricted capital.

A strategy that stops at any step is documented as rejected.

## 7. Unresolved engineering risks

| Risk | Consequence | Mitigation |
|---|---|---|
| Queue position is unobservable in the data | Passive fill rate may be wrong in either direction | Conservative default, sensitivity sweep over the cancellation assumption, paper-versus-replay comparison |
| Book history is sampled at 100 ms | Sub-100 ms effects are invisible; results at 2 ms latency are extrapolations | Report by latency, treat fast scenarios as upper bounds |
| We do not see our own impact | Overstated capacity | Cap size relative to displayed depth, report participation |
| 20 days of data is one market regime | No claim generalises to other regimes | Say so in every report; keep recording |
| Laptop: no core isolation, frequency scaling | Tail latency is the scheduler's, not ours | Report p99.9 and maximum honestly, provide `scripts/tune_host.sh` |
| Venue API semantics change | Adapter breaks or misreads | Strict parser, unknown structure is a fault and not a skip |

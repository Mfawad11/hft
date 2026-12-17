# Module reference

One section per module. Why the system is shaped this way: [architecture.md](architecture.md). What the
types mean (time, units, order lifecycle, risk policy, simulator semantics, run directory files):
[contracts.md](contracts.md). The mathematics of features, regimes, models, strategies and the allocator:
[strategies.md](strategies.md). Running things: [operations.md](operations.md).

Paths are relative to the repository root. "Config" means the INI file read by `hft::Config`; a key
written `a.b` is key `b` in section `[a]`. "Required" means the program stops if the key is missing.
`backtest` and `paper` call `Config::check_all_used()` after construction, so a key nobody read is also
an error. The other programs take command-line options only.

## Threads at a glance

| Program | Thread | Runs |
|---|---|---|
| `backtest` | main | replay driver, simulator, engine, recorder |
| `paper` | main (engine thread) | replay driver in live mode, simulator, engine, journal appends |
| `paper` | feed | `net::BybitPublicFeed`: socket, decode, SPSC ring |
| `paper` | publisher | run files, `state.json`, polling for the `KILL` file |
| `paper` | log writer | `AsyncLog` background writer |
| `paper` | journal sync | `JournalWriter` background sync (mode `background`) |
| `record` | main + feed | feed thread decodes, main thread writes event logs |
| dashboard | HTTP worker threads | `ThreadingHTTPServer`, one lock per run |

---

## core (`include/hft/core/`)

Purpose: value types, the configuration reader, time sources and lock-free primitives shared by every
other module.

| Type / function | File | Role |
|---|---|---|
| `Nanos`, `Ticks` (int32), `Lots` (int64), `InstrId`, `OrderId`, `StrategyId`, `Side`, `sign`, `opposite` | `types.hpp` | basic units; `kMaxInstruments = kMaxStrategies = 8` |
| `DecimalScale::from_step` | `types.hpp` | exact decimal scale for a tick or lot size |
| `InstrumentSpec` (`make`, `price`, `qty`, `notional`) | `types.hpp` | symbol, tick, lot, `min_notional` |
| `Tif`, `FeeSchedule`, `OrderRequest`, `ExecType`, `VenueReason`, `ExecReport`, `AccountSnapshot`, `IExecListener`, `IOrderGateway` | `orders.hpp` | order-entry contract shared by execution, risk, simulator and venue adapters |
| `Config` (`load`, `parse`, `set`, `str`, `num`, `integer`, `flag`, `list`, `check_all_used`, `canonical`, `hash`) | `config.hpp` | strict INI reader; FNV-1a hash of the sorted dump identifies a run's configuration |
| `wall_now`, `mono_now`, `tsc_now`, `tsc_fenced`, `TscScale` | `clock.hpp` | clocks for drivers and benchmarks only |
| `LatencyHistogram` | `histogram.hpp` | log-linear histogram, 64 sub-buckets per power of two (relative error below 1/64), clamps at $2^{40}$ ns |
| `SpscRing<T>` | `spsc_ring.hpp` | bounded single-producer single-consumer ring with in-place construction |
| `AsyncLog`, `LogField`, `LogLevel` | `async_log.hpp` | JSONL log: producer copies a fixed record, a background thread formats and writes |

Inputs / outputs: configuration text in, typed values out; log records in, JSONL lines out.

Threading: `Config` is read during start-up. `SpscRing` has exactly one producer and one consumer thread.
`AsyncLog::log` may be called from one producer thread only; the writer thread is owned by the object.
Trading logic never reads a clock (`clock.hpp` comment).

Invariants and failure behaviour:

- `Config::parse` throws on an unterminated `[section`, a line without `=`, a key outside a section, and a
  duplicate key. `str` throws on a missing key. `num` throws on text that is not a finite number,
  `integer` on a non-integer or $\lvert v \rvert > 9 \times 10^{15}$, `flag` on anything but `true`/`false`.
  `check_all_used` throws listing every key that was never read.
- `DecimalScale::from_step` throws `invalid_argument` for a step $\le 0$ or one not representable with 10
  decimals.
- `SpscRing` throws `invalid_argument` unless the capacity is a power of two. `try_claim` returns
  `nullptr` when full; the caller decides (the public feed turns it into a gap).
- `AsyncLog` throws if the file cannot be opened. A full ring drops the record, counts it, and writes a
  `log_overflow` line with the count. Fields whose key contains `secret`, `key`, `token`, `passw`,
  `passphrase`, `signature`, `auth`, `credential` or `cookie` are written as `"[redacted]"`. Non-finite
  doubles are written as the strings `"nan"`, `"inf"`, `"-inf"`. More than 8 fields: the excess is counted
  in `fields_cut`.
- `IOrderGateway`: `false` guarantees the request was not transmitted; `true` guarantees nothing.

Config keys: none of its own.

Tests: `tests/cpp/test_core.cpp` (config, histogram, ring, types), `tests/cpp/test_async_log.cpp`.

---

## md (`include/hft/md/`)

Purpose: normalised market data messages, the L2 order book, the Bybit public stream parsers and the
binary event log used for replay.

| Type / function | File | Role |
|---|---|---|
| `MsgType` (Snapshot, Delta, Trade, Bbo, Disconnect), `MsgHeader` (32 bytes), `Level` (8 bytes), `MdMsg`, `kFlagAggressorSell`, `kFlagRpi` | `message.hpp` | one layout for memory and disk; up to 1024 levels per message; a trade is level 0 |
| `BookSide` (1024 levels), `L2Book::apply`, `BookStatus` | `book.hpp` | sorted contiguous arrays, best level last |
| `parse_bybit_fast`, `parse_bybit_simdjson`, `ParseStatus` (Ok, Ignored, Malformed, Overflow) | `bybit_parser.hpp` | `orderbook.N.SYM` and `publicTrade.SYM`; simdjson version is the reference for differential tests |
| `BybitDecoder` | `bybit_simd.hpp` | speculative SIMD decoder for book deltas; any deviation falls back to `parse_bybit_fast` |
| `LogFileHeader`, `EventLogWriter`, `EventLogReader` | `event_log.hpp` | 64-byte header + records; mmap reader |

Inputs / outputs: JSON text in, `MdMsg` out (through a sink callback); `MdMsg` in, book state out;
`MdMsg` to and from `.evt` files.

Threading: parsers and the decoder run on the feed thread (`paper`, `record`) or the main thread
(`convert`). `L2Book` is owned by the engine thread (and by `feature_dump`, `convert`, the simulator).

Invariants and failure behaviour:

- Parser: a price or size that is not a multiple of the tick or lot is `Malformed` (never rounded); values
  beyond `int32` ticks or `uint32` lots are `Overflow`; unknown topic or symbol, or no topic (acks, pongs),
  is `Ignored`; asks before bids, a missing `a` array, a timestamp of 0 or beyond year 2100 are
  `Malformed`. Callers treat `Malformed` as a feed fault.
- `L2Book::apply`: a delta before any snapshot returns `AwaitingSnapshot`; `seq <= last` returns
  `Duplicate` and changes nothing; any other non-consecutive `seq` returns `SequenceGap`; more than 1024
  levels returns `Overflow`; an empty side or `bid >= ask` returns `Crossed`. Every status other than `Ok`
  and `Duplicate` leaves the book invalid until the next Snapshot (or Bbo) message. Deleting an unknown
  level is legal.
- `EventLogWriter` writes `<path>.tmp` and renames on `finalise()`; destruction without `finalise` leaves
  only the `.tmp` file. Write, close and rename failures throw.
- `EventLogReader` throws on a file shorter than the header, bad magic, a truncated record, and a record
  count that differs from the header.

Config keys: none (the feed's `feed.depth` selects the topic; see net).

Tests: `tests/cpp/test_md.cpp` (book, parser, event log), `tests/cpp/test_simd_decoder.cpp`.

---

## signal (`include/hft/signal/`)

Purpose: the feature vector of each traded instrument, regime flags, and the linear model that turns
features into a prediction. Formulas: [strategies.md](strategies.md) sections 1 to 3.

| Type / function | File | Role |
|---|---|---|
| `HFT_FEATURES`, `F`, `kFeatureNames`, `kFeatureParity`, `FeatureVector` | `feature_ids.hpp` | the single definition of the 23 features; names are stable, order may change |
| `FeatureEngine` (`on_book`, `on_trade`, `on_leader_book`, `on_leader_trade`, `on_gap`, `on_leader_gap`, `snapshot`, `reset`), `FeatureConfig` | `feature_engine.hpp` | incremental, allocation-free feature state |
| `RegimeDetector` (`update`, `occupancy_seconds`, `variance_ratio`), `RegimeConfig`, `parse_regime_mask`, `regime_label`, `kRegimeFlagNames` | `regime.hpp` | independent flags with hysteresis |
| `LinearModel` (`load`, `parse`, `predict`) | `linear_model.hpp` | strict loader for `configs/models/*.model` |

Inputs / outputs: book updates and trades of the own instrument and the leader in; `FeatureVector`
(values, `exch_ns`, `valid`) out. `RegimeState` (flags, efficiency) out of the detector. Model: features
and side in, bps prediction plus clipped-input count out.

Threading: engine thread (`Engine::on_md`, `Engine::decide`); also `apps/feature_dump.cpp` single-threaded.

Invariants and failure behaviour:

- `snapshot()` never changes state, so sampling frequency cannot change later values.
- Bad market data is not an exception: it makes the vector invalid (`valid = false`), and any non-finite
  component also makes it invalid.
- `FeatureConfig::validate` throws on a non-finite beta, `rewarm_s < 10`, `warmup_s < rewarm_s`, or
  `long_gap_s < max(own_silence_s, leader_silence_s)`; the constructor throws if an instrument leads itself.
- `RegimeConfig::validate` throws on thresholds in the wrong order or out of range.
- `LinearModel::load` throws on any irregularity in the file (list in [strategies.md](strategies.md#3-linear-model-signallinear_modelhpp)).
  A NaN input gives a NaN prediction.

Config keys:

| Key | Default |
|---|---|
| `features.beta`, `features.beta_<SYMBOL>` | 1.0 |
| `features.warmup_s` / `rewarm_s` / `own_silence_s` / `leader_silence_s` / `long_gap_s` | 600 / 30 / 10 / 60 / 120 |
| `regime.high_vol_enter` / `high_vol_exit` | 2.0 / 1.5 |
| `regime.low_vol_enter` / `low_vol_exit` | 0.5 / 0.7 |
| `regime.trending_enter` / `trending_exit` | 1.4 / 1.2 |
| `regime.mean_reverting_enter` / `mean_reverting_exit` | 0.6 / 0.8 |
| `regime.illiquid_enter` / `illiquid_exit` | 0.4 / 0.6 |
| `regime.wide_spread_enter` / `wide_spread_exit` | 1.8 / 1.4 |
| `regime.shock_ratio` / `shock_hold_s` | 0.5 / 5 |
| `regime.abnormal_vol_ratio` / `abnormal_rate_ratio` / `abnormal_min_rate` / `abnormal_hold_s` | 5 / 15 / 20 / 30 |
| `regime.efficiency_smooth_s` | 300 |

Tests: `tests/cpp/test_features.cpp` (also includes `apps/feature_dump.cpp` and tests it),
`tests/cpp/test_strategy.cpp` (regime and model cases).

---

## strategy (`include/hft/strategy/`)

Purpose: decision functions from market context to desired orders, and the allocator that picks one
desired order per side per instrument. Formulas: [strategies.md](strategies.md) sections 4 to 8.

| Type / function | File | Role |
|---|---|---|
| `RegimeFlag`, `RegimeState`, `StrategyContext`, `QuoteIntent`, `Intent`, `IStrategy` | `strategy.hpp` | plug-in contract |
| `NaiveMaker`, `PassiveMaker`, `TakerBase`, `MomentumTaker`, `LatentValueTaker`, `make_strategy` | `strategies.hpp` | implementations and factory |
| `StrategyAllocator` (`combine`, `on_fill_markout`, `stats`, `suspended`), `AllocatorConfig` | `allocator.hpp` | winner-takes-the-side allocation, performance multiplier |

Inputs / outputs: `StrategyContext` (instrument, local time, spec, book, features, regime, fees, net
position, position limit) in; `Intent` out. Allocator: all intents in, one `Intent` out; per-fill net
markouts in.

Threading: engine thread, from `Engine::decide`.

Invariants and failure behaviour:

- Strategies own no orders and cannot reach the gateway or risk; their state is limited to hysteresis and
  round-trip bookkeeping.
- Constructors throw `runtime_error` on parameters out of range, a non-positive `order_notional`, an
  unknown regime flag name, a model whose target does not match, a missing model for `momentum_taker`, an
  unknown `type`, or more than 8 strategies.
- At run time a NaN edge declines to trade; nothing throws.
- Allocator: sizes are never added; the result is cut to the remaining position room; crossing winners
  are resolved by dropping the lower-ranked one. `AllocatorConfig::validate` throws on out-of-range values
  or a negative or non-finite multiplier.

Config keys: `strategies.active` (required, 1 to 8 instance names), `strategy.<instance>.*` and
`allocator.*`. Full tables with defaults: [strategies.md](strategies.md#4-strategy-framework-strategystrategyhpp-strategystrategieshpp)
(common), section 6.2 (`passive_maker`), 7.3 to 7.5 (takers), 8.2 (allocator).

Tests: `tests/cpp/test_strategy.cpp`.

---

## exec (`include/hft/exec/`)

Purpose: order lifecycle bookkeeping, turning desired orders into order traffic, PnL accounting, and the
write-ahead journal for crash recovery.

| Type / function | File | Role |
|---|---|---|
| `OrderManager` (`create`, `on_exec`, `mark_not_sent`, `mark_cancel_sent`, `mark_unknown`, `mark_all_unknown`, `reconcile`, `adopt`, `set_position`, `housekeeping`, `position`, `needs_account`), `Order`, `OrderState`, `ApplyResult`, `ReconcileResult`, `OmsConfig`, `kUnattributed` | `order_manager.hpp` | state machine of [contracts.md](contracts.md#order-lifecycle); fills de-duplicated by `exec_id` |
| `ExecutionEngine` (`reconcile`, `on_timer`, `cancel_all`, `on_gateway_state`, `counters`), `ExecConfig`, `ExecCounters`, `TokenBucket` | `execution_engine.hpp` | least order traffic that matches the intent; risk check before every order |
| `choose_execution`, `walk_impact_bps`, `ExecutionEstimate`, `ExecutionChoice` | `execution_engine.hpp` | post-versus-cross cost helpers; not called by the engine or any strategy, only by tests |
| `Ledger` (`on_exec`, `on_funding`, `adjust`, `portfolio_pnl`, `strategy_pnl`, `attribution_is_exact`), `PositionBook`, `Pnl`, `TripStats` | `ledger.hpp` | integer cash accounting by instrument and by strategy |
| `JournalWriter` (`append_order`, `append_exec`, `append_cancel`, `append_cancel_all`, `append_not_sent`, `append_funding`, `append_adjust`, `append_reconcile`, `sync`), `JournalOptions`, `SyncMode`, `recover`, `RecoveryReport`, `JournalError` | `journal.hpp` | 128-byte CRC-32C records in a preallocated mapped file |

Inputs / outputs: `Intent` + book in, `OrderRequest`/cancels out to `IRiskGate` and `IOrderGateway`;
`ExecReport` and `AccountSnapshot` in, order states, positions and PnL out; journal records to disk.

Threading: engine thread for everything. The journal's background sync runs on its own thread;
`JournalWriter::sync()` may be called from any thread.

Invariants and failure behaviour:

- `OrderManager::create` returns `nullptr` ("do not send") for id 0, a quantity $\le 0$, an unknown
  instrument, a reused id, or a full pool (finished orders are not evicted before `terminal_grace`).
- `on_exec`: unknown order returns `UnknownOrder` (a fill also marks the state suspect); a fill without
  `exec_id`, with the wrong side or instrument, or overfilling returns `Invalid` and marks suspect; a
  repeated `exec_id` returns `Duplicate`. A fill after `Cancelled` still counts. `needs_account()` is true
  while anything is Unknown, a fill gap exists, or the state is suspect.
- `reconcile` never edits its own position to remove a difference; it reports `position_mismatch`, and
  `mismatch_confirmed` once the same difference outlives `oms.mismatch_confirm_ms`. An incomplete or
  out-of-order snapshot is not applied.
- `ExecutionEngine::reconcile` does nothing while the gateway is disconnected. Intents with a price
  $\le 0$, PostOnly prices at or through the opposite touch, aggressive prices that cannot reach it, and
  orders below `min_notional` are dropped and counted. One order per side; an Unknown order counts as live;
  a new order may not reach an own opposite order. If journalling an order fails, it is not sent. If the
  gateway refuses it, it is marked not sent and its risk reservation released. Venue rejects start a
  per-side back-off that doubles up to `exec.backoff_max_ms`; `RateLimited` applies to all sides.
  Orders without an answer within `exec.ack_timeout_ms` / `exec.cancel_timeout_ms` become Unknown.
  `cancel_all` withholds new orders until the venue accepted the sweep and nothing is open.
- `Ledger`: PnL with a position and a NaN mark is NaN, never a number. `on_funding` books nothing and
  returns false when the charge is not finite. Strategy books add up to the net book exactly
  (`attribution_is_exact`).
- `JournalWriter`: `CreateNew` refuses an existing file; `append_*` return false when the journal is full
  or an earlier sync failed (a failed sync is final). `recover` requires fresh state and throws
  `JournalError` on a damaged header, an incompatible version, a record after a damaged one (a hole), an
  instrument index outside the configuration, or an unknown record type. Durability by mode is described
  in the header comment of `journal.hpp`.

Config keys:

| Key | Default |
|---|---|
| `oms.capacity` | 4096 (1 to $2^{24}$) |
| `oms.fill_memory` | 8192 (1 to $2^{24}$) |
| `oms.terminal_grace_ms` | 60000 |
| `oms.snapshot_margin_ms` | 1000 |
| `oms.mismatch_confirm_ms` | 1000 |
| `exec.keep_qty_fraction` | 0.5 ($[0, 1]$) |
| `exec.max_oversize` | 1.5 ($\ge 1$) |
| `exec.cancel_before_replace` | true |
| `exec.cancel_unacked` | false |
| `exec.min_requote_ms` | 50 |
| `exec.ioc_cooldown_ms` | 250 |
| `exec.max_msgs_per_sec` | 10 |
| `exec.burst` | 10 (must exceed `cancel_reserve`) |
| `exec.cancel_reserve` | 4 |
| `exec.reject_backoff_ms` | 250 |
| `exec.post_only_backoff_ms` | 50 |
| `exec.backoff_max_ms` | 10000 |
| `exec.ack_timeout_ms` | 2000 |
| `exec.cancel_timeout_ms` | 2000 |
| `exec.account_interval_ms` | 1000 |
| `journal.capacity_records` | 1048576 (1 to $2^{28}$) |
| `journal.sync` | `background` (`none`, `background`, `every_record`) |
| `journal.sync_interval_ms` | 100 |

The journal keys are read only by `paper`; `backtest` runs without a journal.

Tests: `tests/cpp/test_oms.cpp` (order manager, ledger), `tests/cpp/test_execution.cpp` (execution
engine, ledger, `choose_execution`, `walk_impact_bps`), `tests/cpp/test_journal.cpp`,
`tests/cpp/test_engine.cpp` (crash recovery end to end).

---

## risk (`include/hft/risk/`)

Purpose: the independent pre-trade gate and real-time monitor. Policy table:
[contracts.md](contracts.md#risk). Design: [architecture.md](architecture.md#5-risk-design).

| Type / function | File | Role |
|---|---|---|
| `RiskState`, `RiskReject`, `KillReason`, `IRiskGate` (`check_and_reserve`, `release`) | `risk_types.hpp` | vocabulary; execution depends only on `IRiskGate` |
| `RiskEngine` (`check_and_reserve`, `release`, `arm`, `rearm_after_halt`, `restore_baselines`, `kill`, `resume_strategy`, `on_book`, `on_volatility`, `on_connectivity`, `on_tick_to_order`, `on_funding`, `on_exec`, `on_timer`, `verify_positions`, `cancel_all_required`, `cancel_required`, `flatten_allowed`) | `risk_engine.hpp` | own positions, reservations and PnL from exec reports and market data |
| `RiskLimits` | `risk_engine.hpp` | every limit, all required |

Inputs / outputs: `OrderRequest` in, `RiskReject` out; books, volatility, connectivity, tick-to-order
latency, exec reports, funding and account snapshots in; state, kill reason and cancel requests out.

Threading: engine thread. A kill raised elsewhere must be handed to the engine thread (`paper` sets an
atomic flag from the publisher thread and calls `Engine::kill` on the engine thread).

Invariants and failure behaviour:

- Starts `Disarmed` and rejects everything (`NotArmed`) until `arm()` with a complete snapshot that is not
  older than a reported fill and whose positions have fresh marks.
- Check order (`RiskEngine::check`): Disarmed, Halted (unless flattening), malformed order (instrument,
  quantity, price, strategy id, non-increasing id, side, tif), connectivity, no mark, stale data, price
  band, order notional, slippage (non-PostOnly only). Orders that strictly reduce the position, even if
  every outstanding order on that side fills, skip the rest; others are checked for reduce-only state,
  spread, volatility, latency breaker, strategy suspension, position, gross exposure, leverage and
  strategy capital. Then open-order count and the order rate bucket. NaN comparisons reject.
- Halts (`Halted`, latched; cancel all): daily loss, drawdown, position mismatch, reject storm, internal
  error (for example a non-finite equity or funding amount), manual. `KillReason::StaleData`,
  `Connectivity` and `ModelInstability` exist in the enum but nothing raises them.
- Soft drawdown: `ReduceOnly` plus a cancel-all request; back to `Normal` once drawdown has stayed below
  the threshold for `breaker_cooldown_ms`. Per-strategy daily loss: that strategy is suspended until the
  next UTC day or `resume_strategy`.
- `RiskLimits::validate` throws `invalid_argument` unless every limit is finite and positive and the
  limits are consistent (for example `soft_drawdown < max_drawdown < 1`, order $\le$ position $\le$ gross,
  `max_slippage_bps <= price_band_bps`, `max_leverage > 1` only with `allow_leverage = true`).
- Cancels are never blocked.

Config keys (all required, no defaults in code):

| Key | Unit |
|---|---|
| `risk.max_order_notional`, `risk.max_position_notional`, `risk.max_gross_exposure`, `risk.strategy_max_notional` | USDT |
| `risk.max_leverage`, `risk.allow_leverage` | ratio, bool |
| `risk.max_daily_loss`, `risk.strategy_max_daily_loss` | USDT per UTC day |
| `risk.soft_drawdown`, `risk.max_drawdown` | fraction of peak equity |
| `risk.max_orders_per_s`, `risk.order_burst`, `risk.max_open_orders` | rate, count, count (1 to 256) |
| `risk.price_band_bps`, `risk.max_spread_bps`, `risk.max_slippage_bps` | bps |
| `risk.max_data_age_ms`, `risk.max_feed_delay_ms`, `risk.breaker_cooldown_ms`, `risk.inflight_grace_ms` | ms |
| `risk.max_vol_bps` | bps per $\sqrt{\text{s}}$ |
| `risk.max_tick_to_order_us`, `risk.latency_breaches` | µs, count |
| `risk.reject_storm_count`, `risk.reject_storm_window_s` | count (1 to 4096), s |
| `risk.flatten_on_halt` | bool |

Shipped values: `configs/risk_default.ini` (repeated in `configs/backtest.ini` and `configs/paper.ini`).

Tests: `tests/cpp/test_risk.cpp`, `tests/cpp/test_engine.cpp` (kill switch, mismatch, flatten).

---

## sim (`include/hft/sim/`)

Purpose: the simulated venue, the replay driver that orders all events in time, the run directory
writer, and a synthetic data generator for tests. Semantics: [contracts.md](contracts.md#simulated-exchange-semantics).

| Type / function | File | Role |
|---|---|---|
| `SimExchange` (`send`, `cancel`, `cancel_all`, `request_account`, `on_market`, `advance`, `deliver_next`, `peek_report`, `queue_ahead`, `venue_position`, `volume`), `SimConfig`, `sim::LatencyModel`, `sim::FaultConfig`, `sim::LinkSchedule`, `SimStats`, `SimVolume` | `sim_exchange.hpp` | queue-position matching, latency with lognormal jitter, fault injection |
| `ReplayDriver` (`run`, `step_live`, `poll_live`), `ReplayConfig`, `SymbolSource`, `parse_utc`, `load_funding` | `replay.hpp` | merges market data, venue and client events into one order; paper mode steps it with live messages |
| `RunRecorder` (`fill`, `equity`, `meta`, `summary`, `latency`, `config`, `flush`), `JsonWriter`, `write_file_atomic`, `RunMeta`, `RunSummary` | `recorder.hpp` | writes `runs/<id>/` as in [contracts.md](contracts.md#run-directory-runsrun_id) |
| `write_synthetic`, `SyntheticConfig` | `synthetic.hpp` | invented event logs for tests; not for judging strategies |

Inputs / outputs: event logs and funding files in; market data, exec reports, account snapshots and timer
calls out to the engine; orders in from the engine; run files out.

Threading: single thread, the driver's (main thread in `backtest`, engine thread in `paper`).

Invariants and failure behaviour:

- Exchange side runs in matching-engine time, client side in local time; each direction is FIFO, jitter
  never reorders it. The venue is never advanced beyond the client's present.
- `SimConfig::validate` throws on probabilities outside $[0, 1]$, random disconnects without a positive
  mean length, both random and explicit disconnects, unsorted or overlapping windows, non-finite fees, and
  unknown `fees.<SYM>.<field>` keys. `SimExchange` throws on a fee override for an unknown symbol.
- `LatencyModel::from_config` requires `<prefix>_latency_us`: a forgotten latency must not become zero.
- `ReplayDriver::run` throws on log files out of order or overlapping by more than 5 s, a log for another
  instrument, no market data in the interval, an opening book larger than one message, and a bad funding
  line. `parse_utc` throws on anything but `YYYY-MM-DD` or `YYYY-MM-DDTHH:MM:SS`.
- `RunRecorder` refuses a directory that already has `fills.csv` unless told to overwrite, strategy names
  that are not CSV safe, equity rows with the wrong number of strategies, and unknown modes. Write
  failures throw. JSON writes non-finite numbers as `null`.

Config keys:

| Key | Default |
|---|---|
| `sim.order_latency_us`, `sim.ack_latency_us` | required |
| `sim.order_jitter_us`, `sim.ack_jitter_us` | 0 (median of the lognormal jitter; 0 disables) |
| `sim.order_jitter_sigma`, `sim.ack_jitter_sigma` | 0 ($[0, 3]$) |
| `sim.cancel_ahead_frac` | 0.0 ($[0, 1]$) |
| `sim.cap_through_fills` | false |
| `sim.seed` | 1 (also read by `ReplayConfig`) |
| `fees.maker_bps`, `fees.taker_bps` | required |
| `fees.<SYMBOL>.maker_bps`, `fees.<SYMBOL>.taker_bps` | the default schedule |
| `sim.fault.drop_report_prob`, `duplicate_report_prob`, `reject_prob` | 0.0 |
| `sim.fault.disconnects_per_day`, `sim.fault.disconnect_mean_ms` | 0.0, 0.0 |
| `sim.fault.disconnect_windows` | none (`start_ns:end_ns, ...`) |
| `sim.fault.backfill_on_reconnect` | true |
| `replay.book_latency_us`, `replay.trade_latency_us` | required |
| `replay.book_jitter_us`, `replay.book_jitter_sigma`, `replay.trade_jitter_us`, `replay.trade_jitter_sigma` | 0 |
| `replay.timer_interval_ms` | 100 (0 disables the timer; integer) |
| `replay.drain_ms` | 2000 |
| `replay.live_settle_ms` | 250 |
| `replay.start`, `replay.end` | none (UTC date or date-time) |

Tests: `tests/cpp/test_sim.cpp`, `tests/cpp/test_replay.cpp` (replay, recorder), `tests/cpp/test_engine.cpp`
(synthetic data, end-to-end determinism).

---

## engine (`include/hft/engine/`)

Purpose: the single-threaded trading engine that backtest, paper and live share, plus helpers for the
programs that run it.

| Type / function | File | Role |
|---|---|---|
| `ITradingEngine` (`on_md`, `on_funding`, `on_timer`, plus `IExecListener`) | `interfaces.hpp` | what a driver needs |
| `Engine` (`on_md`, `on_exec`, `on_account`, `on_gateway_state`, `on_feed_state`, `on_funding`, `on_timer`, `kill`, `report_tick_to_order`, `attach_journal`, `recover_from`, `enable_timing`, views), `EngineConfig`, `EngineFill`, `EquitySample`, `IEngineObserver` | `engine.hpp` | book, features, regime, strategies, allocator, execution, risk, in that order |
| `Stage`, `kStageNames`, `LatencySample`, `StageHistograms` | `latency.hpp` | per-message stage timing |
| `StateSnapshot` (`fill`), `FillRecord`, `FeedView`, `state_json` | `state.hpp` | the `state.json` of [contracts.md](contracts.md#statejson-live-dashboard-feed-rewritten-atomically-about-twice-a-second) |
| `utc_string`, `date_range`, `to_ini`, `turnover`, `summarise` | `run_info.hpp` | dates, effective configuration, run summary |

Inputs / outputs: market data, exec reports, account snapshots, link states, funding and timer calls in
(all with local time passed in); orders and cancels out through `IOrderGateway`; fills, equity samples
and alerts out through `IEngineObserver`.

Threading: one thread; no clock, locks or I/O inside, except journal appends (a memory copy).

Invariants and failure behaviour:

- Strategies are evaluated only with a valid book no older than `engine.max_data_age_s`, a valid feature
  vector, and risk state Normal or ReduceOnly (`engine.hpp:375`, `engine.hpp:382`).
- An invalid book withdraws that instrument's orders at once; a book older than `max_data_age_s` is
  withdrawn on the timer. Duplicate book messages are counted and ignored. Leader book messages are
  ignored unless `engine.leader_quotes = true`.
- Trading stays disarmed until a complete account snapshot reconciles without a mismatch. A position
  inherited at start-up is adopted at the current mid, attributed to nobody, only once a valid book exists.
- A failed journal write of an exec report halts with `InternalError`. A confirmed position mismatch halts
  with `PositionMismatch`.
- Account snapshots are requested every second while disarmed, every `engine.account_poll_s` otherwise.
- After a halt with `risk.flatten_on_halt = true`, the timer sends reduce-only IOC slices once the cancel
  sweep is complete; the slice goes to the strategy holding most of the position (strategy 0 if none).
- `EngineConfig::from_config` throws on no traded symbols or more than 8 instruments, a leader that is
  also traded, 0 or more than 8 strategies, and non-positive capital, position limit or intervals.

Config keys:

| Key | Default |
|---|---|
| `engine.symbols` | required, comma list |
| `engine.leader` | none |
| `engine.capital` | required, USDT |
| `engine.max_position_notional` | required, USDT per instrument (strategies' target; risk has its own) |
| `engine.equity_interval_s` | 60 |
| `engine.markout_horizon_s` | 10 |
| `engine.max_data_age_s` | 2 |
| `engine.account_poll_s` | 30 |
| `engine.leader_quotes` | false |
| `engine.keep_feature_history` | false (research only) |
| `engine.fill_feature_lag_ms` | 0 |
| `instrument.<SYMBOL>.tick`, `.lot` | required |
| `instrument.<SYMBOL>.min_notional` | 5.0 |
| `fees.<SYMBOL>.maker_bps`, `.taker_bps` | `fees.maker_bps`, `fees.taker_bps` (required) |
| `strategies.active` | required |

Tests: `tests/cpp/test_engine.cpp` (determinism, leader quotes, kill switch, mismatch, stale data, lost
and duplicated reports, crash recovery, unreported fills). `state.hpp` and `run_info.hpp` have no direct
C++ test; `tests/python/test_dashboard.py` reads the files of a real backtest run.

---

## net (`include/hft/net/`)

Purpose: venue I/O: TLS streams, HTTP and WebSocket clients, the Bybit public feed, REST calls, order
entry, credentials and the gate that guards production order entry. Venue details:
[venue_bybit.md](venue_bybit.md). Security posture: [security.md](security.md).

| Type / function | File | Role |
|---|---|---|
| `Stream`, `Url`, `NetError`, `client_context` | `stream.hpp` | non-blocking TCP with TLS 1.2+, chain and host name always verified, SNI |
| `HttpClient`, `HttpResponseParser`, `HttpResponse` | `http_client.hpp` | HTTP/1.1 keep-alive for REST |
| `WsClient`, `WsOptions`, `WsMessage` | `ws_client.hpp` | WebSocket client |
| `ws_encode_client_frame`, `ws_mask_copy`, `WsDecoder` | `ws_codec.hpp` | RFC 6455 framing without I/O |
| `BybitPublicFeed`, `PublicFeedConfig`, `FeedStats` | `bybit_public_feed.hpp` | one connection, one thread, decodes into an SPSC ring |
| `BybitRest` (`measure_clock_offset`, `instrument`, signed calls), `VenueError` | `bybit_rest.hpp` | clock sync, instrument metadata, reconciliation endpoints |
| `ClockOffset` | `clock_offset.hpp` | keeps the sample with the smallest round trip; error bound = round trip / 2 |
| `BybitOrderGateway`, `OrderGatewayConfig`, `GatewayStats` | `bybit_order_gateway.hpp` | order entry behind `IOrderGateway` |
| `build_create`, `build_cancel`, `build_auth`, `BybitPrivateCodec`, `format_units`, `parse_units` | `bybit_codec.hpp` | message formats without I/O |
| `Credentials`, `find_setting` | `credentials.hpp` | API key from a 0600 file or environment |
| `SecretString`, `hmac_sha256_hex`, `random_bytes`, `ws_accept_key` | `crypto.hpp` | OpenSSL wrappers; secrets wipe themselves |
| `LiveGate`, `OrderEntryEndpoints`, `GateDecision`, `GateError` | `live_gate.hpp` | the only way to obtain mainnet endpoints |
| `Backoff`, `sleep_unless_stopped` | `backoff.hpp` | reconnect delay with jitter |

Inputs / outputs: sockets in and out; `MdMsg` into the ring (feed); `ExecReport`, `AccountSnapshot` and
link states out through `BybitOrderGateway::poll` (order entry).

Threading: `BybitPublicFeed` owns its feed thread. `BybitOrderGateway` owns an I/O thread (both sockets,
reconnects) and a REST thread (cancel-all, account queries); `send` and `cancel` write from the engine
thread, results return through SPSC rings and are delivered on the engine thread by `poll()`.
`BybitRest` is used from the main thread at start-up in `paper`.

Invariants and failure behaviour:

- Plain-text connections are refused unless the resolved address is loopback. There is no switch to turn
  certificate verification off.
- Public feed: a sequence gap, full ring, lost connection or malformed message puts a `Disconnect`
  message for the instrument into the ring first, then only trades until a fresh snapshot. A malformed or
  out-of-range message throws `NetError` inside the feed thread and the session restarts. A refused
  subscription throws. Every drop is counted.
- Order gateway: after a reconnect it backfills missed executions before reporting itself connected, so
  fills may arrive twice (same `exec_id`).
- `LiveGate::evaluate` refuses, with one error code per missing condition, unless the binary was built
  with `HFT_ENABLE_LIVE`, `mode.trading = live`, a valid owner-only authorization file names the exact
  configuration hash, a capital cap and an expiry at most 7 days ahead, and `HFT_LIVE_CONFIRM` holds the
  confirmation phrase. A confirmation phrase with a non-live mode is also refused.
- `Credentials::from_file` requires mode 0600 or stricter, our ownership and no symlink;
  `from_environment` reads `HFT_BYBIT_API_KEY` and `HFT_BYBIT_API_SECRET` and unsets them.
- No program in `apps/` constructs `BybitOrderGateway`; it is exercised by tests only.

Config keys:

| Key | Default |
|---|---|
| `feed.url` | `wss://stream.bybit.com/v5/public/linear` |
| `feed.depth` | 50 (1, 50, 200 or 1000) |
| `feed.heartbeat_ms` / `silence_probe_ms` / `silence_dead_ms` | 20000 / 3000 / 8000 |
| `feed.snapshot_timeout_ms` | 5000 |
| `feed.backoff_min_ms` / `backoff_max_ms` | 250 / 30000 |
| `feed.stable_after_ms` | 30000 |
| `feed.cpu` | -1 (no pinning) |
| `feed.spin` | false |
| `venue.order_window_ms` / `cancel_window_ms` | 1000 / 5000 |
| `venue.heartbeat_ms` / `silence_probe_ms` / `silence_dead_ms` | 20000 / 5000 / 10000 |
| `venue.connect_timeout_ms` / `write_timeout_ms` / `rest_timeout_ms` | 5000 / 50 / 3000 |
| `venue.backoff_min_ms` / `backoff_max_ms` | 250 / 15000 |
| `venue.settle_coin` | `USDT` |
| `mode.trading` | `paper` (for `LiveGate`; `paper`, `testnet`, `live`) |
| `live.max_capital_usdt` | 0.0 |
| `live.authorization_file` | empty |

`venue.*` is read only by `OrderGatewayConfig::from`, which no program calls.

Tests: `tests/cpp/test_net.cpp` (framing, crypto vectors, URLs, TLS, HTTP, clock offset, back-off,
credentials, live gate, WebSocket, public feed), `tests/cpp/test_bybit_gateway.cpp`; both run against
`tests/python/mock_venue.py` through `tests/cpp/mock_venue_process.hpp`.

---

## apps (`apps/`)

Purpose: the programs. Each is a thin driver around the modules above.

| Program | File | Inputs | Outputs | Threads |
|---|---|---|---|---|
| `backtest` | `backtest.cpp` | `--config`, `--run-dir`, `--set k=v`, `--overwrite`; event logs `<data.dir>/<SYMBOL>_<date>.evt`, funding `<data.funding_dir>/funding_<SYMBOL>.csv` | run directory, one JSON summary line on stdout | main |
| `paper` | `paper.cpp` | `--config`, `--run-dir`, `--duration-s`, `--set`; live public feed; REST for metadata and clock offset | run directory incl. `journal.bin`, `events.jsonl`, `state.json`; JSON line on stdout | engine, feed, publisher, log writer, journal sync |
| `record` | `record.cpp` | `--out`, `--seconds` (120), `--symbols` (`ADAUSDT,DOGEUSDT,BTCUSDT`), `--depth` (50), `--url`, `--rest`, `--raw` | one event log per symbol, optional `raw.jsonl`, feed quality report | main, feed |
| `convert` | `convert.cpp` | order book JSON lines on stdin, trades CSV; `--bbo-only`, `--trades-only`; or `--extract-trades in out` | one `.evt` file, JSON summary | main |
| `feature_dump` | `feature_dump.cpp` | `--symbol`, `--leader`, `--beta`, `--out`, `--grid-ms` (1000), `--feed-latency-ms` (0), `--warmup-s` (600), `--leader-shift-s` (0), event logs | binary feature rows plus `<out>.json` sidecar | main |

Failure behaviour:

- `backtest` refuses `mode.trading` other than `backtest`, a missing funding file for a traded symbol
  ("costs would be understated"), and `data.to` before `data.from`. Exit 1 on any exception, 2 on bad usage.
- `paper` refuses `mode.trading` other than `paper` (it contains no order-entry code) and a tick or lot size
  that differs from the venue's current values. SIGINT/SIGTERM kill the engine (cancel everything), drain
  for up to 5 s, then exit; exit code 3 if orders are left open. A `KILL` file in the run directory latches
  the kill switch and keeps the process running.
- `feature_dump` refuses a non-positive grid, negative latency, unknown options, missing logs for a symbol,
  and tick or lot sizes that change between files. Rows are written to a `.tmp` file and renamed at the end.
- `convert` counts malformed lines, book faults and clamped timestamps (timestamps that step back are
  raised to the previous one) and reports them.

Config keys read directly by apps:

| Key | Default | Program |
|---|---|---|
| `mode.trading` | `backtest` (backtest), required (paper) | both |
| `data.dir` | `data/events` | backtest |
| `data.funding_dir` | `data` | backtest |
| `data.from`, `data.to` | required | backtest |
| `paper.spin` | false | paper |
| `paper.cpu` | -1 | paper |
| `paper.state_interval_ms` | 500 | paper |
| `feed.rest_url` | `https://api.bybit.com` | paper |

Both `backtest` and `paper` also read every key of engine, exec, oms, risk, sim, replay, features, regime,
strategy and allocator; `paper` adds `feed.*` and `journal.*`. Shipped files: `configs/backtest.ini`,
`configs/paper.ini`, `configs/risk_default.ini`, `configs/experiments/h2_policy.ini`.

Tests: `tests/cpp/test_features.cpp` includes `apps/feature_dump.cpp` and tests its causality;
`tests/python/test_dashboard.py` runs a real backtest. The other programs have no direct test.

---

## dashboard (`dashboard/`)

Purpose: a read-only operator console and Prometheus exporter in a separate process, standard library
only. It reads run directories; the one thing it can write is a `KILL` file.

| Item | File | Role |
|---|---|---|
| `Dashboard`, `Handler`, `Settings`, `main` | `server.py` | HTTP server: `GET /`, `/api/state`, `/api/equity`, `/api/runs`, `/metrics`, `/healthz`; `POST /api/kill` |
| `RunStore`, `RunData` (`refresh`, `quant`, `request_kill`, `kill_status`), `CsvTail`, `EquityLog`, `FillsLog`, `load_json` | `rundata.py` | incremental reading of run files into bounded summaries |
| `ratios`, `tail_risk`, `histogram`, `annualisation`, `sharpe_std_error` | `quant.py` | risk-adjusted statistics, same definitions as `research/metrics.py` |
| `render`, `Exposition` | `exporter.py` | Prometheus text format 0.0.4 |
| `generate`, `follow`, scenarios `normal`, `stress`, `halted`, `young` | `make_fixture.py` | invented run directories marked mode `fixture`; not trading results |
| page | `index.html` | the browser UI |

Inputs / outputs: `meta.json`, `config.ini`, `fills.csv`, `equity.csv`, `summary.json`, `latency.json`,
`state.json` in; JSON, HTML and Prometheus text out; `KILL` file out on an authorised kill request.

Threading: `ThreadingHTTPServer`, one handler thread per request; each run has a lock.

Invariants and failure behaviour:

- Anything absent, unparseable or inconsistent becomes `None` plus a reason, never a guessed number. A
  statistic without enough data is null with its reason.
- Stale state (older than `--stale-after`): only age, freshness and kill-request series are exported.
- Startup refuses (exit 2) a non-loopback `--host` without `HFT_DASHBOARD_TOKEN`, tokens shorter than 24
  characters, and equal view and kill tokens.
- Host header must be an IP literal, `localhost` or an `--allow-host` name.
- `POST /api/kill`: 403 unless `HFT_DASHBOARD_KILL_TOKEN` is set; requires the token in `X-Kill-Token`, a
  matching `Origin`, `Sec-Fetch-Site` same-origin, JSON content of at most 4096 bytes, an existing run; a
  backtest run returns 409. The `KILL` file is created with a hard link, so an existing one is not
  replaced. Failed attempts are logged, never rate limited.

Configuration (no INI keys):

| Option / variable | Default |
|---|---|
| `--runs` | `runs` |
| `--run` | none (most relevant run is picked) |
| `--host` / `--port` | `127.0.0.1` / 8787 |
| `--stale-after` | 5.0 s |
| `--risk-free` | 0.0 |
| `--allow-host` | none (repeatable) |
| `HFT_DASHBOARD_TOKEN` | unset (view token; required off loopback) |
| `HFT_DASHBOARD_KILL_TOKEN` | unset (kill request disabled) |

Tests: `tests/python/test_dashboard.py` (fixture mode, stale state, young run, host header, view token,
non-loopback refusal, kill request rules, a real backtest's output).

---

## research (`research/`)

Python analysis on the files the C++ programs write. Unusable input raises `ValueError` throughout.
Formulas and choices of the metrics: [metrics.md](metrics.md). The test protocol:
[hypotheses.md](hypotheses.md). None of these modules reads the INI configuration.

### research/data.py

Purpose: readers for event logs, feature dumps and run directories.

- `EventLog(path)`: `trades()`, `bbo()`; memory-mapped, processed in windows. Raises on bad size, bad
  magic, truncated records, a record count that differs from the header, and logs that mix full-depth and
  top-of-book messages.
- `market_summary(path, cache_dir=data/cache)` -> `MarketSummary`; raises if there is no market data.
- `as_of(ts, values, query)`: last value at or before each query time.
- `read_features(path)` -> `FeatureDump` (`column(name)`): reads `feature_dump` output and its sidecar;
  raises on inconsistent sidecars or sizes.
- `load_run(path)` -> `Run`: reads `equity.csv`, `fills.csv` and JSON files; raises on missing columns,
  empty equity, non-increasing timestamps, unknown sides.
- Constants `SECOND_NS`, `MINUTE_NS`, `HOUR_NS`, `DAY_NS`, `FILL_SCHEMA`, `EQUITY_COLUMNS`.

Tests: `tests/python/test_report.py` (book reader against sequential replay, damaged logs, market summary,
feature reader), `tests/python/test_metrics.py` (constants and schemas).

### research/metrics.py

Purpose: performance metrics of a run at portfolio and strategy level, net of fees and funding; returns
on fixed initial capital.

- `Metric` (`value`, `unit`, `note`; `Metric.refuse(reason)` gives `None` with a reason).
- `bar_pnl`, `lo_eta`, `annualisation`, `drawdown`, `var_es`, `build_ledger`, `run_tracks` -> `Track`,
  `sharpe_metrics`, `compute_metrics`, `metric_intervals` (bootstrap), `markouts`, `markout_curve`,
  `participation`.
- Thresholds before a figure is reported: `MIN_DAYS_TO_ANNUALISE = 5`, `MIN_DAILY_RETURNS = 10`,
  `MIN_ACTIVE_BARS = 30`, `MIN_TAIL_OBS = 5`, `FULL_DAY = 0.95`. Returns are sampled per minute, tail
  risk per hour; a year is 365 days.

Tests: `tests/python/test_metrics.py`, `tests/python/test_report.py`.

### research/stats.py

Purpose: inference for dependent, heavy-tailed series. Sharpe ratios are per observation here.

- `newey_west_tstat`, `long_run_variance`, `nw_lags`, `autocov`.
- `sharpe_ratio`, `sharpe_se`, `probabilistic_sharpe`, `expected_max_sharpe`, `deflated_sharpe`,
  `min_track_record_length`.
- `optimal_block_length`, `stationary_bootstrap_indices`, `bootstrap_ci`, `bootstrap_mean_ci`,
  `bootstrap_sharpe_ci`.
- `diebold_mariano`, `benjamini_hochberg`, `holm`, `spa_test`.
- Raises on fewer observations than needed, NaN or infinity, zero variance, identical losses,
  p-values outside $[0, 1]$, constant non-zero candidate performance. Every random procedure takes a seed.

Tests: `tests/python/test_stats.py`.

### research/validation.py

Purpose: walk-forward splits without label overlap, a guarded final test period, and a leakage check.

- `walk_forward(ts_ns, horizon_ns, train_days, test_days=1, embargo_ns=0, mode="expanding", end_ns=None)`
  yields `Fold`s; training rows are kept only if their label ends at least `embargo_ns` before the test
  block. Raises on empty or unsorted times, non-positive horizon, negative embargo, unknown mode.
- `LockedTestSet(start_ns, end_ns, name="final", log=results/test_set_access.jsonl)`: `open(reason)` and
  `select(ts, reason)` append an access record (a reason is required) and warn on any access after the
  first; `development_mask` gives rows whose labels end before the locked period.
- `leakage_check(score, y, method="shift"|"shuffle", ...)` reruns a pipeline on uninformative labels.

Tests: `tests/python/test_validation.py`.

### research/report.py

Purpose: evaluation report for one run directory:
`python -m research.report runs/<id> --trials N [--out results/<id>]`.

- `evaluate(run, n_trials, ...)` -> `Evaluation`; `judge(...)` applies `Criteria`; `write_report(ev, out)`
  writes `report.md`, charts and `metrics.json`.
- `Criteria` defaults: `level = 0.95`, `min_dsr = 0.95`, `min_trades = 400`, `max_participation = 0.05`.
- Verdict: REJECT if the run's own numbers disagree, if it lost money, or if participation exceeds the cap;
  ACCEPT only if every criterion passes (which needs `--trials`); otherwise INCONCLUSIVE.
- CLI: `--trials`, `--trial-sharpes`, `--out`, `--min-trades`, `--max-participation`, `--rf`, `--boot`
  (2000), `--seed` (0).

Tests: `tests/python/test_report.py`.

### research/experiments/

Purpose: the pre-registered experiments of [hypotheses.md](hypotheses.md). Fixed split: training
2026-11-25 to 2026-12-04, validation 2026-12-05 to 2026-12-08, test 2026-12-09 to 2026-12-14
(`common.py`).

| File | Role |
|---|---|
| `common.py` | split, labels, ridge fit and penalty choice by walk-forward, Clark-West nested test, `write_model` (writes `configs/models/*.model`), `delta_min` |
| `prepare.py` | feature dumps, placebo dumps (leader shifted by 3600 s) and probe runs per period; calls the binaries in `build-main/` |
| `forecast.py` | H1 and H3a on returns: `fit` (training only), `evaluate valid`, placebo |
| `fills.py` | H3b and the fill models of H2 on simulated probe fills; exports `ada_mf_fill_markout`, `ada_mu_fill_markout`, `ada_imbalance_filter` models |
| `policies.py` | H2 as separate `passive_maker` backtests (`configs/experiments/h2_policy.ini`); thresholds matched by fill count on validation |
| `pretest.py` | Dayri-Rosenbaum implicit spread $\eta = N_c / (2 N_a)$ on training days |
| `final.py` | the one opening of the final test period through `LockedTestSet`, then verdicts |

Outputs go to `results/*.json`, `data/features/` and `runs/`. Tests: none.

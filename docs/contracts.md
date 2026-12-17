# Module contracts

The headers define the types; this page defines what they mean. If code and this page disagree, that
is a bug in one of them.

## Time
- Nothing in the trading path reads a clock. `now` is **local time**, passed in by the driver.
- `exch_ns` is matching-engine time. Features decay in exchange time; staleness is judged in local time.
- Historical local receive time = venue publish time (`pub_ns`) + configured feed latency. Trades have
  no publish time in the archive, so theirs = execution time + feed latency. Consequence: a trade
  reaches the strategy *before* the 100 ms book update that already reflects it, as on the real feed.

## Units
Prices are integer ticks, quantities integer lots, money is `double` in quote currency (USDT), rates and
edges are basis points of notional, times are `int64` nanoseconds.

## Order lifecycle
`PendingNew -> Live -> (PendingCancel) -> Filled | Cancelled`, or `PendingNew -> Rejected`. Any pending
state without a venue answer within the timeout becomes `Unknown`. An `Unknown` order keeps its full
reserved exposure until an `AccountSnapshot` (complete = true) or a late report resolves it.
Reports may be duplicated or reordered: fills are de-duplicated by `exec_id`, and a fill arriving after
`Cancelled` still counts, because the position is real.

## Risk
`check_and_reserve` is the last call before `send`, for every order, with no bypass. `RiskEngine` keeps
its own position and open-order table from exec reports; it never reads the order manager's. Missing
marks, stale books, disarmed state and non-finite numbers all reject. Cancels are never blocked by risk.

| Condition | Effect | Clears |
|---|---|---|
| Daily loss, drawdown, position mismatch, reject storm, internal error, manual | `Halted`, cancel all | operator re-arm after reconciliation |
| Soft drawdown threshold | `ReduceOnly` | when drawdown recovers below it |
| Stale data, connectivity, volatility, latency | breaker rejects new risk | condition gone for the cool-down |
| Strategy loss limit | that strategy suspended | next UTC day or operator |

With `risk.flatten_on_halt = true`, a halt (other than `PositionMismatch`) is followed by reduce-only IOC
slices once every cancel has been confirmed. Each slice is priced at the touch plus or minus
min(`max_slippage_bps`, `price_band_bps`) and sized at most `max_order_notional`. The risk check still
applies to every slice.

## Simulated exchange semantics
- Market events are processed in exchange time. On equal timestamps: trades, then book updates, then order
  arrivals.
- A passive order joining a displayed level queues behind its whole displayed size. Prints at that price
  by the opposite aggressor consume the queue ahead first, then fill us. Displayed size falling below
  our queue-ahead estimate caps the estimate. By default cancellations are assumed to come from *behind*
  us (conservative); `sim.cancel_ahead_frac` moves that assumption for sensitivity tests.
- A print strictly through our price, or an opposite best quote at or through it, fills the remainder at
  our price.
- RPI prints never consume our queue: they execute against hidden retail-only orders.
- Aggressive orders execute against the first book update at or after arrival (never against the last
  known book, which the order's own latency has made stale), walking displayed depth down to the limit.
- Link outages (`sim.fault.*`): with `backfill_on_reconnect = true` (default), fills that fell inside an
  outage are delivered just before the link is reported up again, as the real venue's private stream
  does on reconnect. With `false` they are lost, which must end in `PositionMismatch`.
- Our orders do not move the market. That is tolerable only while our size is small relative to
  displayed depth, so every report must state our participation rate.

## Replay input
Daily archive files of one symbol must be given in time order. The venue's daily files overlap by a few
seconds at midnight: the tail of a file beyond the next file's first timestamp is skipped, up to 5 s.
A larger overlap, or files out of order, is an error.

## Configuration files
INI sections with `key = value`. A missing required key, a non-number where a number is expected, a
duplicate key in one file, or a key that no component reads stops the program. `--set section.key=value`
overrides any key and is recorded in the run's `config.ini`. A file may begin with `include = OTHER.ini`,
with the path relative to the file. The other file's keys load first, and the including file's keys
replace them. Inherited keys that a program does not read are tolerated; keys written in the including
file are not. The configuration hash covers the resolved keys, not the files.

## Run directory (`runs/<run_id>/`)
| File | Content |
|---|---|
| `meta.json` | `run_id, mode (backtest/paper/live), config_hash, symbols, start_ns, end_ns, seed, fees, latency, data_files, build` |
| `config.ini` | exact configuration used |
| `fills.csv` | `recv_ns,exch_ns,symbol,side,px,qty,notional,fee,maker,strategy,order_id,exec_id,mid,position_after` (px in price units, qty in base units, position_after signed base units, side Buy/Sell, maker 0/1, mid at recv time) |
| `equity.csv` | `ts_ns,equity,realized,unrealized,fees,funding,gross_exposure,net_exposure,drawdown,open_orders` then one `pnl_<strategy>` column per strategy; fixed sampling interval. `equity` = initial capital + net PnL. `realized` excludes fees and funding; `fees` and `funding` are positive when paid |
| `summary.json` | engine counters: orders, acks, rejects, cancels, fills, risk rejects by reason, feed faults, regime occupancy |
| `latency.json` | `{stage: {count, mean, p50, p90, p99, p999, max}}` in ns |

## `state.json` (live dashboard feed, rewritten atomically about twice a second)
```json
{
  "schema": 1, "mode": "paper", "run_id": "...", "ts_ns": 0, "started_ns": 0, "config_hash": "...",
  "trading": {"capital": 0, "equity": 0, "realized": 0, "unrealized": 0, "fees": 0, "funding": 0,
    "fills": 0, "win_rate": null, "profit_factor": null,
    "positions": [{"symbol": "", "qty": 0, "avg_px": 0, "mark": 0, "notional": 0, "unrealized": 0}],
    "orders": [{"id": 0, "symbol": "", "side": "Buy", "px": 0, "qty": 0, "filled": 0, "state": "Live", "strategy": "", "age_ms": 0}],
    "recent_fills": [{"ts_ns": 0, "symbol": "", "side": "Buy", "px": 0, "qty": 0, "fee": 0, "maker": true, "strategy": ""}]},
  "strategies": [{"name": "", "pnl": 0, "fills": 0, "enabled": true, "suspended_reason": null}],
  "risk": {"state": "Normal", "kill_reason": "None",
    "limits": [{"name": "gross_exposure", "value": 0, "limit": 0, "unit": "USDT"}],
    "breakers": [{"name": "stale_data", "tripped": false}],
    "rejects": {"MaxPosition": 0}},
  "latency": {"parse": {"count": 0, "mean": 0, "p50": 0, "p90": 0, "p99": 0, "p999": 0, "max": 0}},
  "market": [{"symbol": "", "bid": 0, "ask": 0, "spread_bps": 0, "regime": "Normal", "book_valid": true, "age_ms": 0}],
  "feed": {"connected": true, "reconnects": 0, "gaps": 0, "messages": 0, "clock_offset_ms": 0}
}
```
Latency stages: `feed` (exchange time to local receive; includes clock error), `parse`, `queue` (ring wait),
`book`, `features`, `decide` (regime, strategies, allocator), `risk`, `submit` (order construction and
hand-off to the gateway), `tick_to_order` (socket read to gateway hand-off), `order_ack` (round trip).
Percentiles that rest on too few samples are reported with their count so the reader can judge them.
`null` means not yet computable. It is never replaced by 0.

## Linear model artifact (`configs/models/*.model`)
```
hft-linear-model 1
name = ada_touch_fill_markout
version = 2026-12-16.1
target = fill_markout_bps        # or return_bps
horizon_s = 10
trained_on = 2026-11-25..2026-12-04
clip_z = 4
intercept = -1.2
feature ImbL1 0.01 0.43 0.85     # name mean std coefficient; input z = clip((x-mean)/std)
```
Prediction = intercept + sum(coef * z), in bps, for the **buy** side. For the sell side Odd features are
negated before standardisation, and the result is read as bps in the seller's favour.

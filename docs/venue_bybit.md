# Bybit v5 connectivity

Code: `include/hft/net/`. Recorder: `apps/record.cpp`. Tests: `tests/cpp/test_net.cpp`,
`tests/cpp/test_bybit_gateway.cpp`, mock venue in `tests/python/mock_venue.py`.

## What is proven and what is not
| Part | Checked against |
|---|---|
| WebSocket/TLS client, HTTPS client, public feed, clock offset, instrument rules | tests and the real public endpoints |
| Order entry, private stream, reconciliation, authentication | **the mock only**. No request has ever been sent to a real order-entry endpoint, testnet included |

The mock was written from the venue's documentation by the author of the client, so a misreading of the
documentation would be present in both. The first testnet session has to confirm the items under
"Open questions" before anything else is trusted.

## Components and contracts
| Header | In | Out |
|---|---|---|
| `bybit_public_feed.hpp` | instrument specs, `feed.*` config | `MdMsg` in an `SpscRing`, counters, decode latency |
| `bybit_order_gateway.hpp` | endpoints from the live gate, credentials | `IOrderGateway`; reports via `poll(listener)` |
| `live_gate.hpp` | config, authorization file, environment | the only way to obtain mainnet order endpoints |
| `bybit_rest.hpp` | base URL, optional credentials | instrument specs, clock offset, signed GET/POST |
| `clock_offset.hpp` | time probes | `venue = local + offset_ns()`, error at most half the smallest round trip |

### Public feed
- Per instrument the ring carries `Snapshot, Delta, Delta...` with consecutive ids. When the chain breaks
  (id gap, full ring, lost connection, malformed message) a `Disconnect` **for that instrument** comes
  first, and no book message follows until a new snapshot. Nothing is dropped without both a counter and
  a `Disconnect`. Consumers must check for `Disconnect` before calling `L2Book::apply`.
- `pub_ns` is the local wall clock right after the socket read that completed the message, not the
  venue's publish time. Messages completed by one read share it. `exch_ns` is `cts` for books, `T` for trades.
- `exch_ns` may step back at a re-subscription: the venue's new snapshot can be older than the last delta
  already received (observed live).
- Keep-alive: ping every 20 s; a probe ping after 3 s of silence; the connection is dropped after 8 s.
- Reconnect: exponential back-off with jitter, 250 ms to 30 s, reset after 30 s of stable session.

### Order gateway
- `OrderId` is sent as `orderLinkId`, so a resend cannot create a second order.
- `send` returning `false` guarantees that nothing was transmitted. After a partial or failed write the
  connection is dropped and the result is reported as unknown, not as rejected.
- A positive reply to create/cancel means "accepted for processing" only. State comes from the order and
  execution streams.
- `execution.fast` is not used: it omits `orderLinkId` for maker fills.
- After a reconnect, executions missed meanwhile are fetched from REST **before** `on_gateway_state(true)`.
  They may duplicate reports already delivered; consumers de-duplicate by `exec_id`.
- The engine must call `request_account()` after every `on_gateway_state(true)`. The snapshot reads
  positions, open orders, then positions again, and retries if they moved in between.
- Hedge mode, or open orders that are not ours on a traded instrument, makes the snapshot
  `complete = false`. Executions that are not ours are reported as fills with order id 0.
- `cancel_all` goes over REST and works while both sockets are down.
- `stop()` does not cancel orders.

### Credentials
From `HFT_BYBIT_API_KEY` / `HFT_BYBIT_API_SECRET` (removed from the environment after reading) or a file
(`api_key = ...`, `api_secret = ...`) that must belong to the user, have mode 0600 and not be a symlink.
Otherwise start-up is refused. They are held in memory that is wiped on destruction and are never logged.
Use a key without withdrawal permission, bound to an IP address.

### Live gate
Default is `mode.trading = paper`, which yields no order endpoints at all. `testnet` yields testnet
endpoints. Mainnet needs every one of:
1. a build with `-DHFT_ENABLE_LIVE=1`;
2. `mode.trading = live` and a positive `live.max_capital_usdt`;
3. `live.authorization_file`, mode 0600, owned by the user:
   ```
   hft-live-authorization 1
   config_hash = <16 hex digits of this exact configuration>
   capital_cap_usdt = 500
   expires_utc = 2027-01-01T00:00:00Z
   ```
   (expiry at most 7 days ahead, cap at least the configured capital);
4. `HFT_LIVE_CONFIRM="I ACCEPT REAL MONEY TRADING FOR CONFIG <config_hash>"`.

Anything missing is refused with a list of every failed condition. It never falls back to paper or
testnet, and a confirmation phrase set without live mode is an error too. The gateway re-checks the
expiry and the cap for each single order; the aggregate limit is the risk engine's job. Reduce-only
orders stay allowed after expiry so that a position can be closed.

## Failure behaviour
| Failure | Behaviour |
|---|---|
| Feed gap, ring full, malformed message | `Disconnect` for the instrument, re-subscribe or reconnect, wait for a snapshot |
| Feed silent | probe, then reconnect |
| Order reply with an unclear code, or none | no reject is reported; the order manager's timeout makes it `Unknown`, reconciliation resolves it |
| Trade or private socket lost | `on_gateway_state(false)`, `send` returns `false`, reconnect, back-fill, `on_gateway_state(true)` |
| Cancel loses the race with a fill | the fill counts; two `Filled` messages are possible and handled |
| TLS verification fails, `ws://` or `http://` outside loopback | refused |
| **This process dies** | **open orders stay at the venue.** Disconnect-cancel-all is documented for institutional clients only |

## Configuration
| Key | Default | |
|---|---|---|
| `feed.url` | `wss://stream.bybit.com/v5/public/linear` | |
| `feed.depth` | 50 | 1 (10 ms), 50 (20 ms), 200 (100 ms), 1000 (200 ms) |
| `feed.heartbeat_ms` / `silence_probe_ms` / `silence_dead_ms` | 20000 / 3000 / 8000 | |
| `feed.snapshot_timeout_ms` | 5000 | |
| `feed.backoff_min_ms` / `backoff_max_ms` / `stable_after_ms` | 250 / 30000 / 30000 | |
| `feed.cpu` / `feed.spin` | -1 / false | spin only on a dedicated core |
| `venue.order_window_ms` / `venue.cancel_window_ms` | 1000 / 5000 | how late an order may reach the venue |
| `venue.heartbeat_ms` / `silence_probe_ms` / `silence_dead_ms` | 20000 / 5000 / 10000 | |
| `venue.connect_timeout_ms` / `write_timeout_ms` / `rest_timeout_ms` | 5000 / 50 / 3000 | |
| `venue.backoff_min_ms` / `backoff_max_ms` | 250 / 15000 | |
| `venue.settle_coin` | USDT | |
| `mode.trading` | paper | paper, testnet, live |
| `live.authorization_file`, `live.max_capital_usdt` | none | live only |

## Recorder
`record --out DIR [--seconds 120] [--symbols A,B] [--depth 50] [--raw]` writes one event log per symbol and
`record.json` with quality figures. Messages are put in exchange-time order within a 2 s window; a
timestamp that steps back is clamped and counted. In these logs `pub_ns` is already our receive time, so
**replay them with a feed latency of 0**; adding one would count the network twice.

## Tests
`test_net` and `test_bybit_gateway` start the mock with `.venv/bin/python` and print a visible skip message
if it is missing. They only connect to 127.0.0.1.

## Open questions for the first testnet session
1. `cum_qty` of an execution is derived as `orderQty - leavesQty`. Does that hold for every execution type?
2. Are the reject codes mapped in `bybit_codec.hpp` complete? Unmapped codes are treated as unknown.
3. Does the order stream always follow the execution stream for the same fill? The code assumes no order.
4. How far does `/v5/execution/list` lag behind the matching engine? The back-fill overlaps by 10 s.

## Known limitations
- Block trades (`"BT": true`) are not flagged by the decoder, so off-book prints look like normal trades.
- Name resolution blocks the connecting thread. Receive times are taken in user space after TLS
  decryption; there are no kernel or hardware timestamps.
- The offset assumes a symmetric network path; an asymmetric one biases one-way delays by up to half the
  round trip.
- `AccountSnapshot` has no per-instrument sequence number, so it cannot be ordered exactly against fills
  still in flight. Reconcile when no order is pending.
- Funding executions are skipped by the gateway.

## Sources
All under <https://bybit-exchange.github.io/docs/v5/>: `ws/connect`, `websocket/public/orderbook`,
`websocket/public/trade`, `websocket/trade/guideline`, `websocket/private/order`,
`websocket/private/execution`, `websocket/private/fast-execution`, `websocket/private/dcp`,
`order/create-order`, `order/cancel-order`, `order/cancel-all`, `order/open-order`, `order/execution`,
`order/dcp`, `position`, `market/time`, `market/instrument`, `guide` (signing), `rate-limit`, `error`,
`enum`, `smp`. WebSocket framing: RFC 6455. HMAC test vectors: RFC 4231 (the venue's signing examples do
not publish their secret and cannot be reproduced).

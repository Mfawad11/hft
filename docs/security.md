# Security

What protects money, credentials and the operator in this repository, where each protection lives, and what
is not built. Every claim names the file that implements it and the test that checks it.

## 1. Live trading is off by default, in three independent places

| Layer | What it does | Where | Test |
|---|---|---|---|
| Build | The mainnet order-entry URLs are compiled only with `-DHFT_ENABLE_LIVE=ON` (default OFF). A default build cannot construct a mainnet endpoint at all. | `CMakeLists.txt`, `include/hft/net/live_gate.hpp` (`kLiveCompiled`) | `tests/cpp/test_net.cpp` ("live gate: every combination of conditions") |
| Programs | No program in `apps/` contains order-entry code. `paper` refuses to start unless `mode.trading = paper`; `backtest` uses the simulated venue only. | `apps/paper.cpp`, `apps/backtest.cpp` | none needed: the code path does not exist |
| Runtime gate | Even in a live build, `LiveGate::evaluate` returns mainnet endpoints only if all of these hold: `mode.trading = live`; an owner-only (0600, not a symlink, owned by the process user) authorization file names the exact configuration hash, a capital cap at least `live.max_capital_usdt`, and an expiry no more than 7 days ahead; `HFT_LIVE_CONFIRM` holds the phrase `I ACCEPT REAL MONEY TRADING FOR CONFIG <hash>`. Every failure is reported, not only the first. | `include/hft/net/live_gate.hpp` | `tests/cpp/test_net.cpp` ("live gate reads the configuration; defaults are safe") |

There is no fallback. A live configuration that fails the gate is an error. It never becomes paper
trading, which is the "never silently switch" requirement read in both directions. A confirmation phrase set
next to a non-live configuration is refused too (`ConfirmationWithoutLiveMode`).

After the gate passes, `OrderEntryEndpoints::permits` is a last check that does not depend on the risk engine:
no single order above the authorized cap, and only reduce-only orders after the authorization expires.

**Status:** no strategy has passed validation, so no live program exists. The gate and the order gateway
(`include/hft/net/bybit_order_gateway.hpp`) are built and tested against a local mock venue
(`tests/python/mock_venue.py`, `tests/cpp/test_bybit_gateway.cpp`) and the gate logic is unit-tested, but they
have never been connected to a real account.

## 2. Leverage

`risk.allow_leverage = false` and `risk.max_leverage = 1.0` in `configs/risk_default.ini`, `backtest.ini` and
`paper.ini`. With leverage off, the risk engine rejects any order that would take gross exposure above equity
(`MaxLeverage`). See `include/hft/risk/risk_engine.hpp` and `tests/cpp/test_risk.cpp` ("leverage is measured against current equity").

## 3. Credentials

* **Sources** (`include/hft/net/credentials.hpp`): first a private file (mode 0600 or stricter, owned by
  the process user, a regular file, not a symlink; the checks run on the opened descriptor, so the file
  cannot be swapped between check and read), otherwise `HFT_BYBIT_API_KEY` / `HFT_BYBIT_API_SECRET`. The
  file is preferred because an environment block stays readable in `/proc/<pid>/environ` for the life of
  the process.
* **In memory:** `SecretString` (`include/hft/net/crypto.hpp`) is wiped with `OPENSSL_cleanse` when
  destroyed and has no stream operator, so it cannot be printed by accident.
* **In logs:** the gateway passes every error message through `Credentials::redact` before storing or
  logging it (`bybit_order_gateway.hpp`). Run directories hold no credentials: `config.ini` is the trading
  configuration, and credential paths are not configuration keys.
* **None in the repository:** no key, secret or token is committed. `.gitignore` excludes `*.key`, `*.secret`, `*.pem`,
  `.env*`, `secrets/`, `data/` and `runs/`.
* **Market data needs none:** `paper`, `record`, `scripts/fetch_data.py` and the research code use only
  public endpoints.

### What the operator must do on the venue side (cannot be enforced from here)

1. Create a dedicated sub-account for the system, holding only the capital named in the authorization file.
2. Create its API key with **trade permission only**: no withdrawal, no transfer, no sub-account management.
3. Bind the key to the server's IP address.
4. Rotate it on a schedule (suggested: 30 days) and right away if a log, core dump or backup may have exposed
   it. Rotation is a file swap: write the new file with mode 0600, then restart the process.
5. Keep the authorization file and the credential file outside the repository and outside `runs/`.

## 4. Encryption in transit

Every network connection is TLS with certificate and host-name verification (`include/hft/net/stream.hpp`:
`SSL_VERIFY_PEER`, `SSL_set1_host`, no partial wildcards). A failed verification refuses the connection;
there is no option to skip it. The only exception is loopback endpoints for the test mock venue, and
`OrderEntryEndpoints::loopback` refuses any host other than 127.0.0.1, ::1 or localhost.

## 5. Dashboard

`dashboard/server.py` is read-only and runs as a separate process.

* It binds to loopback by default. Any other address needs `HFT_DASHBOARD_TOKEN`.
* Host headers are checked, which defeats DNS rebinding.
* The kill request needs a separate `HFT_DASHBOARD_KILL_TOKEN`, a custom header and a matching Origin. It is
  never rate-limited, because a lockout would let an attacker block the kill switch.
* There is no TLS in the server: use an SSH tunnel or a TLS proxy.

See the module header. **The dashboard has no automated tests yet** (pending: `tests/python/test_dashboard.py`).

## 6. Audit trail

Each run directory records:

* `config.ini`: the full resolved configuration, including every `--set`.
* `meta.json`: configuration hash, start and end times, seed, data files.
* `events.jsonl`: risk transitions, kill reasons, shutdown.
* `fills.csv`.
* `journal.bin`: the order journal, used for crash recovery.

The locked test set records every opening, with its reason, in `results/test_set_access.jsonl`
(`research/validation.py`).

## 7. Models cannot change risk

* Risk limits are read once from configuration into the risk engine. No strategy, model or allocator has a
  write path to them.
* The allocator can only suspend or scale down a strategy within its configured capital.
* No online-learning code exists. Model files are loaded at start-up and checked against the feature list
  the engine computes. A model naming an unknown or research-only feature (for example `OwnDev60`) is
  refused (`include/hft/signal/linear_model.hpp`).

## 8. Not built

* No secrets manager integration (Vault, KMS). Files with strict permissions are the only mechanism.
* No automated key rotation.
* No signed or append-only audit log. The journal can detect torn writes, but not tampering by a local
  user.
* No deployment hardening. `deploy/` is empty; there are no systemd units, no seccomp and no separate user.
* No dependency vulnerability scanning in CI. Python pins are exact (`pyproject.toml`); the C++ third-party
  code is vendored at fixed versions (`third_party/`).

# Known issues

Defects and inconsistencies found in review, with their status. Fixes that change simulated behaviour are
held until after the single opening of the locked test period (docs/hypotheses.md). The H2 thresholds were
calibrated on the current simulator, and the test runs must use the same one; a fix made in between would
make the comparison meaningless. Each such fix is then made, tested and its effect on earlier results
reported.

| # | Where | Issue | Affects research results? | Status |
|---|---|---|---|---|
| 1 | `strategy/strategies.hpp` `NaiveMaker::evaluate` | In a blocked regime it returns no intent at all, including the side that would reduce the position, although the file header says reducing intents stay allowed. | Yes: the naive baseline of H2 (fill counts set the calibration targets). Same code for validation and test, so the comparison stays like for like. | held until after the test opening |
| 2 | `engine/engine.hpp` `decide` | Strategies are not called while the feature vector is invalid. All quotes are withdrawn (safe), but a taker holding a position gets no exit and no `max_hold_s` check until the features become valid again (0.07% of rows in the research data). The strategies' own invalid-feature branches never run. | Takers only; no taker is in the primary tests | held |
| 3 | `md/bybit_parser.hpp` trade branch | Trade prints are passed to the sink as each is parsed, before the end of the message has been validated. A message malformed after its first prints delivers those prints, and the feed then reconnects. | No: all 60 converted days have 0 bad lines (`data/manifest.jsonl`) | held (the parser is linked into the running experiment's tools) |
| 4 | `apps/feature_dump.cpp` | Counts duplicate book messages as faults and still applies them (the engine skips them), and always uses leader book updates (the engine only with `engine.leader_quotes = true`). | No for the archive data (the leader is trades only, no duplicates were reported). Would matter for logs written by `record`, which records BTC books. | held |
| 5 | `dashboard/quant.py` docstring | Claims `tests/python/test_dashboard.py` compares it with `research/metrics.py`; no such test exists. | No | fixed: `test_quant_matches_research_metrics` |
| 6 | docs | `docs/benchmarks.md` is referenced but did not exist. | No | written after the quiet-machine benchmark run |
| 7 | `risk/risk_types.hpp` | `KillReason::StaleData`, `Connectivity`, `ModelInstability` are never raised; those conditions are breakers. | No | documented in operations.md; remove or use |
| 8 | `net/bybit_order_gateway.hpp`, `net/bybit_public_feed.hpp` | `OrderGatewayConfig::from` is never called. `backfill_overlap_ms` and both `ca_file` settings have no configuration key. | No (no live program exists) | open, needed before any live program |
| 9 | `signal/linear_model.hpp` | A model's `horizon_s` is parsed but never checked against `engine.markout_horizon_s` or a taker's holding rules. | No | open |
| 10 | `engine/engine.hpp` `flatten` | When no strategy owns a position in the closing direction (for example one inherited at start-up), the closing slice is charged to strategy 0. | No (flatten is off by default and in all research runs) | open |
| 11 | `strategy/strategies.hpp` taker exit | `exit_slip_ticks` accepts any non-negative number but is truncated to an integer. | No | open: require an integer |
| 12 | `exec/execution_engine.hpp` | `choose_execution` and `walk_impact_bps` are used only by tests. | No | open: wire in or remove |
| 13 | `strategy/strategies.hpp` `PassiveMaker` comment | Calls its inventory penalty "the Avellaneda-Stoikov reservation-price shift"; it is a simpler linear penalty (strategies.md §6.3). | No | comment corrected |

Found by a documentation review of the code on 2026-12-17.

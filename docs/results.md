# Evaluation report

Final results of the pre-registered research programme (rules and full tables:
[hypotheses.md](hypotheses.md)). Data: Bybit ADAUSDT and DOGEUSDT perpetuals, BTCUSDT as leader.

| Period | Days | Use |
|---|---|---|
| Training | 2026-11-25 to 12-04 | fitting |
| Validation | 12-05 to 12-08 | gate 1, H2 thresholds |
| Test | 12-09 to 12-14 | opened once on 2026-12-17, access 1 in `results/test_set_access.jsonl` |

Every number below comes from `results/*.json`, written by `research/experiments/` (`make gate1`,
`make final`).

## Summary

**No hypothesis is supported, and no strategy is shown to make money after fees.** Nothing here
justifies trading real capital.

| Hypothesis | Question | Verdict | Why |
|---|---|---|---|
| H1 | Does order-book liquidity migration (`Migration5s`) add to a 10 s return forecast for ADA? | inconclusive | Significant after Holm (p = 0.002), positive on 6/6 test days and at 165 ms. But the gain, ΔR² = 0.00044, is below the pre-set minimum worth having (0.00047). |
| H2 | Does choosing quotes with a fill-conditional markout model ($M_F$) beat an unconditional one ($M_U$) at the same fill count? | rejected | Test difference +0.005 bps per fill. The 90% interval (−0.13, +0.14) lies below the 0.2 bps minimum, and every sensitivity run is negative. It passed gate 1 on validation (+0.31 bps); that did not hold up. |
| H3a | Does the 60 s dislocation from the BTC-implied price add to the return forecast? | rejected | Failed gate 1: worse on validation (ΔR² −0.00074). Strongly positive on the test days (+0.00098, 6/6, placebo negative), but the protocol does not let a test result revive a gate-1 failure. |
| H3b | Does the same feature predict the markout of passive fills? | rejected | Failed gate 1 on validation (−0.00042), and exploratory after a probe defect. Positive on test (+0.00089, p = 0.031). |

## What the numbers say

1. **Passive making at the base fee loses money on these instruments.**
   * The always-quoting naive maker lost 3.85 bps per fill (net of the 2 bps maker fee, 10 s markout)
     and 356 USDT over the six test days, with 50 USDT orders.
   * The η pre-test on training data had said so in advance (0.288 against a bound of 0.210 for ADA).
2. **Selecting quotes with a model reduces the loss but does not remove it.**
   * At the primary share, every filtered policy still had a negative net markout (−3.78 to −3.96 bps
     per fill).
   * $M_F$'s net PnL was −44.7 USDT over six days, with a 95% interval of −102 to +13. The condition for
     using $M_F$ requires that interval to lie above zero, so $M_F$ may not be used.
3. **Order-flow features carry real but small predictive information.**
   * H1's feature improved the forecast on every test day, by less than the threshold set in advance.
   * The fill markout tests say such a gain is worth well under a basis point per trade, against costs
     of 2 bps (maker) to 11 bps (taker round trip).
4. **The BTC dislocation feature is unstable.**
   * It reversed sign between adjacent four- and six-day periods.
   * That may be a regime effect. Testing it needs new data, not a second look at these days.

## Validity checks (all passed)

| Check | Result |
|---|---|
| Shifted-label leakage test | ADA out-of-sample R² 0.033 against a null mean of −0.0007 |
| Delayed label (100 ms later) | 0.0329 → 0.0279; skill does not collapse |
| Valid feature rows | 99.93% train, 99.88% test (95% required) |
| Simulated fills show adverse selection | test probe: mean mid drift −5.79 bps against the fill |
| Placebo (BTC one hour old) | ΔR² negative on ADA and DOGE |
| Locked test set | opened once; every protocol change before the opening is in the change log |

## Caveats

See [limitations.md](limitations.md). Most important:

* 20 days of one market regime.
* Queue position is modelled, not observed. The sensitivity runs with `cancel_ahead_frac = 0.5` turned
  the H2 difference negative.
* Fees are the base tier; a maker rebate tier would change the arithmetic, and that is a different
  question.
* The H2 thresholds, fixed on validation, gave different fill counts per policy on the test days
  (7,045 against 9,068). That is within the 25% allowed, but it shows the calibration does not transfer
  exactly.

## What would justify further work

1. New data first: at least a month recorded after 2026-12-14. This would allow a fresh test of the H3a
   feature, the one effect that was large on one period and negative on another.
2. A cost structure where small edges matter: a maker-rebate tier. That is a business precondition, not
   a research result.
3. Queue-position evidence from live paper or testnet orders, to replace the modelled queue.

## Reproduce

```
make build && make data && make prepare && make gate1
python -m research.experiments.final --reason "..."   # a second opening is recorded as access 2
```

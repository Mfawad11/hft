# Limitations

What the evidence in this repository cannot show. Read this before reading any result.

## Data

* **Twenty days, one regime.** 2026-11-25 to 2026-12-14: 10 training days, 4 validation days, 6 test days.
  A result that holds here may fail in a different volatility, trend or liquidity regime, and 20 days
  cannot say how likely that is.
* **Two traded instruments on one venue.** ADAUSDT and DOGEUSDT on Bybit. Nothing generalises to other
  venues, to instruments with a small relative tick, or to other fee tiers without new tests.
* **Book sampled at 100 ms.** The archive delivers depth-200 deltas at 100 ms. Anything shorter
  (queue dynamics between samples, fleeting orders) is invisible. Results at simulated latencies under
  100 ms are extrapolations.
* **Leader trades only.** BTCUSDT enters through its trade prints. Its book was not downloaded, so
  leader book features are not available.

## Simulation

* **Queue position is modelled, not observed.**
  * Default: join the back of the displayed queue, with cancellations from behind us
    (`sim.cancel_ahead_frac = 0`).
  * That understates fills if real cancellations come from ahead. It is also optimistic in one respect:
    the adverse selection of the fills it does give is only as bad as the recorded trades imply.
  * Results are reported with `cancel_ahead_frac = 0.5` as a sensitivity check. The true value is
    unknown.
* **No market impact.** Our orders do not move the simulated market. This holds only while our size is
  small against displayed depth; reports state the participation rate.
* **Latency is a parameter.**
  * The default of 100 ms each way approximates this laptop's measured round trip (211 ms at best, about
    330 ms median).
  * A co-located deployment (1 to 10 ms) has not been measured. Its results would differ, and not only
    by being faster: other participants' latency then matters.
* **Funding is applied from the venue's published rates.** Interest, liquidation and margin calls are not
  simulated: leverage is off, and positions are small against capital.

## Statistics

* **Few independent observations.**
  * One-second rows are heavily autocorrelated. Effective sample sizes are far smaller than row counts.
  * p-values use Newey-West errors with lags of at least 2 hours, and a stationary bootstrap with blocks of
    at least 600 s.
  * With 4 to 6 days per period, "days positive" is a coarse check.
* **Multiple testing.**
  * The four primary tests are corrected with Holm.
  * Exploratory analyses (anything not in the pre-registration, and H3b after its gate-1 result had been
    seen on a defective probe) are labelled exploratory. They carry no confirmatory weight.
* **The smallest useful effect is an assumption.**
  * Δmin = (0.125/σ_y)² is the R² gain of a forecast component with a standard deviation of 0.125 bps.
  * Used to drop the worse half of quotes, such a component improves the average fill by about 0.1 bps,
    5% of what an ADA fill earns when the mid does not move ([hypotheses.md](hypotheses.md) §1.4).
  * An effect smaller than that may be real and still useless.

## What a "supported" verdict would and would not mean

A supported forecasting hypothesis means a feature adds out-of-sample predictive power. It does **not**
mean a strategy using it makes money after fees. The pre-test on training data (Dayri-Rosenbaum η):

| Instrument | η | Bound for average passive making to pay |
|---|---|---|
| ADA | 0.288 | 0.210 |
| DOGE | 0.874 | −0.63 |

Average passive making cannot pay on either instrument at the base-tier maker fee of 2 bps. Any
profitable strategy would have to be selective.

## Operations

* **Paper trading is simulated execution on live data.** It tests stability, feed handling and latency
  under real conditions. Its fills come from the same queue model as the backtests.
* **No live order has ever been sent.** The order gateway is tested only against a local mock venue.
* **Measured on a laptop.** All latency numbers come from a 2-core i7-5600U, with no core isolation and
  no root access. Tails (p99.9, maximum) mostly reflect the scheduler. See
  [benchmarks.md](benchmarks.md).

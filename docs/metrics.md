# Metrics, statistics and validation

How results are measured (`research/`). Written for anyone who reads or challenges a report. The short
version: every figure is net of fees and funding unless it is called gross, carries an interval where
one makes sense, and is replaced by a reason when the sample cannot support it.

| Module | Purpose | Input | Output | On bad input |
|---|---|---|---|---|
| `research/data.py` | readers for event logs, feature files, run directories | files | numpy arrays, polars tables | raises `ValueError` naming the file |
| `research/metrics.py` | trades, metrics, intervals, markouts, participation | `Run` | `Metric(value, unit, note)` | `value=None` with the reason in `note` |
| `research/stats.py` | inference under dependence, multiple testing | arrays | named tuples | raises `ValueError` |
| `research/validation.py` | walk-forward splits, locked test period, leakage check | timestamps, labels | folds, masks, verdicts | raises `ValueError` |
| `research/report.py` | report and verdict for one run | `runs/<id>/` | `results/<id>/report.md`, charts, `metrics.json` | raises; an inconsistent run is rejected |

```
.venv/bin/python -m research.report runs/<id> --trials 24     # writes results/<id>/
.venv/bin/python -m pytest                                    # about a minute; calibration included
```

Dependencies are pinned in `pyproject.toml`. Everything random takes a seed.

## Returns

Returns are PnL divided by the **fixed initial capital**, without compounding, because position limits are
fixed amounts and do not grow with equity. Strategy and portfolio returns share that base, so strategy
returns add up to the portfolio's. The year has 365 days. Sharpe, Sortino and volatility use 1-minute bars
aligned to UTC, whatever the sampling rate of `equity.csv`; tail risk uses 1-hour bars. Drawdowns use every
equity sample, so a coarser `engine.equity_interval_s` hides short drawdowns.

## Sharpe ratio

With per-bar excess return mean `m`, standard deviation `s` and `q` bars per year, three versions appear
side by side:

| Version | Formula | Weakness |
|---|---|---|
| **Lo-adjusted (headline)** | `m/s * eta(q)`, `eta(q) = q / sqrt(q + 2 * sum_k (q-k) w_k rho_k)` | misses dependence beyond its lag window |
| Naive | `m/s * sqrt(q)` | wrong whenever returns are autocorrelated |
| Daily | `mean/sd` of complete UTC days `* sqrt(365)` | one observation per day |

`rho_k` are sample autocorrelations, `w_k = 1 - k/(L+1)` Bartlett weights that keep the variance
non-negative, and `L` the Newey-West (1994) automatic lag (Lo 2002). The Lo version is the headline because
it repairs the naive one and uses all bars. If it differs a lot from the daily one, returns depend on each
other over longer spans than `L`, and neither should be trusted.

**Refusals.** Annualised figures need 5 days and 30 bars with PnL; the daily version needs 10 complete
days. Even then the standard error of an annualised Sharpe ratio is about `sqrt(365 / days)`: 4.3 for 20
days. The interval matters more than the number.

**Significance** is judged on the per-bar ratio, without annualising:

- *Standard error*: long-run variance of the influence function `z - SR/2 (z^2 - 1)`. Without
  autocorrelation it equals the published `1 - skew*SR + (kurt-1)/4 SR^2`. With it, that formula is far too
  optimistic: on AR(1) returns without any edge, a nominal 5% test fires in 10% of cases at
  autocorrelation 0.3 and in 20-22% at 0.6. The version used here stays at 4.6-6%.
- *Probabilistic Sharpe ratio*: probability that the true ratio exceeds a benchmark.
- *Deflated Sharpe ratio*: the same, with the benchmark set to the best ratio that pure luck would produce
  in `--trials` attempts. Count **every** configuration ever evaluated on the data, including each look
  recorded in `results/test_set_access.jsonl`. Without `--trial-sharpes` the spread between trials is taken
  as this estimate's sampling variance, which is strict when trials are variants of one idea.
- *Minimum track record*: days needed for 95% confidence if the estimate persists.

## Other metrics

| Metric | Definition |
|---|---|
| Net / gross PnL | equity minus capital / realised + unrealised. For a single strategy, gross means before fees only |
| Sortino | mean return / root mean square of negative returns (over **all** bars), same `eta` |
| Volatility | `s * q / eta(q)`, so headline Sharpe = annual mean / this volatility |
| Maximum drawdown | largest fall from a peak, as a share of peak equity; starting capital is the first peak |
| Average drawdown | time-weighted. Averaging per episode would be swamped by thousands of one-tick episodes |
| Calmar, recovery factor | annualised return, net PnL / maximum drawdown |
| VaR, expected shortfall | historical, 1 hour, 95% and 99%, as positive losses. ES averages all outcomes at or beyond the VaR order statistic, so ES >= VaR always. Needs 5 tail observations: 100 hours at 95%, 500 hours at 99% |
| Tail risk | skewness, excess kurtosis, 95th/5th percentile ratio, worst hour, day and trade |
| Turnover, exposure | traded notional per day / capital; time-weighted gross exposure / capital |
| Gross edge, costs, net edge | per unit of traded notional, in bps. Gross edge is the all-in cost at which the strategy breaks even |
| Return after transaction costs | net edge, and the distance between gross and headline Sharpe |

**Trades.** A trade is everything *one closing order* realises against the average entry price, per strategy
and symbol, after its share of entry fees and its exit fees. Partial fills of one order are one decision;
counting them separately would inflate the sample. The C++ engine's console summary counts flat-to-flat
round trips instead, so its win rate differs. Funding cannot be assigned to trades from `fills.csv`; it is
included in every equity-based figure.

**Markouts.** `side * (mid(t+h) - fill price) / fill price`, in exchange time, weighted by notional. At
`h = 0` this is the spread captured; the decline after it is adverse selection. A fill is worth having if
its markout exceeds its fee. Intervals resample whole minutes, because fills within a minute share one
price path.

**Participation.** Our notional / visible traded notional. RPI prints are excluded: no visible order can
receive them.

## Intervals

Stationary bootstrap (Politis and Romano 1994) with automatic block length (Politis and White 2004,
corrected 2009). Where a metric depends on variance or tails, blocks must also cover the dependence in
squared returns. Cutting a series into blocks understates its variance, so intervals for net PnL and Sharpe
ratio are widened to the autocorrelation-robust standard error when that is larger.

Measured coverage of nominal 95% intervals for the mean, 800 simulated series of 500 points:

| AR(1) coefficient | Raw | Widened (used) |
|---|---|---|
| -0.3 | 94.3% | 95.1% |
| 0 | 93.4% | 93.8% |
| 0.3 | 92.3% | 93.4% |
| 0.6 | 91.6% | 92.6% |

They are slightly too narrow for short, strongly dependent series. Drawdown intervals describe alternative
orderings of the same returns, not unseen market conditions.

## Comparing models and strategies

| Question | Function |
|---|---|
| Is a mean different from zero? | `newey_west_tstat` (for overlapping `h`-step targets pass `lags >= 2h`) |
| Does model A forecast better than B? | `diebold_mariano` with the Harvey-Leybourne-Newbold correction |
| Is the best of many candidates better than the benchmark? | `spa_test`: Hansen's SPA and White's reality check. Include the losers |
| Which of many hypotheses survive? | `benjamini_hochberg` (share of false discoveries), `holm` (any false rejection) |

## Validation

`walk_forward` keeps a training row only if its label ended at least the embargo before the test block.
Labels cover `(t, t + horizon]`. Blocks are UTC days. Inner model selection calls it again on the training rows.

`LockedTestSet` records every access to the final test period. It does not prevent access; it makes the
number of looks part of the record, and reports on that period show it.

`leakage_check` reruns a pipeline on labels that carry no information. Rotated labels expose leakage through
overlapping labels, shuffled ones leakage through shared rows. Neither detects features that contain the
future. For that, move the label start later by one step and see whether skill collapses.

## Verdict

| Criterion | Default | Why |
|---|---|---|
| Net PnL | lower end of the 95% interval above zero | the result must survive its own noise |
| Deflated Sharpe ratio | above 0.95, trials declared | the result must survive the search that found it |
| Closed trades | at least 400 | `(1.96/0.1)^2`: enough to see an edge of 0.1 standard deviations per trade |
| Share of market volume | at most 5% in every symbol | beyond it, "our orders do not move the market" is not credible. A judgement, not a derivation |

**ACCEPT** needs all four. **REJECT** means a loss, excessive participation, or books that contradict
themselves. Everything else is **INCONCLUSIVE**, which is not a permission to trade. Without `--trials`,
ACCEPT is impossible.

## Performance

Measured on the development laptop (i7-5600U) with other work running:

| Operation | Time |
|---|---|
| Find all records, ADA day (0.87 M records) / BTC day (5.2 M) | 0.13 s / 0.62 s |
| Rebuild best bid and offer, ADA day (0.75 M messages) / DOGE day (0.81 M) | 1.4 s / 2.6 s |
| Repeat access through `data/cache/` | milliseconds |

The readers map files into memory and work in 16 MB windows.

## Limitations

- Twenty days of one venue cannot establish a Sharpe ratio. The tests say so; they cannot change it.
- The historical 99% tail is a handful of hours. It says nothing about events outside the sample.
- The annualisation factor is held fixed while bootstrapping; its own error is second order.
- Strategy exposure is marked at each strategy's last fill, not continuously. Portfolio exposure is exact at each sample.
- PnL by regime appears only if `equity.csv` has a `regime` column, which the engine does not write today.

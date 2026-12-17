# Hypotheses, fixed before the experiments

Written 2026-12-16, before any of the three hypotheses was tested. At that moment `research/experiments/` and
`results/` were empty and `runs/` held at most an engine smoke run, which the author did not read. Everything below except the "Results" parts is fixed. A later change
needs a dated entry in the [change log](#change-log), and any result it affects then counts as exploratory.

| | Claim | Novelty, after the literature search | Primary asset and horizon |
|---|---|---|---|
| **H1** | Resting liquidity that moves away from or towards the mid predicts returns beyond imbalance and order flow | Narrow: a variant of known book-shape variables | ADA, 10 s |
| **H2** | A model trained on our own (simulated) fills selects quotes better than one trained on unconditional returns | Core idea is known. What is left is a controlled comparison | ADA, 10 s markout |
| **H3** | The gap between a BTC-implied fair value and the follower's mid predicts the next mid move and the adverse selection of resting quotes, more so for larger relative ticks | Not claimed. A replication with one open empirical question | ADA, 10 s; DOGE for comparison |

Reading status of every source: **[paper]** = relevant sections of the full text read, **[abstract]** = abstract
only, **[record]** = only the bibliographic record seen, **[excerpt]** = search-result excerpt only.

---

## 1. Rules shared by all three

### 1.1 Data and split

Bybit linear perpetuals ADAUSDT, DOGEUSDT and BTCUSDT (BTC as signal only): the 100 ms, 200-level book
archive with matching-engine timestamps, and all trades. 20 days. Bybit moved its matching engine to AWS
Tokyo on 2026-11-12 ([Bybit documentation banner](https://bybit-exchange.github.io/docs/changelog/v5)), so
the whole sample lies after the move.

| Period | Days | Allowed use |
|---|---|---|
| Training and exploration | 2026-11-25 to 2026-12-04 (10) | anything |
| Validation | 2026-12-05 to 2026-12-08 (4) | gate 1; choosing quote thresholds **by fill count only** |
| Final test | 2026-12-09 to 2026-12-14 (6) | opened once, for all hypotheses together, through `LockedTestSet` |

- Labels that reach past the end of a period are dropped, and 600 s (the longest feature memory) are
  left unused before validation and before the test.
- Means, standard deviations, clipping (|z| ≤ 4), penalties and coefficients come from training days only. Models are
  not refitted after validation.
- Known about the test period before writing: one count, the number of RPI-flagged ADA trades on 2026-12-14
  (0 of 82,374). No price, return or signal from it was examined.

### 1.2 Definitions

$M(u)$ is the book mid at matching-engine time $u$. A feature row at local time $t$ contains what had arrived
by $t$ (`feature_dump --feed-latency-ms`). With one-way order latency $\delta$, the target over horizon $h$ is

$$r_h(t) = 10^4 \thinspace \ln\frac{M(t+\delta+h)}{M(t+\delta)} \quad \text{(bps)}$$

so it starts only when an order could have arrived. **Primary latency**: 100 ms feed and 100 ms order, as in
`configs/backtest.ini`. The measured round trip of this laptop is 211 ms at best and about 330 ms at the
median, so every conclusion must also hold at **165 ms each way**.

Forecast models are ridge regressions on standardised features, the deployable form. Return models use only
the Odd features and no intercept (a mirrored market must give the mirrored forecast). Forecast rows lie
on a 1 s grid. The ridge penalty comes from $\lbrace 0, 10^{-5}, 10^{-4}, 10^{-3}, 10^{-2}, 10^{-1}\rbrace $ times the
number of rows, chosen by walk-forward error inside training (expanding window, at least 4 days, 600 s embargo).
In nested comparisons it is chosen for the baseline and reused for the larger model.

**Simulated fills** follow [contracts.md](contracts.md): back of the queue, cancellations behind us, RPI prints
treated as stated there, 50 USDT per order. The net markout of fill $i$ on side $s_i = \pm 1$ at price $p_i$ with maker
fee $m = 2$ bps is

$$k_i = 10^4\thinspace  s_i \frac{M(t_i+10\thinspace \mathrm{s}) - p_i}{p_i} - m$$

### 1.3 Primary tests and multiplicity

Four primary tests form one family, controlled with **Holm at 5%** (familywise error): **H1**, **H2**, **H3a**
(returns) and **H3b** (markouts of fills). A test that fails gate 1 enters Holm with $p = 1$; it is not removed
from the family. Everything else (other horizons, DOGE, ablations) is secondary: Benjamini-Hochberg at 5%,
labelled exploratory, and unable to rescue a failed primary test. Any Sharpe ratio is reported as a deflated
Sharpe ratio whose trial count includes every configuration evaluated on these data, also the discarded ones.

**Nested forecast test** (H1, H3a, H3b). With baseline forecast $f_1$ and extended forecast $f_2$, Clark and West:

$$c_t = (y_t-f_{1,t})^2 - \left[(y_t-f_{2,t})^2 - (f_{1,t}-f_{2,t})^2\right], \qquad H_0: E[c_t] \le 0$$

One-sided. The p-value used is the **larger** of (a) the Newey-West p-value, with at least $2h$ lags in grid
steps, and (b) the stationary-bootstrap p-value with mean block at least 600 s. (`newey_west_tstat` returns a
two-sided p-value: halve it when the mean is positive.)

### 1.4 Smallest effect worth having

Significance alone is cheap here: one test week has about 52,000 non-overlapping 10 s intervals. An added
forecast component with standard deviation $s$, used to drop the worse half of quotes, improves the average
fill by about $0.8\thinspace s$. We ask for at least 0.1 bps per fill (5% of the 2.15 bps that an ADA fill earns when the
mid does not move), hence $s \ge 0.125$ bps:

$$\Delta R^2 = \frac{\mathrm{MSE}_1-\mathrm{MSE}_2}{\mathrm{Var}(y)} \thickspace \ge\thickspace  \Delta_{\min} = \left(\frac{0.125}{\sigma_y}\right)^2,\qquad \sigma_y \text{ in bps, measured on training days}$$

### 1.5 Two gates and three verdicts

**Gate 1, validation.** H1, H3a, H3b: $\Delta R^2 > 0$ and one-sided $p < 0.10$. H2: difference above zero.
**Gate 2, final test.** All four are evaluated in the one opening, also those that failed gate 1 (reported,
not revivable).

- **Supported**: passes gate 1 and every condition listed under the hypothesis.
- **Rejected**: fails gate 1; or the test estimate is zero or negative; or the upper end of its 90% interval is below
  the smallest useful effect; or a robustness condition fails.
- **Inconclusive**: anything else. For deployment this counts as not supported.

A rejected hypothesis is written up, not re-tuned. Its candidate feature or model is removed from the deployed
configuration. New variants need new data.

**Validity checks; if one fails, no result counts until the cause is fixed:** `leakage_check` with shifted labels
passes; skill does not collapse when the label starts 100 ms later (a sign of future information in the
features); at least 95% of grid rows are valid; simulated fills show the well-known negative mid drift
(mean of $s_i\thinspace [M(t_i+10\thinspace \mathrm{s})-M(t_i^-)]$ below zero). A simulator without adverse selection is wrong.

### 1.6 Execution arithmetic

Spread $\alpha$ is one tick: ADA 8.29 bps, DOGE 2.25 bps, BTC 0.022 bps (2026-12-16). Maker fee 2, taker fee 5.5 bps.

| | ADA | DOGE | BTC |
|---|---|---|---|
| Break-even mid move per passive fill, $m-\alpha/2$ | −2.15 | +0.88 | +1.99 |
| Gross mid move needed, taker in and out | 19.3 | 13.3 | 11.0 |
| Gross mid move needed, maker in and taker out | 7.5 | 7.5 | 7.5 |

On ADA a passive fill may lose up to 2.15 bps of mid and still break even. On DOGE and BTC the mid must move *in our
favour* on average. So H1 and H3 can only be used to **select or pull passive quotes**, not to take liquidity.

**Pre-test on training days, before any maker work.** Dayri and Rosenbaum estimate
$\hat\eta = N_{c}/(2N_{a})$, where $N_c$ and $N_a$ count one-tick price changes that continue or reverse the previous one.
The average passive fill earns $\alpha/2-\eta\alpha$ before fees, so average passive making needs
$\eta < 1/2 - m/\alpha$, which is **0.259 for ADA** and impossible for DOGE at this fee. If ADA fails, only
selection can make passive quoting pay. The test averages over all queue positions while we join at the back, so
passing it is necessary, not sufficient.

---

## 2. H1: Liquidity migration

**1. Hypothesis.** While both best quotes stay unchanged, resting liquidity moving away from the mid on the ask
side, relative to the bid side, predicts a higher mid over the next seconds, beyond touch imbalance, order-flow imbalance and
the current shape of the book. Predicted coefficient of `Migration5s`: positive.

**2. Related work.**
- Cao, Hansch, Wang (2009), [The information content of an open limit-order book](https://doi.org/10.1002/fut.20334) [paper, 2003 draft]:
  quantity-weighted book prices over several steps *and their change*; levels beyond the touch carry about 22% of price discovery. **Closest precursor.**
- Cenesizoglu, Dionne, Zhou (2014), [Effects of the limit order book on price dynamics](https://depot.erudit.org/bitstream/003996dd/1/CIRPEE14-26.pdf) [paper]: depth and slope
  ratios over 20 levels lead midquote returns.
- He, Zheng, Yang (2023), [Integrating tick-level data and periodical signal](https://arxiv.org/abs/2306.17179) [paper]: crypto; a *distance* imbalance predicts at 0.1 to 2 s,
  more weakly than quantity imbalance.
- Xu, Gould, Howison (2019), [Multi-level order-flow imbalance](https://arxiv.org/abs/1907.06230) [paper]: deeper-level flow explains *contemporaneous* moves, mostly for large-tick stocks.
- Bechler, Ludkovski (2017), [Order flows and LOB resiliency on the meso-scale](https://arxiv.org/abs/1708.02715) [paper]: in six large-tick stocks, deeper shape matters more than the touch.
- Cont, Kukanov, Stoikov (2014), [The price impact of order book events](https://arxiv.org/abs/1011.6402) [abstract]; Gould, Bonart (2015), [Queue imbalance as a one-tick-ahead predictor](https://arxiv.org/abs/1512.03492) [abstract]: the baselines.
- *Against H1*: Tran, Kanniainen, Iosifidis (2022), [How informative is the order book beyond the best levels?](https://arxiv.org/abs/2203.07922) [abstract]: the best levels carry most of the information.

**3. What is different.** Only this: the signal is the *change* of the two depth-weighted distances, counted only
while both touches stand still. That removes the mechanical jump of every distance when the mid moves. We
did not find this variant, but it is an incremental feature, not a new idea.

**4. Model.** With $c^a, c^b$ the quantity-weighted distances of the best 20 ask and bid levels from the mid,

$$\mathrm{Mig}_{5}(t) = \sum_{u \le t} e^{-(t-u)/5\mathrm{s}}\thickspace  \frac{\Delta c^a_u-\Delta c^b_u}{c^a_u+c^b_u}\thickspace \mathbf 1\lbrace \text{both touches unchanged at } u\rbrace $$

$$r_{10} = \beta' x_{\text{base}} + \gamma\thinspace \mathrm{Mig}_5 + \varepsilon,\qquad H_0: \gamma \text{ adds nothing out of sample}$$

Known confound: size added *at* the touch also shortens $c$, so the feature overlaps with order flow and with changes of
`CentroidSkew`. Both are therefore in the baseline.

**5. Data.** ADA primary, DOGE secondary. Twenty ADA levels reach about 166 bps from the mid, twenty DOGE levels about 45 bps.

**6. Protocol.** Section 1; 1 s grid, $h$ = 10 s. Secondary: $h$ = 1, 5, 30, 60 s; DOGE at all five horizons; a variant computed
from levels 2 to 20 only, to see whether the effect is just touch flow.

**7. Baselines.** (B0) zero forecast. (B1) `ImbL1`, `MicroDevBps`, `Ofi1s`, `Ofi10s`. (B2, **the one that counts**) all other
16 Odd features, including `CentroidSkew`, `Mlofi5s` and the leader features.

**8. Statistical test.** Clark-West, B2 against B2 + `Migration5s`; Holm family of 1.3. Expected power: at
$\sigma_{10s}$ = 5 bps (an assumption) $\Delta_{\min}$ is 0.0006, which gives $t \approx \sqrt{52{,}000 \times 0.0006} \approx 5.6$. If H1 fails, lack of data is an unlikely excuse, unless the effect varies strongly from day to day.

**9. Execution feasibility.** Quote selection only (1.6). The signal must outlive the reaction time, hence the delayed label.
Cost: one pass over 20 levels that the engine already makes.

**10. Rejection criteria.** H1 is supported only if **all** hold on the final test:
1. Holm-adjusted $p < 0.05$.
2. $\gamma > 0$ in the trained model.
3. $\Delta R^2 \ge \Delta_{\min}$.
4. $\Delta R^2 > 0$ on at least 5 of the 6 days (chance without any effect: 11%).
5. $\Delta R^2 > 0$ also at 165 ms each way.

**Result (2026-12-17): inconclusive.** ADA at 100 ms; DOGE is in `results/final_test.json` (no effect: ΔR² +.000027, p 0.175). The added feature improves the forecast on every test day and at 165 ms, and the improvement is significant after Holm, but its size (+.000437) is below the smallest effect worth having (0.000468); the 90% interval includes it. Not usable as a trading signal on this evidence.

| | $\sigma_y$, $\Delta_{\min}$ | $\gamma$ | $\Delta R^2$ (90% interval) | $p$ raw / Holm | Days positive | 165 ms | Verdict |
|---|---|---|---|---|---|---|---|
| Validation | 5.78 bps, 0.000468 | +0.137 | +.000539 (+.000292, +.000785) | <0.001 / – | 4/4 | +.000371 | gate 1 passed |
| Final test | | +0.137 | +.000437 (+.000248, +.000616) | <0.001 / 0.002 | 6/6 | +.000195 | **inconclusive**: not met: dR2>=min |

---

## 3. H2: Fill-conditional alpha

**1. Hypothesis.** A resting order is filled more often when the price is about to move against it, so the relevant target
is the markout *given a fill*. With the same features, model class, training days, quoting rule and fill count, a
model trained on markouts of simulated fills yields a higher net markout per fill than one trained on unconditional returns.

**2. Related work.**
- DeLise (2024), [The negative drift of a limit order fill](https://arxiv.org/abs/2407.16527) [paper]: $E[\Delta\text{mid}\mid\text{fill}]<0$, proved in a discrete model and shown in simulation.
- Albers, Cucuringu, Howison, Shestopaloff (2025), [The market maker's dilemma](https://arxiv.org/abs/2502.18625) [paper]: live Binance BTC orders; fill probability and post-fill return are negatively
  related; a classifier trained on "filled *and* profitable" selects orders better than naive or imbalance rules. **Closest precursor.**
- Cheung, Feng, Srinivas, Ramakrishnan (2026), [Adverse selection and fill timing in limit orders](https://arxiv.org/abs/2612.12087) [paper]: toxic and favourable fills of simulated
  touch orders, modelled as competing risks, with an uninformed baseline. **Also very close.**
- Albers et al. (2021), [Fragmentation, price formation and cross-impact in Bitcoin markets](https://arxiv.org/abs/2108.09750) [paper]: an *unconditional* return model used as cancel rule, live on Bybit. This is our baseline.
- Moallemi, Yuan (2016), [A model for queue position valuation](https://moallemi.com/ciamac/papers/queue-value-2016.pdf) [paper]: order value = fill probability × (spread earned − adverse selection); queue position is worth up to the order of the spread.
- Lehalle, Mounjid (2017), [Limit order strategic placement](https://arxiv.org/abs/1610.00261) [paper]: imbalance-driven cancelling loses its value with latency.
- Cartea, Donnelly, Jaimungal (2018), [Enhancing trading strategies with order book signals](https://doi.org/10.1080/1350486x.2018.1434009) [abstract]; Fabre, Ragel (2023), [fill probabilities and clean-up cost](https://arxiv.org/abs/2307.04863) [excerpt].

**3. What is different.** The idea that fills are adversely selected, and training on filled orders, are both known; **no
novelty is claimed for them.** We did not find the controlled comparison: only the target differs, and the market is an altcoin
perpetual quoted one tick wide whose half-spread exceeds the maker fee. That is an empirical result, not a method.

**4. Model.** Both models are written for the buy side; sell-side rows enter with Odd features negated.

$$M_U:\thickspace  V_U(x) = \tfrac{\alpha}{2} - m + E[\thinspace r_{10}\mid x\thinspace ] \qquad\qquad M_F:\thickspace  V_F(x) = E[\thinspace k \mid x,\ \text{filled}\thinspace ]$$

- $M_F$ is trained on fills of always-quoting probe orders (position limit off for label generation only). The inputs of
  fill $i$ are the newest features available at $t_i-\delta$, the last moment at which a cancel could still have arrived.
- $M_U$ is trained on all grid rows, filled or not. It has far more data; that is a real advantage of the method and is left in.
- $k$ is net of the fee. The strategy's model target `fill_markout_bps` is gross, that is $k+m$; for $M_U$ it is $\alpha/2 + E[r_{10}\mid x]$.
- **Rule, identical for both:** quote a side at the touch while $V(x) \ge \theta$, otherwise pull. Same hysteresis, order
  size, inventory limit and exits.

**5. Data.** ADA only for the primary test. DOGE is run as a secondary result with a 0.4 bps maker *rebate* (market-maker tier 2), because at
the base fee it cannot pay (1.6).

**6. Protocol.** Each policy is a separate simulator run; dropping fills from the naive run would keep queue
positions that the policy never had. $\theta$ is set on validation so that each model keeps 30% of the naive fill count
(primary), and 15% and 60% (secondary), by count only, never by profit. Then it is frozen.

**7. Baselines.** (B0) `naive_maker`, always quoting. (B1) imbalance filter: quote while signed `ImbL1` is at least a
threshold matched to the same fill count. (B2, **the one that counts**) $M_U$. Diagnostic: $M_U$ trained on as many rows as $M_F$,
to separate the effect of the target from that of sample size.

**8. Statistical test.** $\Delta = \bar k_F - \bar k_U$, the difference in mean net markout per fill at matched count. One-sided
stationary bootstrap over 1-minute bins, both policies resampled together, mean block at least 30 minutes. Holm family of 1.3.
**Power is limited:** with a markout standard deviation of 6 bps (an assumption) and independent samples, detecting 0.2 bps with 80% probability at the strictest Holm
step takes about 17,000 fills per policy. "Inconclusive" is therefore a likely outcome and must be reported as such.

**9. Execution feasibility.** Passive, inside exchange limits; one dot product per decision. The weak points are queue
position (we join at the back; the literature finds the profitable orders at the front) and cancel latency.

**10. Rejection criteria.** H2 is supported only if **all** hold on the final test:
1. Holm-adjusted $p < 0.05$.
2. $\Delta \ge 0.2$ bps per fill.
3. $\Delta > 0$ on at least 4 of the 6 days.
4. $\Delta > 0$ in each sensitivity run: `sim.cancel_ahead_frac` = 0.5; 165 ms each way; both together.
5. Fill counts of the two policies differ by at most 25%, or the better policy also has more fills. Otherwise inconclusive.

Separate conditions for *using* $M_F$, whatever the verdict on H2: its mean net markout is above that of the imbalance filter at
the same count, and the 95% interval of its net PnL after fees, funding and exits lies above zero. **Support for H2 is not a claim that the strategy makes money.**

**Result (2026-12-17): rejected.** See the table and notes below.

| Policy (30% of naive fills) | Fills | Net markout, bps per fill | Net PnL per day, USDT | Days positive |
|---|---|---|---|---|
| Naive | 24098 | -3.85 | -59.3 | – |
| Imbalance filter | 8173 | -3.96 | -1.1 | 1/6 |
| $M_U$ | 9068 | -3.78 | -20.3 | 0/6 |
| $M_F$ | 7045 | -3.78 | -7.4 | 2/6 |

Final test, 2026-12-09 to 12-14, ADA, 100 ms. Thresholds were frozen on validation; on the test days they gave different counts per policy. Net markout is measured 10 s after each fill; net PnL also carries the inventory between fills, marked to market, so the two can differ in sign (the imbalance filter loses 3.96 bps per fill at 10 s but only 6.5 USDT over six days).

- Validation (gate 1): $\Delta$ = +0.313 bps (90%: +0.003, +0.641), p = 0.058, fills 11621 vs 11586: passed.
- Test: $\Delta$ = +0.005 bps (90%: -0.130, +0.140), p raw 0.488 / Holm 1.000, positive on 3/6 days.
- Sensitivity: cancel_ahead -0.165 bps (13280 vs 20417 fills); lat165 -0.023 bps (7267 vs 9672 fills); both -0.120 bps (13489 vs 21520 fills).
- Secondary shares: 15% +0.407 bps (p 0.007, 2402 vs 3693 fills); 60% -0.030 bps.
- **Verdict: rejected** (upper end of the 90% interval is below the smallest useful effect).
- Use of $M_F$: better than the imbalance filter by +0.182 bps per fill, but net PnL -44.7 USDT over 6 days, 95% interval (-102.4, +13.1): **not allowed**. Every policy loses money after fees on the test days.

---

## 4. H3: Latent price dislocation

**1. Hypothesis.** With a large tick, the follower's mid is a coarse reading of an efficient price that moves continuously. BTC, whose tick
is about 370 times finer in relative terms, reveals part of that price. The gap between a BTC-implied fair value and the follower's mid
predicts (**H3a**) the follower's return and (**H3b**) the markout of its resting quotes, and (**H3c**) the effect is larger for
ADA than for DOGE. Predicted coefficient of `Disloc60s`: positive.

**2. Related work.**
- Robert, Rosenbaum (2011), [uncertainty zones](https://doi.org/10.1093/jjfinec/nbq023) [abstract]; Delattre, Robert, Rosenbaum (2013), [Estimating the efficient price from the order flow](https://arxiv.org/abs/1301.3114) [paper];
  Bonart, Lillo (2016), [A continuous and efficient fundamental price on the discrete order book grid](https://arxiv.org/abs/1608.00756) [paper]: the latent price of large-tick assets, which can lie outside the quotes.
- Bieganowski, Ślepaczuk (2026), [Explainable patterns in cryptocurrency microstructure](https://arxiv.org/abs/2602.00776) [paper]: for a large-tick crypto spot pair, the mid of its finer-tick perpetual has correlation 0.94 with the spot
  book's imbalance. **Closest precursor**, and the main threat to H3: imbalance may already contain the latent price.
- Hasbrouck (1995), [One security, many markets](https://doi.org/10.1111/j.1540-6261.1995.tb04054.x) [abstract]; Hagströmer (2021), [Bias in the effective bid-ask spread](https://doi.org/10.1016/j.jfineco.2021.04.018) [abstract]: common efficient price; bias of the discrete mid.
- Huth, Abergel (2011), [High frequency lead/lag relationships](https://arxiv.org/abs/1111.7103) [paper]: liquid assets lead; about 60% accuracy for the laggard's next move, not profitable with market orders. *Against H3c*: tick size plays no direct role.
- Cont, Cucuringu, Zhang (2023), [Cross-impact of order flow imbalance](https://arxiv.org/abs/2112.13213) [abstract]: lagged cross-asset flow helps forecasts and decays fast.
- Anderson (2023), [Bitcoin versus Cardano lead-lag](https://doi.org/10.21511/imfi.20(1).2023.15) [abstract]: BTC leads ADA by 16 to 118 s in 2019 to 2021, shrinking. *Against*: Long, [Southampton thesis](https://eprints.soton.ac.uk/504578/1/Final_Thesis_for_archive.pdf) [excerpt]: at tick level BTC often lags.
- Budish, Cramton, Shim (2015), [The high-frequency trading arms race](https://doi.org/10.1093/qje/qjv027) [abstract]; Foucault, Kozhan, Tham (2016), [Toxic arbitrage](https://doi.org/10.1093/rfs/hhw103) [abstract]: stale quotes are picked off after a correlated asset moves.

**3. What is different.** Nothing in the mechanism; the novelty claim is **withdrawn**. Open question: does a BTC-implied gap add anything on
ADA and DOGE once imbalance, micro-price and recent BTC returns are known?

**4. Model.** With $y = \ln M^{\text{own}} - \beta \ln P^{\text{BTC}}$, $\beta = 1$, and a 60 s exponential average,

$$D_{60} = 10^4\left(\overline{y}^{\thinspace 60\mathrm{s}} - y\right) = \underbrace{10^4\left(\overline{\ln M}-\ln M\right)}_{\text{OwnDev}_{60}} + \beta\thinspace \underbrace{10^4\left(\ln P - \overline{\ln P}\right)}_{\text{LeadDev}_{60}}$$

**The split exposes a trap.** One part of the signal is the follower's own deviation from its recent average, so $D_{60}$ can "predict" through plain
reversal of the follower's mid, without any information from BTC. $\text{OwnDev}_{60}$ therefore belongs in the baseline. It is computed in research
code from the same mids and is not a live feature. What remains for $D_{60}$ to add is BTC's part.

**5. Data.** ADA primary; DOGE for H3c; BTC mid and trades from the same venue, so both clocks are the same matching-engine clock.

**6. Protocol.** H3a: section 1, $h$ = 10 s, 1 s grid. H3b: the probe fills of H2 with target $k_i$, inputs at $t_i-\delta$, all features signed by side.
`Disloc60s` was chosen over `Disloc600s` in advance: over ten minutes ADA's own moves are expected to swamp a gap of one tick.
Secondary: $h$ = 1, 5, 30, 60 s; DOGE; `Disloc600s`; roles of BTC and ADA swapped.

**7. Baselines.** (B0) zero forecast. (B1) own-book features only. (B2, **the one that counts**) all features except `Disloc60s` and
`Disloc600s`, plus $\text{OwnDev}_{60}$. B2 contains BTC's 1 s and 10 s returns and flow. For H3a only the Odd features; for H3b also the Even ones and an intercept.

**8. Statistical test.** Clark-West, B2 against B2 + `Disloc60s`, for H3a on grid rows and for H3b on fills in time order (at least 20 lags). Both are in the Holm family.
**H3c is descriptive:** two followers cannot establish a cross-sectional law, so no p-value is given. We only report whether $\Delta R^2$ is larger for ADA than for DOGE.

**9. Execution feasibility.** Taking liquidity on the gap needs 19.3 bps on ADA, and faster traders are co-located. The only use is to pull a quote before it is hit. BTC's move,
our feed latency and the cancel must all fit before the fill, which is why inputs stop at $t_i-\delta$.

**10. Rejection criteria.** H3a and H3b are judged separately. Each is supported only if **all** hold on the final test:
1. Holm-adjusted $p < 0.05$.
2. The coefficient of `Disloc60s` is positive.
3. $\Delta R^2 \ge \Delta_{\min}$, with $\sigma_y$ of the respective target.
4. $\Delta R^2 > 0$ on at least 5 of 6 days (H3a), 4 of 6 days (H3b).
5. $\Delta R^2 > 0$ also at 165 ms each way.
6. Placebo: with BTC prices taken from one hour earlier, $\Delta R^2$ is below a quarter of the real one.

H3c: if $\Delta R^2$ is not larger for ADA than for DOGE, the tick-size claim is dropped. If it is larger, the wording is "consistent with", never "shows".

**Result (2026-12-17): H3a rejected, H3b rejected**, both at gate 1 on validation, where the added feature made the ADA forecast worse (−.000737). On the test days the same frozen models show a clear improvement (H3a +.000976, 6/6 days, placebo −.008936; H3b +.000888). Under 1.5 a gate-1 failure cannot be revived by the test: the sign flip between two adjacent periods is itself evidence that the effect is unstable. A new variant needs new data. H3c: on the test days ADA's ΔR² exceeds DOGE's (−.000250); on validation both were negative. "Consistent with" a tick-size effect on the test days only; no claim is made.

| | $\sigma_y$, $\Delta_{\min}$ | Coefficient | $\Delta R^2$ (90% interval) | $p$ raw / Holm | Days positive | 165 ms | Placebo | Verdict |
|---|---|---|---|---|---|---|---|---|
| H3a ADA, validation | 5.78 bps, 0.000468 | +0.184 | −.000737 (−.001551, +.000199) | 0.504 | 2/4 | −.000720 | −.005077 | gate 1 failed |
| H3a ADA, final test |  | +0.184 | +.000976 (+.000507, +.001433) | <0.001 | 6/6 | +.001030 | −.008936 | **rejected** (gate 1); p Holm 1 |
| H3b ADA, validation | 10.34 bps, 0.000146 | +0.297 | −.000423 (−.000912, −.000064) | 0.748 | 2/4 | +.000009 | not computed | gate 1 failed (exploratory, see change log) |
| H3b ADA, final test |  | +0.297 | +.000888 (+.000217, +.001154) | 0.031 | 5/6 | +.000362 | not computed | **rejected** (gate 1); p Holm 1 |
| H3c DOGE, descriptive | 5.65 bps, 0.000489 | +0.150 | −.000250 (−.000733, +.000263) | 0.259 | 2/6 | −.000270 | −.001384 | descriptive (test days) |

---

## 5. What these tests cannot show

- **Twenty days are one market regime.** Support means "in this period", not "in general".
- **Six test days say little about profit.** The standard error of an annualised Sharpe ratio from six days is about 8. The tests above
  rest on many forecasts or fills, which are more numerous but not independent; the block bootstrap and the day counts address that only in part.
- **Fills are simulated.** H2 and H3b inherit the queue assumption. Only live or paper fills can confirm them.
- **100 ms snapshots** hide faster effects and the order of events inside a batch.

## 6. Statistical sources

Clark, West (2007), [Approximately normal tests for equal predictive accuracy in nested models](https://doi.org/10.1016/j.jeconom.2006.05.023) [paper, in part, conference version] ·
Newey, West (1987), [covariance matrix](https://doi.org/10.2307/1913610) [abstract] · Politis, Romano (1994), [The stationary bootstrap](https://doi.org/10.1080/01621459.1994.10476870) [abstract] ·
Holm (1979), *A simple sequentially rejective multiple test procedure*, Scand. J. Statistics 6 [record] · Benjamini, Hochberg (1995), [Controlling the false discovery rate](https://doi.org/10.1111/j.2517-6161.1995.tb02031.x) [abstract] ·
Bailey, López de Prado (2014), [The deflated Sharpe ratio](https://doi.org/10.3905/jpm.2014.40.5.094) [paper] · Dayri, Rosenbaum (2012), [Large tick assets: implicit spread and optimal tick size](https://arxiv.org/abs/1207.6325) [paper]

## Change log

| Date | Change | Reason | Data seen by then |
|---|---|---|---|
| 2026-12-16 | First version | | none for H1 to H3 |
| 2026-12-17 | Probe runs (simulated fills for H2 and H3b) now run with allocator suspensions off. Before, the allocator stopped the losing probe for most of the time (2,093 instead of about 40,700 ADA fills on validation), so it was not the always-quoting probe of section 3.4. **H3b gate 1 had already been evaluated on the defective probe** (100 ms: delta R2 +0.0026, p = 0.23, fail; 165 ms: negative). That outcome is reported next to the corrected one; because the corrected evaluation came after seeing it, H3b counts as exploratory whatever the corrected result | Defect in label generation | H3b validation result on defective fills; H1 and H3a validation results (unaffected, they use no fills) |
| 2026-12-17 | A leader without trades counts as silent after 60 s instead of 5 s. BTC is recorded as trades only, and 5 s made 10.6% of training rows invalid, against the 5% allowed in 1.5. The longest gap between BTC trades in the training days is 34 s | Data quality, validity check of 1.5 | row validity and trade times only; no forecast, return or fill statistics |
| 2026-12-17 | How the conditions of section 10 map to the verdicts of 1.5, fixed in `research/experiments/final.py` before the test period is opened. *Robustness* conditions, whose failure means **rejected**: days positive and 165 ms (H1, H3a, H3b), placebo (H3a), days positive and sensitivity runs (H2). Failing only Holm, the coefficient sign or the minimum effect means **inconclusive**, unless the upper end of the 90% interval is below the minimum effect (**rejected**). H2 fill counts outside the 25% rule turn "supported" into inconclusive. The H3b placebo is not computed: H3b failed gate 1 and is rejected whatever the placebo shows | 1.5 says "a robustness condition fails" without listing which | validation results of H1, H3a, H3b; H2 calibration fill counts (no H2 markout comparison yet); no test data |
| 2026-12-17 | The 95% interval of M_F's net PnL (condition for *using* M_F, section 3.10) is computed from hourly net PnL (stationary bootstrap, data-driven block length, mean times the number of hours), not from daily PnL: six daily values are too few for any interval, and the bootstrap refuses fewer than 10 | Method detail the pre-registration left open | H2 gate 1 on validation (M_F minus M_U +0.31 bps at the primary count; M_F net PnL -46 USDT, hourly interval -130 to +35); no test data |
| 2026-12-16 | RPI handling refers to the contract instead of restating it; gross and net markout clarified; formula notation. No hypothesis, test, threshold or criterion changed | Clarity | none for H1 to H3 |

# Research survey: which strategies, and why

For an engineer joining the project. It explains what each candidate approach assumes, what it would have to earn here, and
why it was adopted, kept for offline screening, or rejected. The three ideas that we test formally are in [hypotheses.md](hypotheses.md).
Written 2026-12-16, before any strategy result existed. Verdicts rest on arithmetic and literature, not on our own backtests.

**Constraints that decide most verdicts**

- One laptop. Measured application round trip to Bybit: 211 ms at best, about 330 ms at the median.
- Bybit linear perpetuals, with a history of 100 ms book snapshots (200 levels) and all trades for 20 days.
- Base-tier fees: maker 2 bps, taker 5.5 bps.
- One tick, which is usually the spread, is worth 8.3 bps on ADA, 2.3 bps on DOGE and 0.02 bps on BTC.

## 1. Summary

**Use** = part of the system. **Screen** = test offline first. **Reject** = not now, for the stated reason.

| # | Approach | Verdict | Deciding reason |
|---|---|---|---|
| 1 | HFT as a latency race | **Reject** | Competitors are co-located; we react in hundreds of milliseconds |
| 2 | Statistical arbitrage | **Screen** | Four fee payments and two spreads per round trip |
| 3 | Market making | **Use**, ADA first | The only style whose spread income exceeds its fee here |
| 4 | Microstructure models | **Use** as fair value and features | Explain *when* a passive fill is bad |
| 5 | Order book imbalance | **Use** as a quote filter | Strongest known short-horizon predictor; too small to pay taker fees |
| 6 | Mean reversion | **Screen** | Mostly bounce inside the spread, which only makers can collect |
| 7 | Momentum | **Screen** | Short horizons do not cover costs; long horizons cannot be tested on 20 days |
| 8 | Order flow | **Use** as features | Explains price moves well, predicts them only briefly |
| 9 | Liquidity provision / consumption | **Use** provision; consume only to cut risk | Fee arithmetic, section 2 |
| 10 | Volatility forecasting | **Use** | Predictable, and needed for sizing and circuit breakers |
| 11 | Execution optimisation | **Use** passive-first; reject schedules | Our orders are far too small to have an impact worth scheduling |
| 12 | Statistical signal processing | **Use** exponential averages | Cheap, causal, sufficient |
| 13 | Online learning | **Screen** | Useful for drift; unsafe without limits |
| 14 | Reinforcement learning | **Reject** | Would learn the errors of our simulator |
| 15 | Portfolio optimisation | **Reject** beyond caps and netting | Two traded, highly correlated assets |
| 16 | Regime detection | **Use** simple rules; screen HMM | Decides when *not* to trade |

## 2. What each style must earn

Let $\alpha$ be the spread (one tick), $m$ the maker and $k$ the taker fee. The figures are the gross move of the **mid** in our favour
that a round trip needs to break even, in bps.

| Round trip | Formula | ADA (8.29) | DOGE (2.25) | BTC (0.022) |
|---|---|---|---|---|
| Taker in, taker out | $\alpha + 2k$ | 19.3 | 13.3 | 11.0 |
| Maker one way, taker the other | $m + k$ | 7.5 | 7.5 | 7.5 |
| Maker in, maker out | $2m - \alpha$ | **−4.3** | 1.8 | 4.0 |
| *One passive fill* | $m - \alpha/2$ | **−2.15** | 0.88 | 1.99 |

A negative figure is a budget: on ADA a passive fill may lose up to 2.15 bps of mid to adverse selection and still break even. In the simplest picture, where the mid
moves one tick or not at all, the fill earns +2.15 bps if the level holds and −6.15 bps if it breaks. So

$$P(\text{adverse tick}) - P(\text{favourable tick}) \thickspace <\thickspace  \tfrac12 - \tfrac{m}{\alpha} \thickspace =\thickspace  0.26 \text{ on ADA}, \quad \text{negative on DOGE and BTC.}$$

What follows:

- **Average passive making is conceivable on ADA only.** DOGE needs a favourable drift, or a rebate. Bybit's market-maker programme pays altcoin makers 0.2 to 0.6 bps; at 0.4 bps the DOGE limit becomes +0.68. That is a scenario, not our account.
- **Taking liquidity** needs 11 to 19 bps. For scale: at 5% daily volatility (an assumption) ADA moves about 5 bps in 10 s and 13 bps in a minute, so a 10 s signal would need to foresee more than the typical move.
- VIP 1 (maker 1.8, taker 4.0 bps) lowers the taker figures to 16.3, 10.3 and 8.0. No verdict changes.
- Funding matters only for positions held through a funding time.

**First test to run.** Dayri and Rosenbaum (2012) turn this into a measurement: $\hat\eta = N_c/(2N_a)$, with $N_c$ one-tick price changes that continue the previous one and $N_a$ those that
reverse it. The average passive fill earns $\alpha/2 - \eta\alpha$ before fees, so average making needs $\eta < 0.259$ on ADA. It takes minutes, needs no simulator, and
uses training days only. It averages over all queue positions while we join at the back, so a pass is necessary, not sufficient.

## 3. What live experiments have found

Published live experiments are rare and worth more than backtests. Three come from one group, on crypto perpetuals.

| Study | Finding | Meaning for us |
|---|---|---|
| Albers et al. (2025), *The market maker's dilemma* | 232,897 minimum-size BTC orders on Binance. Orders that fill easily have poor returns afterwards. Net per round trip, **with** a 0.5 bp rebate per leg: naive maker −0.43 bps, imbalance makers −0.47 and −0.49, imbalance taker −1.96. A selective model reached +0.71 bps on 654 trades at one of several thresholds; the authors call it "likely not scalable" | Expect naive making to lose. Expect small effects. Count every threshold tried |
| Albers et al. (2025), *The good, the bad, and latency* | Over 3 million Bybit orders. 1.35% of marketable orders miss their price, mostly those that would have been profitable | Random or zero failure in a backtest is biased. Our simulator's "execute against the *next* book" is right |
| Albers et al. (2021), *Fragmentation, price formation and cross-impact* | Live Bybit BTC maker, quotes cancelled on a return forecast: −4.47 bps per round trip before 5 bps of rebates, +0.53 after | The profit was the rebate. We pay a fee instead |

## 4. Venue facts

- **Location.** Bybit moved its matching engine from AWS Singapore to **AWS Tokyo (apne1-az4) on 2026-11-12** (banner on its API documentation). Our 20 days all lie after the move. Older latency papers describe Singapore.
- **Feeds.** Linear book streams: level 1 every 10 ms, 50 levels every 20 ms, 200 levels every 100 ms. The archive is the slowest one, so backtests cannot show what the faster ones are worth. Binary (SBE) best-quote and 50-level feeds for futures exist since late 2025, and binary order entry since June 2026.
- **RPI orders** (retail price improvement) are missing from the public book, and API orders match them only if they opt in (`rpiTakerAccess`). They rank behind all normal orders *at the same price*. So an RPI print at our price implies that a normal order resting there would already have been filled.

---

## 5. The approaches

Every unbiased test uses the split, latency, placebo and multiplicity rules of [hypotheses.md, section 1](hypotheses.md). "Test" below names only what is specific to the approach.

### 5.1 HFT as a latency race: reject

- **Principle.** Hit a stale quote before its owner cancels it. Expected gain per attempt $= P(\text{win})\thinspace (|\hat p - q| - k) - P(\text{lose})\thinspace c$, with $\hat p$ the fair price, $q$ the stale quote and $c$ the cost of failing. The price uncertainty of a reaction time $\tau$ is $\sigma\sqrt{\tau}$: about 1 bp on ADA for 0.33 s, against 0.1 bp for 5 ms.
- **Advantages.** Low directional risk, high turnover.
- **Weaknesses.** Winner takes all. In UK stocks, races occur about once a minute per symbol and are decided in 5 to 10 µs (Aquilina et al. 2022).
- **Data / compute.** Event-level data from several venues; co-location, possibly special hardware.
- **Latency.** It *is* the strategy.
- **Suits.** Volatile markets with fragmented, slow or fee-protected venues.
- **Test.** Only live: history does not show who would have won.
- **Verdict.** Reject. The lesson we keep is defensive: our own resting quotes are the stale quotes (Budish et al. 2015).

### 5.2 Statistical arbitrage: screen

- **Principle.** A combination of prices is stationary: $z = \ln P_A - \beta \ln P_B$, $\thickspace dz = \kappa(\mu - z)\thinspace dt + \sigma\thinspace dW$, half-life $\ln 2/\kappa$. Trade when $|z-\mu|$ exceeds costs.
- **Advantages.** Little market exposure; the relation is testable (Engle and Granger 1987).
- **Weaknesses.** $\beta$ drifts, relations break, and one leg may fill without the other. ADA against DOGE costs 19.3 + 13.3 = **32.6 bps** per unit of each leg with taker orders. Equity versions earned well historically (Gatev et al. 2006) but weakened after about 2002 (Avellaneda and Lee 2010). On 26 Binance coins pairs strategies underperformed benchmarks; 5-minute trading did much better than daily, yet results were sensitive to costs and execution (Fil and Krištoufek 2020).
- **Data / compute.** Synchronised mids; trivial.
- **Latency.** Low importance at holding times of minutes to hours.
- **Suits.** Range-bound markets with stable correlation.
- **Test.** Choose pairs and $\beta$ on training days only. Count all pairs tried. Model both legs with their own fills.
- **Verdict.** Screen. Hours-long half-lives give few independent trades in 20 days. The useful part, the gap between leader and follower, is tested as H3 to improve *quotes*.

### 5.3 Market making: use, ADA first

- **Principle.** Earn the spread, control inventory $q$. Avellaneda and Stoikov (2008), with risk aversion $\gamma$, horizon $T$ and fill intensity $A e^{-\kappa\delta}$ at distance $\delta$:

$$\text{reservation price } r = s - q\gamma\sigma^2(T-t), \qquad \text{total spread} = \gamma\sigma^2(T-t) + \tfrac{2}{\gamma}\ln\left(1+\tfrac{\gamma}{\kappa}\right)$$

  Guéant et al. (2013) give the stationary version with inventory limits. With a one-tick spread the optimal *distance* is meaningless: the choice is whether to quote each side at the touch. We keep the inventory shift and replace the rest by
  "quote if $\alpha/2 - m + E[\Delta\text{mid}\mid x,\text{fill}] - \text{inventory penalty} \ge \theta$".
- **Advantages.** The spread pays us; works without a directional view.
- **Weaknesses.** The classic models assume fills independent of the next move. In fact $E[\Delta\text{mid}\mid\text{fill}] < 0$ (DeLise 2024). Inventory grows in trends. Queue position is worth up to the order of one spread (Moallemi and Yuan 2016) and we join at the back.
- **Data / compute.** Book and trades with a queue model; one dot product per decision.
- **Latency.** High. Cancelling on imbalance loses its value as latency grows (Lehalle and Mounjid 2017).
- **Suits.** Large tick, two-way flow, moderate volatility. Not trends, news or thin books.
- **Test.** Event-driven simulation from the back of the queue, with sweeps over cancellation assumption and latency; net markout per fill beside PnL.
- **Verdict.** Use. Naive making is the baseline to beat. H2 tests the fill-conditional version.

### 5.4 Microstructure models: use as fair value and features

- **Principle.** Quotes reflect information and discreteness. In Glosten and Milgrom (1985) the ask equals $E[V \mid \text{a buy arrives}]$, so the spread pays for informed flow. With a large tick, a continuous efficient price hides behind the grid (Robert and Rosenbaum 2011; Delattre et al. 2013; Bonart and Lillo 2016). The queue-reactive model (Huang et al. 2013) lets order rates depend on queue sizes.
- **Advantages.** Explains *why* a fill is bad; few parameters.
- **Weaknesses.** Simplified. Queue models need order-level data for calibration, while we see 100 ms aggregates.
- **Data / compute.** Book and trades; $O(1)$ per update for features, offline fitting for models.
- **Latency.** The fair value is only as fresh as the feed.
- **Suits.** Large-tick assets: ADA above all.
- **Test.** Compare fair-value estimates by how well they predict the later mid, always against the micro-price.
- **Verdict.** Use. H3 asks whether BTC adds to this fair value.

### 5.5 Order book imbalance: use as a quote filter

- **Principle.** $I = \dfrac{q_b - q_a}{q_b + q_a}$. The thinner side tends to be consumed first. The micro-price (Stoikov 2018) is the expected mid after many future mid moves, given $I$ and the spread; our feature uses the simple weighted mid $(q_b P_a + q_a P_b)/(q_b+q_a)$.
- **Advantages.** Strongest and most replicated short-horizon predictor, clearly stronger for large-tick assets (Gould and Bonart 2015; Bieganowski and Ślepaczuk 2026).
- **Weaknesses.** Everybody uses it. The good side of the book is where a fill is least likely. It can be spoofed. Both live imbalance makers of section 3 lost.
- **Data / compute.** Best level or a few levels; $O(1)$.
- **Latency.** High: value decays within seconds.
- **Suits.** One-tick spread, calm flow.
- **Test.** Label starts after our reaction time. Hit rate alone is misleading: report bps after costs.
- **Verdict.** Use as filter and as the baseline that every new signal must beat.

### 5.6 Mean reversion: screen

- **Principle.** $E[r_{t,t+h} \mid r_{t-h,t}] = -\rho\thinspace  r_{t-h,t}$. Part of it is payment for supplying liquidity, larger when volatility is high (Nagel 2012).
- **Advantages.** Natural partner of passive quoting.
- **Weaknesses.** On a large tick the mid flips between two values. That looks like reversal, yet it lies inside the spread and cannot be taken. Losses are rare and large, when a move does not revert.
- **Data / compute.** Mids; trivial.
- **Latency.** Medium to high, shrinking with the horizon.
- **Suits.** Ranges without news.
- **Test.** Use mids, never trade prices (bid-ask bounce creates false reversal). Charge the real entry price.
- **Verdict.** Screen as a regime flag and inside the maker; not as a taker.

### 5.7 Momentum: screen

- **Principle.** $\text{position} \propto \operatorname{sign}(r_{t-L,t})/\hat\sigma_t$. Documented at 1 to 12 months across 58 liquid futures (Moskowitz et al. 2012); intraday versions exist for equities (Gao et al. 2018) and crypto (Wen et al. 2022).
- **Advantages.** Simple; gains in large moves, when makers lose.
- **Weaknesses.** Costs at short horizons, reversals at turning points, easily over-fitted look-back.
- **Data / compute.** Mids or bars; trivial. Long horizons need years of data.
- **Latency.** Low for hours, high for seconds.
- **Suits.** Trends, news, liquidation cascades.
- **Test.** Fix the look-back grid in advance and count it. 20 days contain 20 independent daily observations: too few.
- **Verdict.** Screen. Its best role here is a warning to the maker: do not quote against a strong move.

### 5.8 Order flow: use as features

- **Principle.** Order-flow imbalance (OFI) sums signed changes of size at the best quotes. $\Delta P = \beta\thinspace \text{OFI} + \varepsilon$, with $\beta$ inversely proportional to depth (Cont, Kukanov and Stoikov 2014). Multi-level versions add deeper queues (Xu et al. 2019).
- **Advantages.** Covers limit orders, cancellations and trades in one number.
- **Weaknesses.** The high $R^2$ in the literature is **contemporaneous**: it explains the move, it does not forecast it. Lagged cross-asset flow does forecast, but decays quickly (Cont et al. 2023).
- **Data / compute.** Successive book states; $O(\text{levels})$. From 100 ms snapshots, flow that cancels out within a batch is lost.
- **Latency.** High.
- **Suits.** Liquid, active periods.
- **Test.** Keep predictive and contemporaneous fits strictly apart.
- **Verdict.** Use. H1 asks whether movements of deeper liquidity add anything.

### 5.9 Liquidity provision and consumption: provide; consume only to cut risk

- **Principle.** Per order, with $\Delta$ the later mid move in our favour:

$$\text{EV}_{\text{passive}} = P_{\text{fill}}\left(\tfrac{\alpha}{2} - m + E[\Delta\mid\text{fill}]\right) - (1-P_{\text{fill}})\thinspace C_{\text{miss}}, \qquad \text{EV}_{\text{aggressive}} = E[\Delta] - \tfrac{\alpha}{2} - k$$

- **Advantages.** Passive earns the spread. Aggressive gives certainty.
- **Weaknesses.** $P_{\text{fill}}$ and $E[\Delta\mid\text{fill}]$ are negatively related (Albers et al. 2025), so maximising fill probability maximises bad fills.
- **Data / compute.** Simulated or live fills; a fill model is optional (Maglaras et al. 2022; Arroyo et al. 2023; Lokin and Yu 2024).
- **Latency.** High for both.
- **Suits.** Provision in calm markets; consumption when risk must go.
- **Test.** Judge fill probability and markout *together*.
- **Verdict.** Provide. Cross the spread only to reduce a position that breaches a limit or whose expected loss exceeds $\alpha/2 + k$ (9.6 bps on ADA).

### 5.10 Volatility forecasting: use

- **Principle.** Volatility clusters. EWMA: $\hat\sigma_t^2 = \lambda\hat\sigma_{t-1}^2 + (1-\lambda) r_t^2$. HAR (Corsi 2009): $RV_{t+1} = b_0 + b_1 RV_t^{\text{day}} + b_2 RV_t^{\text{week}} + b_3 RV_t^{\text{month}} + \varepsilon$.
- **Advantages.** Far more predictable than returns. Simple models are hard to beat on exchange rates, less so on a stock, where leverage effects help (Hansen and Lunde 2005).
- **Weaknesses.** No direction, so no profit by itself. Reacts after jumps. On a large tick, mid returns at short intervals mostly measure the grid.
- **Data / compute.** Mids; $O(1)$.
- **Latency.** Low.
- **Suits.** All markets.
- **Test.** QLIKE loss against realised volatility from coarser sampling; compare with the plain EWMA.
- **Verdict.** Use for inventory penalty, sizing and breakers. HAR needs months of data, so it is not for this sample.

### 5.11 Execution optimisation: passive-first, no schedules

- **Principle.** Almgren and Chriss (2001) trade impact against risk: $x(t) = X\thinspace \dfrac{\sinh(\kappa(T-t))}{\sinh(\kappa T)}$, $\thickspace \kappa \approx \sqrt{\lambda\sigma^2/\eta_{\text{imp}}}$, with risk aversion $\lambda$ and temporary impact $\eta_{\text{imp}}$.
- **Advantages.** Essential for large orders; gives benchmarks such as arrival price.
- **Weaknesses.** Impact parameters cannot be estimated from public data without own trades.
- **Data / compute.** Own executions; trivial.
- **Latency.** Low for schedules, high for order placement.
- **Suits.** Orders that are large relative to displayed depth.
- **Test.** Implementation shortfall against arrival mid, including orders that never filled.
- **Verdict.** With orders of 50 to 250 USDT there is nothing to schedule. Use the small version: join, wait, then cross with a price limit if risk requires it.

### 5.12 Statistical signal processing: use exponential averages

- **Principle.** State $x_{t+1} = x_t + w_t$, observation $y_t = x_t + v_t$. The Kalman (1960) filter updates $\hat x_t = \hat x_{t-1} + K_t(y_t - \hat x_{t-1})$. For this model $K_t$ converges to a constant, which is an exponential average.
- **Advantages.** Causal, cheap, states its uncertainty. Elliott et al. (2005) apply it to pair spreads.
- **Weaknesses.** Assumes Gaussian noise, while tick noise is discrete and heavy-tailed. Filters lag. Smoothers and centred wavelets use the future: a classic source of false results.
- **Data / compute.** Any series; $O(1)$ per update.
- **Latency.** The filter's own lag usually exceeds the computing time by far.
- **Suits.** Slowly varying quantities such as the basis between two coins.
- **Test.** One-sided filters only; must beat an EWMA.
- **Verdict.** Use. All decays are in exchange time. A fitted noise model has to earn its place.

### 5.13 Online learning: screen

- **Principle.** Update after each outcome: $w_{t+1} = w_t - \eta_t\nabla\ell_t(w_t)$. For convex losses the regret against the best fixed $w$ grows like $\sqrt{T}$ (Zinkevich 2003); for autoregressive forecasts see Anava et al. (2013).
- **Advantages.** Follows drift without refitting.
- **Weaknesses.** The guarantee is relative to a fixed model and says nothing about profit. Outcomes arrive $h$ seconds late. One bad data burst can corrupt the weights. Behaviour is hard to reproduce.
- **Data / compute.** A stream; $O(d)$ to $O(d^2)$ per step.
- **Latency.** Low, if updates run outside the decision path.
- **Suits.** Gradual drift, not jumps.
- **Test.** Strict order: predict, then learn, with labels delayed by $h$. Compare with a daily refit.
- **Verdict.** Screen offline. In production: versioned model files, and never an automatic change of risk limits.

### 5.14 Reinforcement learning: reject

- **Principle.** Learn $Q(s,a) = E[R + \gamma \max_{a'} Q(s',a')]$ by interaction. Applied to execution (Nevmyvaka et al. 2006) and market making (Spooner et al. 2018; Ganesh et al. 2019).
- **Advantages.** Handles inventory and waiting in one objective.
- **Weaknesses.** Needs far more experience than 20 days, and a simulator that answers our actions. Ours replays history, with an assumed queue and no impact. A learner exploits exactly those gaps. Results vary with the random seed and are hard to explain.
- **Data / compute.** Very large; GPU useful.
- **Latency.** Inference is fine, training is not.
- **Suits.** Large firms with realistic simulators or live exploration budgets.
- **Test.** Several seeds, a simulator variant not used in training, and a simple rule as baseline.
- **Verdict.** Reject. The decision here (quote or not, per side) is small enough for a threshold rule.

### 5.15 Portfolio optimisation: reject beyond caps and netting

- **Principle.** $w^{\ast} = \tfrac{1}{\gamma}\Sigma^{-1}\mu$. With trading costs, move only part of the way towards a target (Gârleanu and Pedersen 2013).
- **Advantages.** Uses diversification; consistent sizing.
- **Weaknesses.** Magnifies errors in $\mu$ and $\Sigma$, hence shrinkage (Ledoit and Wolf 2017).
- **Data / compute.** Long return histories; trivial for a few assets.
- **Latency.** Low.
- **Suits.** Many assets with several independent signals.
- **Test.** Against equal weights, with turnover costs.
- **Verdict.** Reject for two correlated coins. Use limits per instrument, on gross and net exposure, and treat ADA and DOGE as one risk when markets fall.

### 5.16 Regime detection: simple rules now, HMM as a screen

- **Principle.** Parameters depend on a hidden state. HMM (Hamilton 1989): $P(S_t = j\mid y_{1:t}) \propto f_j(y_t)\sum_i p_{ij}\thinspace P(S_{t-1}=i\mid y_{1:t-1})$. Bayesian change-point detection (Adams and MacKay 2007) tracks the time since the last break. The flow-toxicity measure VPIN (Easley et al. 2012) belongs here too.
- **Advantages.** Tells us when a strategy's assumptions fail.
- **Weaknesses.** Detection comes late. States have no guaranteed meaning. More states always fit history better.
- **Data / compute.** Volatility, spread, depth, trade rate; $O(1)$ for rules, $O(K^2)$ for an HMM with $K$ states.
- **Latency.** Low.
- **Suits.** Markets that alternate between calm and stress.
- **Test.** *Filtered* probabilities only; smoothed ones contain the future. Ask whether gating improves the strategy, not whether the states look plausible.
- **Verdict.** Use threshold flags with hysteresis (`regime.hpp`). An HMM must beat them in the same backtest.

---

## 6. Model class

Linear first. With good inputs, simpler models matched or beat deep networks on Bybit BTC book data (Wang 2025), and trees still lead on typical tabular data (Grinsztajn et al. 2022). Deep networks do
extract more from raw, order-level data (Sirignano and Cont 2019; Kolm et al. 2023), which we do not have. Gradient boosting is the offline challenger on the same splits.

## 7. Conclusion

1. **Measure $\eta$ on ADA first.** If average making is under water, only selection can rescue it.
2. **Build one strategy well:** a selective passive maker on ADA, with imbalance, flow, volatility and a BTC-implied fair value deciding when *not* to quote.
3. **Keep takers as controls.** They should lose by about their costs. If one wins in the simulator, suspect the simulator first.
4. **Expect failure as the default.** Live studies of people with better access found losses, or fractions of a basis point. "No profitable strategy at base-tier fees" is an acceptable outcome, and would be reported as such.

---

## 8. Sources

Status: **P** = relevant sections of the full text read; **A** = abstract read; **R** = bibliographic record only; **E** = search excerpt only. Works marked R or E are named for orientation and carry no argument here.

**Bybit** (pages read 2026-12-16): [fees](https://www.bybit.com/en/help-center/article/Trading-Fee-Structure) ·
[market-maker programme](https://www.bybit.com/en/help-center/article/Introduction-to-the-Market-Maker-Incentive-Program) ·
[order book stream](https://bybit-exchange.github.io/docs/v5/websocket/public/orderbook) ·
[RPI orders](https://www.bybit.com/en/help-center/article/Retail-Price-Improvement-RPI-Order) ·
[order parameters, `rpiTakerAccess`](https://bybit-exchange.github.io/docs/v5/order/create-order) ·
[API changelog, with the notice of the move to Tokyo](https://bybit-exchange.github.io/docs/changelog/v5)

**Live experiments and adverse selection**

| Source | Status |
|---|---|
| Albers, Cucuringu, Howison, Shestopaloff (2025), [The market maker's dilemma](https://arxiv.org/abs/2502.18625) | P |
| Albers et al. (2025), [The good, the bad, and latency: exploratory trading on Bybit and Binance](https://doi.org/10.1080/14697688.2025.2515933), Quantitative Finance 25(6) | P |
| Albers et al. (2021), [Fragmentation, price formation, and cross-impact in Bitcoin markets](https://arxiv.org/abs/2108.09750) | P |
| DeLise (2024), [The negative drift of a limit order fill](https://arxiv.org/abs/2407.16527) | P |
| Cheung, Feng, Srinivas, Ramakrishnan (2026), [Adverse selection and fill timing in limit orders](https://arxiv.org/abs/2612.12087) | P |
| Lehalle, Mounjid (2017), [Limit order strategic placement with adverse selection risk and the role of latency](https://arxiv.org/abs/1610.00261) | P |
| Moallemi, Yuan (2016), [A model for queue position valuation in a limit order book](https://moallemi.com/ciamac/papers/queue-value-2016.pdf) | P |
| Glosten, Milgrom (1985), [Bid, ask and transaction prices in a specialist market](https://doi.org/10.1016/0304-405x(85)90044-3) | R |

**Market making and fill probability**

| Source | Status |
|---|---|
| Avellaneda, Stoikov (2008), [High-frequency trading in a limit order book](https://doi.org/10.1080/14697680701381228) | P |
| Guéant, Lehalle, Fernandez-Tapia (2013), [Dealing with the inventory risk](https://arxiv.org/abs/1105.3115) | A, formulas checked |
| Cartea, Donnelly, Jaimungal (2018), [Enhancing trading strategies with order book signals](https://doi.org/10.1080/1350486x.2018.1434009) | A |
| Cartea, Wang (2020), [Market making with alpha signals](https://doi.org/10.1142/s0219024920500168) | A |
| Maglaras, Moallemi, Wang (2022), [A deep learning approach to estimating fill probabilities](https://doi.org/10.1080/14697688.2022.2124189) | A |
| Arroyo, Cartea, Moreno-Pino, Zohren (2023), [Deep attentive survival analysis in limit order books](https://arxiv.org/abs/2306.05479) | A |
| Lokin, Yu (2024), [Fill probabilities with state-dependent order flows](https://arxiv.org/abs/2403.02572) | A |

**Price formation, large ticks, lead-lag**

| Source | Status |
|---|---|
| Dayri, Rosenbaum (2012), [Large tick assets: implicit spread and optimal tick size](https://arxiv.org/abs/1207.6325) | P |
| Delattre, Robert, Rosenbaum (2013), [Estimating the efficient price from the order flow](https://arxiv.org/abs/1301.3114) | P |
| Bonart, Lillo (2016), [A continuous and efficient fundamental price on the discrete order book grid](https://arxiv.org/abs/1608.00756) | P |
| Robert, Rosenbaum (2011), [A new approach for the dynamics of ultra-high-frequency data: uncertainty zones](https://doi.org/10.1093/jjfinec/nbq023) | A |
| Bieganowski, Ślepaczuk (2026), [Explainable patterns in cryptocurrency microstructure](https://arxiv.org/abs/2602.00776) | P |
| Huth, Abergel (2011), [High frequency lead/lag relationships](https://arxiv.org/abs/1111.7103) | P |
| Cao, Hansch, Wang (2009), [The information content of an open limit-order book](https://doi.org/10.1002/fut.20334) | P (2003 draft) |
| Cenesizoglu, Dionne, Zhou (2014), [Effects of the limit order book on price dynamics](https://depot.erudit.org/bitstream/003996dd/1/CIRPEE14-26.pdf) | P |
| Xu, Gould, Howison (2019), [Multi-level order-flow imbalance](https://arxiv.org/abs/1907.06230) | P |
| He, Zheng, Yang (2023), [Integrating tick-level data and periodical signal](https://arxiv.org/abs/2306.17179) | P |
| Bechler, Ludkovski (2017), [Order flows and limit order book resiliency on the meso-scale](https://arxiv.org/abs/1708.02715) | P |
| Cont, Kukanov, Stoikov (2014), [The price impact of order book events](https://arxiv.org/abs/1011.6402) | A |
| Cont, Cucuringu, Zhang (2023), [Cross-impact of order flow imbalance in equity markets](https://arxiv.org/abs/2112.13213) | A |
| Gould, Bonart (2015), [Queue imbalance as a one-tick-ahead price predictor](https://arxiv.org/abs/1512.03492) | A |
| Stoikov (2018), [The micro-price](https://doi.org/10.1080/14697688.2018.1489139) | A |
| Huang, Lehalle, Rosenbaum (2013), [Simulating and analyzing order book data: the queue-reactive model](https://arxiv.org/abs/1312.0563) | A |
| Easley, López de Prado, O'Hara (2012), [Flow toxicity and liquidity in a high-frequency world](https://doi.org/10.1093/rfs/hhs053) | A |
| Budish, Cramton, Shim (2015), [The high-frequency trading arms race](https://doi.org/10.1093/qje/qjv027) | A |
| Aquilina, Budish, O'Neill (2022), [Quantifying the high-frequency trading "arms race"](https://doi.org/10.1093/qje/qjab032) | A |

**Directional, relative-value, volatility, execution, portfolio**

| Source | Status |
|---|---|
| Engle, Granger (1987), [Co-integration and error correction](https://doi.org/10.2307/1913236) | A |
| Gatev, Goetzmann, Rouwenhorst (2006), [Pairs trading](https://doi.org/10.1093/rfs/hhj020) | A |
| Avellaneda, Lee (2010), [Statistical arbitrage in the US equities market](https://doi.org/10.1080/14697680903124632) | A |
| Elliott, van der Hoek, Malcolm (2005), [Pairs trading](https://doi.org/10.1080/14697680500149370) | A |
| Fil, Krištoufek (2020), [Pairs trading in cryptocurrency markets](https://doi.org/10.1109/access.2020.3024619) | A |
| Nagel (2012), [Evaporating liquidity](https://doi.org/10.1093/rfs/hhs066) | A |
| Moskowitz, Ooi, Pedersen (2012), [Time series momentum](https://doi.org/10.1016/j.jfineco.2011.11.003) | A |
| Gao, Han, Li, Zhou (2018), [Market intraday momentum](https://doi.org/10.1016/j.jfineco.2018.05.009) | R |
| Wen, Bouri, Xu, Zhao (2022), [Intraday return predictability in the cryptocurrency markets](https://doi.org/10.1016/j.najef.2022.101733) | R |
| Corsi (2009), [A simple approximate long-memory model of realized volatility](https://doi.org/10.1093/jjfinec/nbp001) | A |
| Hansen, Lunde (2005), [A forecast comparison of volatility models](https://doi.org/10.1002/jae.800) | A |
| Almgren, Chriss (2001), [Optimal execution of portfolio transactions](https://doi.org/10.21314/jor.2001.041) | A |
| Gârleanu, Pedersen (2013), [Dynamic trading with predictable returns and transaction costs](https://doi.org/10.1111/jofi.12080) | A |
| Ledoit, Wolf (2017), [Nonlinear shrinkage of the covariance matrix](https://doi.org/10.1093/rfs/hhx052) | A |

**Learning, filtering, regimes**

| Source | Status |
|---|---|
| Kalman (1960), [A new approach to linear filtering and prediction problems](https://doi.org/10.1115/1.3662552) | A |
| Zinkevich (2003), *Online convex programming and generalized infinitesimal gradient ascent*, ICML | A |
| Anava, Hazan, Mannor, Shamir (2013), [Online learning for time series prediction](https://arxiv.org/abs/1302.6927) | A |
| Nevmyvaka, Feng, Kearns (2006), [Reinforcement learning for optimized trade execution](https://doi.org/10.1145/1143844.1143929) | A |
| Spooner, Fearnley, Savani, Koukorinis (2018), [Market making via reinforcement learning](https://arxiv.org/abs/1804.04216) | A |
| Ganesh, Vadori, Xu, Zheng et al. (2019), [Reinforcement learning for market making in a multi-agent dealer market](https://arxiv.org/abs/1911.05892) | A |
| Hamilton (1989), [A new approach to the economic analysis of nonstationary time series](https://doi.org/10.2307/1912559) | A |
| Adams, MacKay (2007), [Bayesian online changepoint detection](https://arxiv.org/abs/0710.3742) | A |
| Wang (2025), [Exploring microstructural dynamics in cryptocurrency limit order books](https://arxiv.org/abs/2506.05764) | A |
| Sirignano, Cont (2019), [Universal features of price formation](https://doi.org/10.1080/14697688.2019.1622295) | A |
| Kolm, Turiel, Westray (2023), [Deep order flow imbalance](https://doi.org/10.1111/mafi.12413) | A |
| Grinsztajn, Oyallon, Varoquaux (2022), [Why do tree-based models still outperform deep learning on typical tabular data?](https://doi.org/10.52202/068431-0037) | A |

Statistical methods (Clark-West, stationary bootstrap, Holm, deflated Sharpe ratio) are listed in [hypotheses.md](hypotheses.md).

### Could not be verified

- **Standard formulas** given without checking the original text: Almgren-Chriss trajectory, HAR, HMM filter, Kalman gain, mean-variance weights. They are textbook material; the linked works are their origin, read only as marked.
- Long, *PhD thesis, University of Southampton* (BTC often lags other coins at tick level): the site blocked the download. Excerpt only.
- López de Prado (2018), *Advances in Financial Machine Learning*, chapter 7 (purging, embargo): known only through [Wikipedia](https://en.wikipedia.org/wiki/Purged_cross-validation).
- Details of Bybit's binary feeds (speed, access conditions): the documentation pages returned "not found". Only the changelog entries were read.
- No published test of these ideas on ADA or DOGE perpetuals at one-tick spread was found. That absence comes from a limited search, not from a complete review.

# Strategies, features and models: the mathematics

This page states what the code in `include/hft/signal/` and `include/hft/strategy/` computes. It is a
description, not a claim of profit. No result in this repository establishes that any strategy below
makes money after costs. The pre-registered tests and their status are in [hypotheses.md](hypotheses.md),
the outputs in `results/`, and what the evidence cannot show in [limitations.md](limitations.md).

Where each piece sits in the system: [architecture.md](architecture.md). Units, clocks and the model file
format: [contracts.md](contracts.md). Module-level reference (types, config, tests): [modules.md](modules.md).

## 0. Notation

| Symbol | Meaning | Unit |
|---|---|---|
| $b_i, a_i$ | price of the $i$-th best bid / ask level, $i = 1$ is the touch | ticks |
| $q^b_i, q^a_i$ | displayed size at that level | lots |
| $m = (b_1 + a_1)/2$ | mid | ticks |
| $S = a_1 - b_1$ | spread | ticks |
| $h = \tfrac{1}{2} S / m \cdot 10^4$ | half spread (`detail::Touch::half_bps`) | bps |
| $\tau = 10^4 / m$ | one tick (`detail::Touch::tick_bps`) | bps |
| $f_m, f_t$ | maker and taker fee (`fees.maker_bps`, `fees.taker_bps`, per symbol overridable) | bps, positive = cost |
| $s$ | side sign: $+1$ buy, $-1$ sell (`sign(Side)`) | |
| $q$ | net filled position of the instrument (`StrategyContext::position`) | lots |
| $Q$ | position limit for strategies: $\lfloor$ `engine.max_position_notional` $/ (m \cdot \text{tick} \cdot \text{lot}) \rfloor$ (`engine.hpp`, `decide`) | lots |
| $\text{room}_s$ | $\max(0, Q - q)$ for buys, $\max(0, Q + q)$ for sells (`detail::room_for`) | lots |
| $n(p)$ | full order size at price $p$: $\lfloor$ `order_notional` $/ (p \cdot \text{tick} \cdot \text{lot}) \rfloor$ (`CommonParams::order_lots`) | lots |

Two smoothing operators are used throughout, both in exchange time ($t$ in seconds):

- Decayed sum `dsum(x, T)`: $D_T[x](t) = \sum_{j: t_j \le t} x_j \, e^{-(t - t_j)/T}$. Snapshots apply the
  decay up to the snapshot time.
- Time-weighted mean `TwMean`: for a piecewise-constant signal $x(\cdot)$ observed since $t_0$,
  $\bar{x}_T(t) = \int_{t_0}^{t} x(u)\, e^{-(t-u)/T} du \,/\, \int_{t_0}^{t} e^{-(t-u)/T} du$.
  Dividing by the accumulated weight removes the start-up bias (`detail::TwMean`).

Parity (`feature_ids.hpp`): an Odd feature changes sign when bids and asks are mirrored, an Even one does
not. Positive Odd values mean upward pressure.

## 1. Features (`signal/feature_engine.hpp`, `signal/feature_ids.hpp`)

One `FeatureEngine` per traded instrument, optionally informed by a leader (BTCUSDT in the shipped
configs). Book quantities below refer to the book after the current update.

### 1.1 Definitions

| Feature | Parity | Formula | Window | Unit |
|---|---|---|---|---|
| `SpreadTicks` | Even | $S$ | instantaneous | ticks |
| `ImbL1` | Odd | $(q^b_1 - q^a_1)/(q^b_1 + q^a_1)$ | instantaneous | $[-1, 1]$ |
| `ImbL5` | Odd | $(Q^b - Q^a)/(Q^b + Q^a)$, $Q^x = \sum_{i=1}^{5} q^x_i$ (missing levels count 0) | instantaneous | $[-1, 1]$ |
| `MicroDevBps` | Odd | $\tfrac{1}{2} S \cdot \text{ImbL1} / m \cdot 10^4$, i.e. $(\mu - m)/m$ with $\mu = (b_1 q^a_1 + a_1 q^b_1)/(q^b_1 + q^a_1)$ | instantaneous | bps |
| `Ofi1s` | Odd | $D_1[e^b_1 - e^a_1] \,/\, \bar{T}_{60}$ | 1 s decay, 60 s normaliser | dimensionless |
| `Ofi10s` | Odd | $D_{10}[e^b_1 - e^a_1] \,/\, \bar{T}_{60}$ | 10 s, 60 s | dimensionless |
| `Mlofi5s` | Odd | $D_5[\sum_{i=1}^{5} (e^b_i - e^a_i)] \,/\, \bar{D}_{60}$ | 5 s, 60 s | dimensionless |
| `Tfi1s` | Odd | $D_1[\sigma_j v_j] \,/\, \bar{T}_{60}$ | 1 s, 60 s | dimensionless |
| `Tfi10s` | Odd | $D_{10}[\sigma_j v_j] \,/\, \bar{T}_{60}$ | 10 s, 60 s | dimensionless |
| `LogTradeRate` | Even | $\ln(1 + D_{10}[1]/10)$ | 10 s | $\ln(1 + \text{trades/s})$ |
| `VolFastBps` | Even | $\sigma_{30} = \sqrt{\bar{r^2}_{30}}$, see 1.2 | 30 s, on 1 s returns | bps per $\sqrt{\text{s}}$ |
| `VolRatio` | Even | $\sigma_{30} / \sigma_{600}$; 1 if $\sigma_{600} = 0$ | 30 s / 600 s | ratio |
| `DepthRatio` | Even | $D / \bar{D}_{600}$ | 600 s | ratio |
| `SpreadRatio` | Even | $S / \bar{S}_{600}$ | 600 s | ratio |
| `CentroidSkew` | Odd | $(c^a - c^b)/(c^a + c^b)$, $c^x = \sum_{i \le 20} q^x_i \lvert p^x_i - m \rvert \,/\, \sum_{i \le 20} q^x_i$ | instantaneous, 20 levels | $[-1, 1]$ |
| `Migration5s` | Odd | $D_5[\Delta]$, $\Delta = ((c^a - c^{a-}) - (c^b - c^{b-}))/(c^a + c^b)$, added only while $b_1$ and $a_1$ are unchanged | 5 s | dimensionless |
| `Ret1sBps` | Odd | $(m_t / m_{t - 1\text{s}} - 1) \cdot 10^4$ | 1 s | bps |
| `Ret10sBps` | Odd | $(m_t / m_{t - 10\text{s}} - 1) \cdot 10^4$ | 10 s | bps |
| `LeaderRet1sBps` | Odd | $(P_t / P_{t-1\text{s}} - 1) \cdot 10^4$ | 1 s | bps |
| `LeaderRet10sBps` | Odd | $(P_t / P_{t-10\text{s}} - 1) \cdot 10^4$ | 10 s | bps |
| `LeaderTfi1s` | Odd | $F / \overline{\lvert F \rvert}_{600}$, $F = D_1[\sigma_j P_j v_j]$ over leader trades | 1 s, 600 s | dimensionless |
| `Disloc60s` | Odd | $(\bar{y}_{60} - y) \cdot 10^4$, $y = \ln m - \beta \ln P$ | 60 s | bps |
| `Disloc600s` | Odd | $(\bar{y}_{600} - y) \cdot 10^4$ | 600 s | bps |

Symbols used in the table:

- Touch depth $T = (q^b_1 + q^a_1)/2$ and five-level depth $D = (Q^b + Q^a)/2$, both per side, in lots.
- Order flow of level $i$ (Cont, Kukanov, Stoikov 2014), per book update that directly follows the previous
  one: $e^x_i = q^x_i \, \mathbb{1}[k^x_i \ge k^{x-}_i] - q^{x-}_i \, \mathbb{1}[k^x_i \le k^{x-}_i]$, with
  key $k^b_i = b_i$, $k^a_i = -a_i$ (larger key = better price) and $^-$ the previous update. A missing level
  has key $-\infty$ and size 0. Levels are matched by index, not by price.
- Trades: $\sigma_j = +1$ if the buyer was the aggressor, $-1$ otherwise; $v_j$ in lots. Trades flagged RPI
  are ignored for own and leader features. Own trades before the first valid book are ignored.
- $m_{t - \Delta}$ is the last recorded mid at or before $t - \Delta$. The history stores mid change points,
  at most one per 10 ms bucket (the last one, with its true time), so a lookup can be one bucket stale but
  never uses a later price. If the history does not reach back that far (start, or after a gap) the
  return is 0.
- Leader price $P$: the newest observation, trade price or leader mid, whichever has the later exchange
  time; an older-stamped observation is ignored. The engine feeds leader book updates only with
  `engine.leader_quotes = true` (`engine.hpp:168`); otherwise $P$ comes from trades alone.
- `LeaderTfi1s` uses prices in leader ticks, so $F$ is in tick-lots; the ratio is dimensionless. The
  denominator is the exact 600 s time-weighted mean of $\lvert F \rvert$ under exponential decay of $F$
  between trades: an interval of length $\Delta t$ contributes $\lvert F \rvert (e^{-\Delta t/600} - e^{-\Delta t})/599$.
  The feature is 0 while the denominator is 0.
- $\beta$ is `features.beta` (default 1.0), overridden per instrument by `features.beta_<SYMBOL>`.
  $m$ and $P$ are in ticks; the constant offset this adds to $y$ cancels in $\bar{y} - y$. The mean
  $\bar{y}_T$ is credited only for time during which both feeds were live; time after the last message of
  a silent or gapped side is skipped.
- Without a leader, every leader feature is 0 and the leader does not affect validity.

### 1.2 Volatility (`detail::SampledVol`)

Returns are taken on whole exchange-time seconds. At each book update that crosses one or more second
boundaries, the return from the previous anchor to the mid that prevailed until this update,
$r = (m / m_{\text{anchor}} - 1) \cdot 10^4$, is credited to the first boundary; every further boundary
crossed in the same step gets $r = 0$. A quiet market therefore reads as low volatility, not as missing
data. Each sample enters $\bar{r^2}_T$ with weight $1 - e^{-1/T}$ per second ($T = 30$ and $600$),
normalised by accumulated weight. A snapshot taken after a boundary but before the next update rolls a
copy forward, so reading does not change state.

### 1.3 Validity

`FeatureVector::valid` is true only when all of the following hold at the snapshot time $t$
(`FeatureEngine::snapshot`):

1. the own book is valid and no gap has been reported since it last was;
2. $t \ge$ `ready_at`: the first valid book plus `features.warmup_s` (600 s), or, after a short gap, the
   resumption time plus `features.rewarm_s` (30 s), whichever is later;
3. $t - t_{\text{last own book}} \le$ `features.own_silence_s` (10 s);
4. with a leader: the leader has started, has no open gap, is past its own warm-up or re-warm, and its
   last price is at most `features.leader_silence_s` (60 s) old;
5. every component is finite (checked as $\sum_k x_k \cdot 0 = 0$, which fails for any NaN or infinity).

Gaps. A book that becomes invalid (sequence gap, crossed, overflow, disconnect) marks the own side as
gapped. The next valid book, or a book arriving more than `own_silence_s` after the previous one, resumes:

| Gap length | Effect |
|---|---|
| up to `features.long_gap_s` (120 s) | decayed sums and return history restart, volatility is re-anchored, slow means are frozen across the gap (the gap is not averaged in), validity waits `rewarm_s` |
| longer | full restart: all state, including slow means and the basis, is discarded and `warmup_s` applies again |

The leader follows the same rules with `on_leader_gap` and `leader_silence_s`. The order flow and
migration terms are not accumulated on the first update after a start or resumption, because the stored
previous book is not its predecessor.

Late messages. Each group of state has its own exchange-time clock that only moves forward; a message
stamped earlier than that clock is applied with $\Delta t = 0$. `snapshot()` never changes state.

Configuration (`FeatureConfig::from_config`, validated: `rewarm_s` $\ge 10$, `warmup_s` $\ge$ `rewarm_s`,
`long_gap_s` $\ge \max$(`own_silence_s`, `leader_silence_s`), $\beta$ finite):

| Key | Default |
|---|---|
| `features.beta`, `features.beta_<SYMBOL>` | 1.0 |
| `features.warmup_s` | 600 |
| `features.rewarm_s` | 30 |
| `features.own_silence_s` | 10 |
| `features.leader_silence_s` | 60 |
| `features.long_gap_s` | 120 |

## 2. Regime detection (`signal/regime.hpp`)

`RegimeDetector::update(f)` is called once per decision. It returns a set of independent flags, not one
label. An invalid vector yields `warmup` alone; the next valid vector re-primes the depth and trade-rate
averages and restarts the 10-sample return window.

Trend statistic. Once per exchange-time second the detector takes the current `Ret1sBps`. Over the last
10 such samples $r_1..r_{10}$ (the window restarts if a second is missed) it forms $N = \sum r_k$,
$V = \sum r_k^2$, $A = \sum \lvert r_k \rvert$, and smooths each with step $e^{-1/T_e}$ per sample,
$T_e$ = `regime.efficiency_smooth_s` (300). Then

$$\text{VR} = \overline{N^2} / \overline{V}, \qquad \text{ER} = \overline{\lvert N \rvert} / \overline{A}.$$

VR is 1 for uncorrelated returns whatever their frequency, above 1 in a trend, below 1 in reversion. It
is used only after 60 windows. ER (Kaufman's efficiency ratio) is reported in `RegimeState::efficiency`
but drives no flag. Deviation from the usual use of ER: the code does not threshold ER, because its value
under a random walk depends on the number of moves (header comment of `regime.hpp`).

Flags. Hysteresis: a flag that is set stays set while the value is beyond the exit threshold.

| Flag | Set when | Stays while | Keys (defaults) |
|---|---|---|---|
| `high_vol` | `VolRatio` $> 2.0$ | $> 1.5$ | `regime.high_vol_enter`, `_exit` |
| `low_vol` | `VolRatio` $< 0.5$ | $< 0.7$ | `regime.low_vol_enter`, `_exit` |
| `trending` | VR $> 1.4$ | $> 1.2$ | `regime.trending_enter`, `_exit` |
| `mean_reverting` | VR $< 0.6$ | $< 0.8$ | `regime.mean_reverting_enter`, `_exit` |
| `illiquid` | `DepthRatio` $< 0.4$ | $< 0.6$ | `regime.illiquid_enter`, `_exit` |
| `wide_spread` | `SpreadRatio` $> 1.8$ | $> 1.4$ | `regime.wide_spread_enter`, `_exit` |
| `liquidity_shock` | `DepthRatio` $< 0.5 \cdot \overline{\text{DepthRatio}}_{10\text{s}}$ | 5 s after the last trigger | `regime.shock_ratio`, `regime.shock_hold_s` |
| `abnormal` | `VolRatio` $> 5$, or $\lambda > 20$ trades/s and $\lambda > 15 \cdot \bar{\lambda}_{600\text{s}}$ | 30 s after the last trigger | `regime.abnormal_vol_ratio`, `abnormal_min_rate`, `abnormal_rate_ratio`, `abnormal_hold_s` |
| `warmup` | feature vector invalid | | |

Here $\lambda = e^{\text{LogTradeRate}} - 1$. The 10 s and 600 s means are exponential averages updated at
most every 100 ms with the value held since the previous update. Validation (`RegimeConfig::validate`)
requires each exit threshold on the calm side of its enter threshold, `low_vol_exit` $\le$ `high_vol_exit`,
`mean_reverting_exit` $\le$ `trending_exit`, $0 <$ `shock_ratio` $< 1$, `efficiency_smooth_s` $\ge 10$.

`regime_label` gives one display label, most severe first: Warmup, Abnormal, LiquidityShock, Illiquid,
WideSpread, HighVol, Trending, MeanReverting, LowVol, else Normal. Occupancy (seconds per flag) is
credited with the previous state, at most 10 s per call.

## 3. Linear model (`signal/linear_model.hpp`)

File format: [contracts.md](contracts.md#linear-model-artifact-configsmodelsmodel). For feature $j$ with
training mean $\mu_j$, deviation $\sigma_j$ and coefficient $\beta_j$, intercept $\beta_0$ and clip $c$
(`clip_z`), the prediction in favour of side $s$ is

$$z_j = \operatorname{clip}\!\left(\frac{\pi_j x_j - \mu_j}{\sigma_j}, -c, c\right), \qquad \hat{y}_s = \beta_0 + \sum_j \beta_j z_j,$$

with $\pi_j = s$ for Odd features and $1$ for Even ones. The intercept is not mirrored. `predict` also
returns the number of clipped inputs. A NaN input propagates to a NaN prediction, which every caller
treats as "no opinion". Mirroring is exact only if Odd-feature means are 0 or were estimated on
side-mirrored data; the training code in `research/experiments/` does the latter for fill models and the
former for return models (`common.py`, `standardiser`).

Loading is strict and throws on: a missing magic line `hft-linear-model 1`, unknown or duplicate keys,
unknown or duplicate features, non-finite numbers, $\sigma_j \le 0$ or $1/\sigma_j$ not finite, missing
`name`, `version`, `target`, `trained_on`, `horizon_s`, `clip_z` or `intercept`, a target other than
`fill_markout_bps` or `return_bps`, `horizon_s` $\le 0$, `clip_z` $\le 0$, no features.
`horizon_s` and `trained_on` are metadata: nothing in the engine reads them.

## 4. Strategy framework (`strategy/strategy.hpp`, `strategy/strategies.hpp`)

A strategy maps a `StrategyContext` to an `Intent`: at most one desired order per side, with price,
quantity, time in force, `edge_bps` (expected net value per unit notional, conditional on a fill),
`confidence` in $[0, 1]$ and `reduce_only`. It holds no orders. The engine calls `evaluate` only when the
book is valid, younger than `engine.max_data_age_s`, the feature vector is valid and the risk state is
neither Disarmed nor Halted (`engine.hpp:375`, `engine.hpp:382`). Otherwise the desired intent is empty and
the execution engine withdraws resting orders.

Settings shared by every strategy (`detail::CommonParams`), under `strategy.<instance>.`:

| Key | Default | Meaning |
|---|---|---|
| `type` | the instance name | `naive_maker`, `passive_maker`, `momentum_taker`, `latent_value_taker` |
| `order_notional` | required, $> 0$ | full order size in quote currency |
| `block_regimes` | `warmup, abnormal, liquidity_shock` | flags that stop new risk; `none` = empty set |
| `symbols` | all traded instruments | comma list |

An order is only produced if $q > 0$ lots and its notional reaches `instrument.<SYM>.min_notional`
(`CommonParams::sendable`). Comparisons are written so that a NaN edge declines to trade.

## 5. `naive_maker`

Baseline. For each side: price $p$ = own touch ($b_1$ for a buy, $a_1$ for a sell), quantity
$\min(n(p), \text{room}_s)$, PostOnly, `edge_bps` $= h - f_m$, confidence 1.

- Inventory: only the room cap. No skew.
- Exits: none of its own. It keeps quoting both sides; the room cap stops the side that would exceed $Q$.
- Regime: if any blocked flag is set it returns no intent at all, including the side that would reduce
  the position. This differs from the rule in the header of `strategies.hpp` that reducing intents stay
  allowed.
- The claimed edge ignores adverse selection by construction (code comment). The gap between that claim
  and realised markouts is the quantity the other makers try to recover.

## 6. `passive_maker`

Quotes a side only when a fill there is expected to be worth having after the maker fee and an inventory
penalty.

### 6.1 Decision rule, per side $s$

1. Fair value offset from mid, bps: $\phi = w_\mu \cdot \text{MicroDevBps} + w_d \cdot \text{Disloc60s}$.
2. Inventory fraction $\iota = q / Q$ (0 if $Q \le 0$). Risk term
   $R = \gamma \cdot \max(\text{VolFastBps}, \sigma_{\min}) \cdot \sqrt{H} \cdot \iota$; penalty
   $\pi_s = s R$. It is positive on the side that adds to the position and negative (a subsidy of equal size)
   on the side that reduces it.
3. Expected markout conditional on a fill, before fee:
   heuristic $\hat{e}_s = h + s\phi - A$, or with a model $\hat{e}_s = \hat{y}_s$ (target
   `fill_markout_bps`). With a model the side is skipped if more than `max_clipped` inputs were clipped.
   Net edge $e_s = \hat{e}_s - f_m$. The model output is therefore read as gross of the maker fee.
4. Price $p$ = own touch. Distance from price to fair value in our favour: $d_s = h + s\phi$.
5. One tick inside, optional: if `improve_spread_ticks` $K > 0$, $S \ge K$, $d_s \ge \tau$ and
   $e_s - \tau - \pi_s \ge \theta(p + s)$, then $p \leftarrow p + s$, $e_s \leftarrow e_s - \tau$,
   $d_s \leftarrow d_s - \tau$.
6. Threshold $\theta(p)$ = `keep_bps` if this side was quoted at exactly $p$ on the previous evaluation,
   else `entry_bps` (hysteresis that keeps queue position).
7. Unwinding: the side reduces ($s\iota < 0$), $\lvert \iota \rvert \ge$ `reduce_fraction` and
   $e_s - \pi_s \ge$ `reduce_bps`.
8. Quote iff ($e_s - \pi_s \ge \theta(p)$ or unwinding) and $d_s \ge 0$ (never beyond fair value), and,
   when a blocked regime flag is set, only if the side reduces.
9. Size: the previous size if the side was quoted at $p$, else
   $n(p) \cdot \min(4, \max(1, \lceil 4 (e_s - \pi_s)/E \rceil)) / 4$ with $E$ = `full_size_edge_bps`
   (quarter steps). Quantity $= \min(\text{size}, \text{room}_s)$. If the side reduces and either a blocked
   flag is set or $e_s < \theta(p)$ (it is quoted only because of the inventory term), the quantity is
   further capped at $\lvert q \rvert$, so unwinding never flips the position.
10. Output: PostOnly at $p$, `edge_bps` $= e_s$ (net of fee, not of the inventory term), confidence =
    `heuristic_confidence`, or $1 - c/(\text{max\_clipped} + 1)$ with a model where $c$ is the clipped count.

The "already quoted" memory is cleared when the vector is invalid, `warmup` is set, or more than 2 s have
passed since the last evaluation of that instrument.

### 6.2 Configuration (`strategy.<instance>.`)

| Key | Default | Symbol | Constraint |
|---|---|---|---|
| `entry_bps` | 0.5 | | `keep_bps` $\le$ `entry_bps` |
| `keep_bps` | 0.0 | | |
| `reduce_fraction` | 0.5 | $\rho$ | |
| `reduce_bps` | 0.0 | | |
| `gamma` | 0.2 | $\gamma$ | $\ge 0$ |
| `inventory_horizon_s` | 30 | $H$ | $> 0$ |
| `vol_floor_bps` | 0.2 | $\sigma_{\min}$ | |
| `full_size_edge_bps` | 2.0 | $E$ | $> 0$ |
| `improve_spread_ticks` | 0 (never) | $K$ | 0 or $\ge 2$ |
| `micro_weight` | 1.0 | $w_\mu$ | |
| `disloc_weight` | 0.5 | $w_d$ | |
| `adverse_bps` | 2.0 | $A$ | heuristic only |
| `heuristic_confidence` | 0.5 | | |
| `max_clipped` | 3 | | $\ge 0$ |
| `model` | none | | path; target must be `fill_markout_bps` |

### 6.3 Relation to Avellaneda-Stoikov

The code comment calls the penalty "the Avellaneda-Stoikov reservation-price shift". It is inspired by
it, but differs in every quantitative respect. In Avellaneda and Stoikov (2008) the reservation price is
$r = S_t - q \gamma \sigma^2 (T - t)$ and the quotes are placed at $r \pm \delta/2$ with
$\delta = \gamma \sigma^2 (T - t) + \tfrac{2}{\gamma} \ln(1 + \gamma / k)$. In this code:

- The shift is $\gamma \sigma \sqrt{H} \cdot q/Q$: linear in volatility, not in variance; the inventory is a
  fraction of the limit, not a raw quantity; $H$ is a constant, there is no terminal time; $\gamma$ is a
  dimensionless tuning constant, not a CARA risk aversion.
- There is no optimal spread and no order-arrival intensity ($k$) model. Prices are always the touch or one
  tick inside. The shift changes whether a side is quoted and how large, never the price.
- The edge is an estimate of the markout conditional on being filled (adverse selection). The textbook
  model assumes a mid price independent of our fills.

## 7. Takers (`TakerBase`, `momentum_taker`, `latent_value_taker`)

One round trip at a time per instrument. Each subclass supplies $\text{sig}_s$, the expected mid move in
favour of side $s$ in bps (NaN = no opinion), and optionally an extra entry condition.

### 7.1 Entry

Round-trip cost $C = (h + f_t) + X$, where $X$ = `exit_cost_bps` if it is $\ge 0$, else $h + f_t$ at the
time of entry (the exit is assumed to be an IOC too). Enter side $s$ if

$$\text{sig}_s - C - \text{margin} > 0$$

and the subclass allows it, and neither `warmup` nor a blocked flag is set, and the features are valid.
Order: IOC limit at the opposite touch price $p$ (no price beyond it: if the price has moved by arrival,
the order misses), quantity $\min(n(p), \text{room}_s, \lfloor \text{max\_touch\_fraction} \cdot \text{touch size} \rfloor)$,
`edge_bps` $= \text{sig}_s - C$.

### 7.2 State machine

| Phase | Behaviour | Leaves to |
|---|---|---|
| Idle | evaluates entry after the cool-down | Entering on an entry intent; records the net position $q_0$ |
| Entering | re-issues the entry on the same side while the signal lasts, for at most `entry_window_ms` | Holding as soon as $s(q - q_0) > 0$; Idle (plus cool-down) if no fill within `entry_timeout_ms` of the last wanted entry |
| Holding | no intent while $\text{sig}_{s_0} >$ `exit_signal_bps` and the holding time is below `max_hold_s` | Exiting otherwise, including when the signal is NaN |
| Exiting | IOC exit every evaluation until done; a decided exit is never reversed | Idle (plus cool-down) when the held quantity is 0 or below the venue minimum |

Held quantity: $\max(0, \min(s_0 (q - q_0), s_0 q))$, never more than the net position in the entry
direction. With another strategy filling at the same time the attribution is approximate.

Exit order: IOC on the opposite side at the touch it trades against, moved `exit_slip_ticks` further
(cast to an integer number of ticks: $b_1 - \lfloor k \rfloor$ to sell, $a_1 + \lfloor k \rfloor$ to buy),
`edge_bps` $= -\text{sig}_{s_0} - h - f_t$ (with $-\text{sig}$ replaced by 0 when NaN). Exits ignore regime
flags.

The code treats unusable features as an exit reason (`strategies.hpp:341`). Inside the engine this branch
is not reached: strategies are not evaluated while the vector is invalid (`engine.hpp:382`), so a position
is held, without resting orders, until the features return.

### 7.3 Configuration (`strategy.<instance>.`, both takers)

| Key | Default | Constraint |
|---|---|---|
| `margin_bps` | 1.0 | $\ge 0$ |
| `exit_cost_bps` | $-1$ (use $h + f_t$) | |
| `exit_signal_bps` | 0 | |
| `max_hold_s` | 30 | $> 0$ |
| `entry_window_ms` | 300 | $\ge 0$ |
| `entry_timeout_ms` | 1000 | $> 0$; must exceed the worst round trip or late fills are orphaned (comment) |
| `cooldown_ms` | 1000 | $\ge 0$ |
| `exit_slip_ticks` | 1 | $\ge 0$ |
| `max_touch_fraction` | 0.5 | $(0, 1]$ |

### 7.4 `momentum_taker`

$\text{sig}_s = \hat{y}_s$ from a model with target `return_bps` (`model` is required). If more than
`max_clipped` (default 3, $\ge 0$) inputs are clipped, $\text{sig}_s$ = NaN, which blocks entry and forces
an exit of an open position. Confidence $1 - c/(\text{max\_clipped} + 1)$.

Assumption: the model's return horizon and the holding rule agree. The code does not check this; the
holding time is set by `max_hold_s` and `exit_signal_bps`, not by the model's `horizon_s`.

### 7.5 `latent_value_taker`

For large-tick followers: the leader moves, the follower's mid cannot follow until a whole level is
consumed.

$$\text{sig}_s = s \cdot \kappa \cdot \text{Disloc60s}, \qquad \text{confidence} = \text{const}.$$

Extra entry conditions: $\tau \ge$ `min_tick_bps`, $s \cdot \text{LeaderRet10sBps} \ge$
`min_leader_move_bps`, $s \cdot \text{Ret1sBps} \le$ `max_own_move_bps` (the follower has not moved yet).
Exit when $s_0 \kappa \cdot \text{Disloc60s} \le$ `exit_signal_bps`, or by time.

| Key | Default | Constraint |
|---|---|---|
| `capture` ($\kappa$) | 0.8 | $(0, 1]$ |
| `confidence` | 0.5 | $(0, 1]$ |
| `min_leader_move_bps` | 2 | |
| `max_own_move_bps` | 1 | |
| `min_tick_bps` | 0.5 | |

Assumptions: the follower's elasticity to the leader is $\beta$ and stable; the basis mean over 60 s is the
fair level; a share $\kappa$ of the dislocation is realised before the exit.

## 8. Allocator (`strategy/allocator.hpp`)

Combines the intents of all strategies into one intent per instrument. Each side is one slot; the winner
takes it, sizes are never added.

### 8.1 Score

For strategy $k$ and an active intent with edge $e$ and confidence $c$:

$$M_k = P_k \prod_{f \in \text{flags set}} \mu_{k,f}, \qquad \text{score} = \begin{cases} e \cdot \max(c M_k, 10^{-9}) & e \ge 0 \\ e / \max(c M_k, 10^{-9}) & e < 0 \end{cases}$$

Dividing negative edges keeps "lower multiplier = worse score". $\mu_{k,f}$ are configured regime
multipliers (default 1). An intent is an exit if it is IOC/FOK, on the side opposite the net position, and
its quantity is at most $\lvert q \rvert$. Ranking: exits before non-exits, then higher score. For a
strategy with $M_k \le 0$ only its exits are considered. Non-finite scores are dropped. If the bid and ask winners would
cross ($p_{\text{bid}} \ge p_{\text{ask}}$), the lower-ranked one is dropped. The winner's quantity is cut to
$Q \mp q$; a non-positive result means no order on that side.

### 8.2 Performance multiplier $P_k$

Input: one net markout per fill, computed by the engine `engine.markout_horizon_s` (10 s) after the fill
report arrived, settled on the timer (`engine.hpp:479`):
$x = s (m_{\text{due}} - p_{\text{fill}})/p_{\text{fill}} \cdot 10^4 - \text{fee}_{\text{bps}}$, with
$m_{\text{due}}$ the last valid mid at settlement.

Exponentially weighted statistics with $\kappa = e^{-1/\text{memory\_fills}}$ per fill:
$W = \sum \kappa^i$, $W_2 = \sum \kappa^{2i}$, $\bar{x} = \sum \kappa^i x_i / W$,
$v = \max(\sum \kappa^i x_i^2 / W - \bar{x}^2, 0)$,
$n_{\text{eff}} = W^2 / W_2 / \text{fills\_per\_cluster}$ (Kish effective size, deflated for fills that share
a price path), $t = \bar{x} / \sqrt{\max(v, 10^{-12}) / n_{\text{eff}}}$.

$$P_k = \begin{cases} 0 & \text{while suspended} \\ 1 & \text{fewer than min\_fills fills} \\ 1 - (1 - P_{\min}) \cdot \operatorname{clamp}(-t / t_s, 0, 1) & \text{otherwise} \end{cases}$$

$P_k$ never exceeds 1. When $t < -t_s$ after at least `min_fills` fills, the record is reset and the
strategy is suspended for `cooldown_s`; markouts arriving during the suspension are ignored. A suspended
strategy may still place exits. This is separate from the risk engine's per-strategy daily loss limit.

| Key | Default | Constraint |
|---|---|---|
| `allocator.memory_fills` | 200 | $\ge 2$ |
| `allocator.min_fills` | 50 | $\ge 2$ |
| `allocator.fills_per_cluster` | 3 | $\ge 1$ |
| `allocator.suspend_t` ($t_s$) | 3.0 | $> 0$ |
| `allocator.cooldown_s` | 3600 | $> 0$ |
| `allocator.performance_floor` ($P_{\min}$) | 0.25 | $(0, 1]$ |
| `allocator.mult_<flag>` | 1.0 | finite, $\ge 0$ |
| `allocator.mult_<instance>_<flag>` | `allocator.mult_<flag>` | finite, $\ge 0$ |

`<flag>` is one of `warmup, high_vol, low_vol, trending, mean_reverting, illiquid, wide_spread, liquidity_shock, abnormal`.

## 9. Where the code departs from textbook versions

| Item | Textbook | Code |
|---|---|---|
| Inventory skew | Avellaneda-Stoikov reservation price and optimal spread | Linear-in-$\sigma$ edge penalty on quote/no-quote and size; prices fixed at the touch (section 6.3) |
| Microprice | Stoikov (2018) micro-price, an expectation over future mid changes | Size-weighted mid $\mu$ (`MicroDevBps`) |
| OFI | Cont, Kukanov, Stoikov (2014) best-level flow, related to price changes through a depth-dependent impact coefficient | Same event definition at level 1, divided by a 60 s mean of touch depth |
| Multi-level OFI | one flow per level, each a separate regressor | per-level events matched by level index, summed with equal weight over 5 levels |
| Trend detection | Kaufman efficiency ratio with a fixed threshold | Variance ratio of 10 s windows of 1 s returns; ER only reported |
| Strategy weighting | blended or optimised weights | winner takes each side; multipliers $\le 1$ |
| Naive maker | edge = half spread minus fee | same, deliberately without adverse selection |

## 10. Assumptions every strategy relies on

- The simulated venue's queue model, latency and fee schedule ([contracts.md](contracts.md#simulated-exchange-semantics)).
  Our orders do not move the market.
- The feature definitions are the same in research and trading. They are, by construction:
  `apps/feature_dump.cpp` runs the same `FeatureEngine`.
- Fees are the configured base tier unless overridden per symbol.
- Twenty days of data from one regime ([limitations.md](limitations.md)).

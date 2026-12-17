// Strategy implementations and factory. Each is a decision function from StrategyContext to Intent;
// the little state they keep (is this side already quoted, did we enter and when) is what hysteresis
// and holding-time limits need, never orders.
//
// Configuration lives under strategy.<instance>.*. The instance name normally equals the type; set
// strategy.<instance>.type to run several differently configured copies side by side.
//
// Regime flags in `block_regimes` stop a strategy from taking NEW risk. Intents that only reduce the
// current position stay allowed while features are usable: being told to stop quoting because the
// market turned dangerous is no reason to be stuck with inventory in it.
//
// All comparisons are written so that a NaN edge declines to trade.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/signal/linear_model.hpp"
#include "hft/signal/regime.hpp"
#include "hft/strategy/strategy.hpp"

namespace hft {

namespace detail {

inline constexpr std::array<Side, 2> kSides = {Side::Buy, Side::Sell};

// Position room left on one side before |position| would exceed the limit.
inline Lots room_for(Side s, Lots position, Lots max_position) {
  return std::max<Lots>(0, s == Side::Buy ? max_position - position : max_position + position);
}

// Settings shared by every strategy.
struct CommonParams {
  std::string name;
  StrategyId id = 0;
  double order_notional = 0;
  std::uint16_t block = 0;
  std::vector<std::string> symbols;  // empty: every instrument

  CommonParams(const std::string& instance, const Config& c, StrategyId sid) : name(instance), id(sid) {
    const std::string p = "strategy." + instance + ".";
    order_notional = c.num(p + "order_notional");
    if (!(order_notional > 0)) throw std::runtime_error(p + "order_notional must be positive");
    block = parse_regime_mask(c.has(p + "block_regimes") ? c.list(p + "block_regimes")
                                                         : std::vector<std::string>{"warmup", "abnormal", "liquidity_shock"});
    if (c.has(p + "symbols")) symbols = c.list(p + "symbols");
  }
  bool handles(const StrategyContext& x) {
    std::int8_t& known = cache_[x.instr];
    if (known < 0) known = symbols.empty() || std::find(symbols.begin(), symbols.end(), x.spec.symbol) != symbols.end();
    return known != 0;
  }
  Lots order_lots(const StrategyContext& x, Ticks px) const { return static_cast<Lots>(order_notional / x.spec.notional(px, 1)); }
  // Below the venue minimum an order would only be rejected.
  static bool sendable(const StrategyContext& x, Ticks px, Lots qty) { return qty > 0 && x.spec.notional(px, qty) >= x.spec.min_notional; }

 private:
  std::array<std::int8_t, kMaxInstruments> cache_ = [] { std::array<std::int8_t, kMaxInstruments> a; a.fill(-1); return a; }();
};

struct Touch {
  double mid, half_bps, tick_bps;  // mid in ticks
  explicit Touch(const L2Book& b)
      : mid(b.mid()), half_bps(0.5 * (static_cast<double>(b.ask().px) - b.bid().px) / mid * 1e4), tick_bps(1e4 / mid) {}
};

inline std::optional<LinearModel> load_model(const Config& c, const std::string& key, const char* target) {
  if (!c.has(key)) return std::nullopt;
  LinearModel m = LinearModel::load(c.str(key));
  if (m.target() != target) throw std::runtime_error(key + ": model predicts " + m.target() + ", this strategy needs " + target);
  return m;
}

}  // namespace detail

// Baseline: quotes both touches whenever there is inventory room, with no opinion about direction.
// It claims the half spread minus the maker fee as its edge, which ignores adverse selection; the
// distance between that claim and its realised markout is what better makers have to recover.
class NaiveMaker final : public IStrategy {
 public:
  NaiveMaker(const std::string& instance, const Config& c, StrategyId id) : common_(instance, c, id) {}
  std::string_view name() const override { return common_.name; }

  void evaluate(const StrategyContext& x, Intent& out) override {
    if (!common_.handles(x) || x.regime.any(common_.block)) return;
    const detail::Touch t(x.book);
    for (const Side s : detail::kSides) {
      const Ticks px = x.book.side(s).best().px;
      const Lots qty = std::min(common_.order_lots(x, px), detail::room_for(s, x.position, x.max_position));
      if (detail::CommonParams::sendable(x, px, qty)) out[s] = {px, qty, Tif::PostOnly, common_.id, t.half_bps - x.fees.maker_bps, 1.0};
    }
  }

 private:
  detail::CommonParams common_;
};

// Quotes a side only when a fill there is expected to be worth having.
//
//   edge    = E[markout | filled] - maker_fee                   (bps relative to the fill price)
//   penalty = gamma * vol * sqrt(inventory_horizon) * sign * position / max_position
//   quote  <=>  edge - penalty >= threshold   and   price not through fair value
//
// The expectation is conditional on being FILLED, not the unconditional return: passive fills happen
// disproportionately when the price is about to move through them (DeLise 2024; Albers et al. 2025).
// The penalty, gamma * max(vol, vol_floor) * sqrt(inventory_horizon) * inventory fraction, is in the
// spirit of the Avellaneda-Stoikov reservation-price shift but simpler: linear in volatility, no
// terminal time, no optimal-spread formula (docs/strategies.md 6.3). It discourages adding to inventory
// and subsidises reducing it by the same amount.
//
// With `model`, the expectation is the model's. Without one it is the transparent heuristic
//   half_spread + sign * fair - adverse_bps,   fair = micro_weight*MicroDev + disloc_weight*Disloc60s.
// `fair` also guards the model-driven version: no quote is ever placed beyond it.
//
// Queue position is worth money, so a side that is already quoted at this price uses the lower
// keep_bps threshold and keeps its size. The memory of "already quoted" expires after two seconds
// without an evaluation, because the engine withdraws quotes by no longer asking.
class PassiveMaker final : public IStrategy {
 public:
  struct Params {
    double entry_bps = 0.5, keep_bps = 0.0;
    double reduce_fraction = 0.5, reduce_bps = 0.0;    // above this inventory fraction the reducing side needs only reduce_bps
    double gamma = 0.2, inventory_horizon_s = 30, vol_floor_bps = 0.2;
    double full_size_edge_bps = 2.0;                   // penalised edge at which the full order size is used
    double improve_spread_ticks = 0;                   // quote one tick inside when the spread is at least this; 0 = never
    double micro_weight = 1.0, disloc_weight = 0.5;    // heuristic fair value
    double adverse_bps = 2.0;                          // heuristic only: assumed adverse selection per fill
    double heuristic_confidence = 0.5;
    double max_clipped = 3;                            // more out-of-range model inputs than this: no quote
  };

  PassiveMaker(const std::string& instance, const Config& c, StrategyId id) : common_(instance, c, id) {
    const std::string k = "strategy." + instance + ".";
    const auto get = [&](const char* key, double& v) { v = c.num(k + key, v); };
    get("entry_bps", p_.entry_bps); get("keep_bps", p_.keep_bps);
    get("reduce_fraction", p_.reduce_fraction); get("reduce_bps", p_.reduce_bps);
    get("gamma", p_.gamma); get("inventory_horizon_s", p_.inventory_horizon_s); get("vol_floor_bps", p_.vol_floor_bps);
    get("full_size_edge_bps", p_.full_size_edge_bps); get("improve_spread_ticks", p_.improve_spread_ticks);
    get("micro_weight", p_.micro_weight); get("disloc_weight", p_.disloc_weight); get("adverse_bps", p_.adverse_bps);
    get("heuristic_confidence", p_.heuristic_confidence); get("max_clipped", p_.max_clipped);
    if (p_.keep_bps > p_.entry_bps) throw std::runtime_error(k + "keep_bps must not exceed entry_bps");
    if (!(p_.gamma >= 0) || !(p_.inventory_horizon_s > 0) || !(p_.full_size_edge_bps > 0) || !(p_.max_clipped >= 0))
      throw std::runtime_error(k + "parameter out of range");
    if (p_.improve_spread_ticks != 0 && p_.improve_spread_ticks < 2)
      throw std::runtime_error(k + "improve_spread_ticks must be 0 or at least 2");
    model_ = detail::load_model(c, k + "model", "fill_markout_bps");
    sqrt_horizon_ = std::sqrt(p_.inventory_horizon_s);
  }
  std::string_view name() const override { return common_.name; }
  const Params& params() const { return p_; }
  bool has_model() const { return model_.has_value(); }

  void evaluate(const StrategyContext& x, Intent& out) override {
    if (!common_.handles(x)) return;
    std::array<Quote, 2>& quotes = quotes_[x.instr];
    if (!x.f.valid || x.regime.any(kRegimeWarmup) || x.now - evaluated_[x.instr] > 2 * kSecond) quotes = {};
    evaluated_[x.instr] = x.now;
    if (!x.f.valid || x.regime.any(kRegimeWarmup)) return;
    const bool blocked = x.regime.any(common_.block);
    const detail::Touch t(x.book);
    const double fair = p_.micro_weight * x.f[F::MicroDevBps] + p_.disloc_weight * x.f[F::Disloc60s];  // bps from mid
    const double inventory = x.max_position > 0 ? static_cast<double>(x.position) / static_cast<double>(x.max_position) : 0;
    const double risk = p_.gamma * std::max(x.f[F::VolFastBps], p_.vol_floor_bps) * sqrt_horizon_ * inventory;
    for (const Side s : detail::kSides) {
      Quote& q = quotes[static_cast<std::size_t>(s)];
      const Quote previous = q;
      q = {};
      const bool reduces = sign(s) * inventory < 0;
      if (blocked && !reduces) continue;

      double confidence = p_.heuristic_confidence;
      double edge = t.half_bps + sign(s) * fair - p_.adverse_bps;
      if (model_) {
        int clipped = 0;
        edge = model_->predict(x.f, s, clipped);
        if (clipped > p_.max_clipped) continue;
        confidence = 1 - clipped / (p_.max_clipped + 1);
      }
      edge -= x.fees.maker_bps;
      const double penalty = sign(s) * risk;
      const auto threshold_at = [&](Ticks p) { return previous.size > 0 && previous.px == p ? p_.keep_bps : p_.entry_bps; };
      Ticks px = x.book.side(s).best().px;
      double to_fair = t.half_bps + sign(s) * fair;  // how far fair value lies beyond our price, in our favour
      if (p_.improve_spread_ticks > 0 && x.f[F::SpreadTicks] >= p_.improve_spread_ticks && to_fair >= t.tick_bps &&
          edge - t.tick_bps - penalty >= threshold_at(px + sign(s))) {
        px += sign(s);
        edge -= t.tick_bps;
        to_fair -= t.tick_bps;
      }
      const double threshold = threshold_at(px);
      const bool unwinding = reduces && std::abs(inventory) >= p_.reduce_fraction && edge - penalty >= p_.reduce_bps;
      if (!(edge - penalty >= threshold || unwinding) || !(to_fair >= 0)) continue;

      const Lots size = previous.size > 0 && previous.px == px ? previous.size : sized(common_.order_lots(x, px), edge - penalty);
      Lots qty = std::min(size, detail::room_for(s, x.position, x.max_position));
      // Quoted only because it unwinds, not on its own merit: enough to get flat, never to flip.
      if (reduces && (blocked || !(edge >= threshold))) qty = std::min(qty, std::abs(x.position));
      if (!detail::CommonParams::sendable(x, px, qty)) continue;
      q = {px, size};
      out[s] = {px, qty, Tif::PostOnly, common_.id, edge, confidence};
    }
  }

 private:
  struct Quote { Ticks px = 0; Lots size = 0; };  // size before inventory caps; 0 = not quoting

  // Quarter steps: size follows conviction without changing on every small move of the edge.
  Lots sized(Lots full, double penalised_edge) const {
    const double quarters = std::clamp(std::ceil(4 * penalised_edge / p_.full_size_edge_bps), 1.0, 4.0);
    return static_cast<Lots>(static_cast<double>(full) * quarters / 4);
  }

  detail::CommonParams common_;
  Params p_;
  std::optional<LinearModel> model_;
  double sqrt_horizon_ = 0;
  std::array<std::array<Quote, 2>, kMaxInstruments> quotes_{};
  std::array<Nanos, kMaxInstruments> evaluated_{};
};

// Common machinery of the aggressive strategies: one round trip at a time per instrument.
//
// Entry crosses the spread with an IOC limit only if
//   signal > half_spread + taker_fee + exit_cost + margin
// where exit_cost is what closing is expected to cost. It defaults to another half spread plus taker
// fee because the exit is an IOC too; leaving it out would let trades through that lose on average
// by construction. Exit: the signal no longer supports the position, it cannot be computed, or the
// holding time is up. A decided exit is final, since wavering would pay the spread again.
//
// Intents are standing wishes, not one-shot commands: execution may first have to cancel a resting
// order on that side, and it spaces IOCs itself. An entry therefore stands for entry_window while its
// signal lasts, then the strategy waits entry_timeout for late fills before it starts over. An exit
// stands until the position is gone.
//
// The contract exposes only the instrument's net position, so the strategy infers what it owns from
// the change since its entry and never tries to close more than the net position in that direction.
// With another strategy filling at the same moment the attribution is approximate; the bound is not.
class TakerBase : public IStrategy {
 public:
  struct Params {
    double margin_bps = 1.0;
    double exit_cost_bps = -1;       // negative: half spread + taker fee at the time of entry
    double exit_signal_bps = 0;      // leave once the signal in favour of the position is at or below this
    double max_hold_s = 30;
    double entry_window_ms = 300;
    double entry_timeout_ms = 1000;  // must exceed the worst order round trip, or late fills are orphaned
    double cooldown_ms = 1000;       // after a missed entry or a completed round trip
    double exit_slip_ticks = 1;      // how far through the touch an exit may trade
    double max_touch_fraction = 0.5; // entry size relative to the displayed size it takes
  };
  std::string_view name() const final { return common_.name; }

  void evaluate(const StrategyContext& x, Intent& out) final {
    if (!common_.handles(x)) return;
    State& st = state_[x.instr];
    if (st.phase == Phase::Entering) settle_entry(x, st);
    if (st.phase == Phase::Holding || st.phase == Phase::Exiting) manage_position(x, st, out);
    else maybe_enter(x, st, out);
  }

 protected:
  TakerBase(const std::string& instance, const Config& c, StrategyId id) : common_(instance, c, id) {
    const std::string k = "strategy." + instance + ".";
    const auto get = [&](const char* key, double& v) { v = c.num(k + key, v); };
    get("margin_bps", p_.margin_bps); get("exit_cost_bps", p_.exit_cost_bps); get("exit_signal_bps", p_.exit_signal_bps);
    get("max_hold_s", p_.max_hold_s); get("entry_window_ms", p_.entry_window_ms); get("entry_timeout_ms", p_.entry_timeout_ms);
    get("cooldown_ms", p_.cooldown_ms); get("exit_slip_ticks", p_.exit_slip_ticks); get("max_touch_fraction", p_.max_touch_fraction);
    if (!(p_.margin_bps >= 0) || !(p_.max_hold_s > 0) || !(p_.entry_window_ms >= 0) || !(p_.entry_timeout_ms > 0) ||
        !(p_.cooldown_ms >= 0) || !(p_.exit_slip_ticks >= 0) || !(p_.max_touch_fraction > 0 && p_.max_touch_fraction <= 1))
      throw std::runtime_error(k + "parameter out of range");
  }

  // Expected mid move in favour of `s`, bps. NaN: no opinion.
  virtual double signal_bps(const StrategyContext& x, Side s, double& confidence) const = 0;
  // Further conditions for opening (never for closing) a position.
  virtual bool entry_allowed(const StrategyContext&, Side) const { return true; }

 private:
  enum class Phase : std::uint8_t { Idle, Entering, Holding, Exiting };
  struct State {
    Phase phase = Phase::Idle;
    Side side = Side::Buy;
    Lots base = 0;  // net position just before our entry
    Nanos since = 0, last_wanted = 0, quiet_until = 0;
  };
  static Nanos millis(double ms) { return static_cast<Nanos>(ms * 1e6); }

  void go_idle(const StrategyContext& x, State& st) const {
    st.phase = Phase::Idle;
    st.quiet_until = x.now + millis(p_.cooldown_ms);
  }
  // Our share of the net position, never more than what is really there.
  static Lots held(const StrategyContext& x, const State& st) {
    return std::max<Lots>(0, std::min((x.position - st.base) * sign(st.side), x.position * sign(st.side)));
  }

  void settle_entry(const StrategyContext& x, State& st) const {
    if ((x.position - st.base) * sign(st.side) > 0) {
      st.phase = Phase::Holding;
      st.since = x.now;
    } else if (x.now - st.last_wanted >= millis(p_.entry_timeout_ms)) {
      go_idle(x, st);
    }
  }

  void maybe_enter(const StrategyContext& x, State& st, Intent& out) const {
    const bool entering = st.phase == Phase::Entering;
    if (entering ? x.now - st.since > millis(p_.entry_window_ms) : x.now < st.quiet_until) return;
    if (!x.f.valid || x.regime.any(static_cast<std::uint16_t>(common_.block | kRegimeWarmup))) return;
    const detail::Touch t(x.book);
    const double crossing = t.half_bps + x.fees.taker_bps;
    const double cost = crossing + (p_.exit_cost_bps < 0 ? crossing : p_.exit_cost_bps);
    for (const Side s : detail::kSides) {
      if (entering && s != st.side) continue;
      double confidence = 1;
      const double edge = signal_bps(x, s, confidence) - cost;
      if (!(edge - p_.margin_bps > 0) || !entry_allowed(x, s)) continue;
      const Level touch = x.book.side(opposite(s)).best();
      const Lots qty = std::min({common_.order_lots(x, touch.px), detail::room_for(s, x.position, x.max_position),
                                 static_cast<Lots>(p_.max_touch_fraction * touch.qty)});
      if (!detail::CommonParams::sendable(x, touch.px, qty)) continue;
      // Limit at the touch we saw: if the price has gone by the time we arrive, we miss on purpose.
      out[s] = {touch.px, qty, Tif::Ioc, common_.id, edge, confidence};
      if (!entering) st = {Phase::Entering, s, x.position, x.now, x.now, 0};
      st.last_wanted = x.now;
      return;
    }
  }

  void manage_position(const StrategyContext& x, State& st, Intent& out) const {
    const Side s = opposite(st.side);
    const Ticks px = x.book.side(st.side).best().px + static_cast<Ticks>(sign(s) * p_.exit_slip_ticks);
    const Lots qty = held(x, st);
    if (!detail::CommonParams::sendable(x, px, qty)) { go_idle(x, st); return; }  // closed, or dust the venue would refuse
    double confidence = 1;
    const double support = x.f.valid ? signal_bps(x, st.side, confidence) : std::numeric_limits<double>::quiet_NaN();
    const bool expired = x.now - st.since >= static_cast<Nanos>(p_.max_hold_s * 1e9);
    if (st.phase == Phase::Holding && !expired && support > p_.exit_signal_bps) return;
    st.phase = Phase::Exiting;
    const double against = std::isfinite(support) ? -support : 0;
    out[s] = {px, qty, Tif::Ioc, common_.id, against - detail::Touch(x.book).half_bps - x.fees.taker_bps, 1.0};
  }

  detail::CommonParams common_;
  Params p_;
  std::array<State, kMaxInstruments> state_{};
};

// Trades a predicted mid-price return (model target return_bps), if it exceeds the round-trip cost.
class MomentumTaker final : public TakerBase {
 public:
  MomentumTaker(const std::string& instance, const Config& c, StrategyId id) : TakerBase(instance, c, id) {
    const std::string k = "strategy." + instance + ".";
    c.str(k + "model");  // required: throws when missing
    model_ = detail::load_model(c, k + "model", "return_bps");
    max_clipped_ = c.num(k + "max_clipped", max_clipped_);
    if (!(max_clipped_ >= 0)) throw std::runtime_error(k + "max_clipped must not be negative");
  }

 private:
  double signal_bps(const StrategyContext& x, Side s, double& confidence) const override {
    int clipped = 0;
    const double y = model_->predict(x.f, s, clipped);
    if (clipped > max_clipped_) return std::numeric_limits<double>::quiet_NaN();
    confidence = 1 - clipped / (max_clipped_ + 1);
    return y;
  }
  std::optional<LinearModel> model_;
  double max_clipped_ = 3;
};

// Large-tick followers: when one tick is worth several bps, the mid cannot follow a small move of
// the leader until a whole price level has been consumed. In between, the leader reveals a latent
// value the displayed price has not reached. This takes the stale level if the dislocation, scaled
// by the share expected to materialise, pays for the round trip.
class LatentValueTaker final : public TakerBase {
 public:
  LatentValueTaker(const std::string& instance, const Config& c, StrategyId id) : TakerBase(instance, c, id) {
    const std::string k = "strategy." + instance + ".";
    const auto get = [&](const char* key, double& v) { v = c.num(k + key, v); };
    get("capture", capture_); get("confidence", confidence_); get("min_leader_move_bps", min_leader_move_bps_);
    get("max_own_move_bps", max_own_move_bps_); get("min_tick_bps", min_tick_bps_);
    if (!(capture_ > 0 && capture_ <= 1) || !(confidence_ > 0 && confidence_ <= 1)) throw std::runtime_error(k + "capture and confidence must be in (0, 1]");
  }

 private:
  double signal_bps(const StrategyContext& x, Side s, double& confidence) const override {
    confidence = confidence_;
    return sign(s) * capture_ * x.f[F::Disloc60s];
  }
  bool entry_allowed(const StrategyContext& x, Side s) const override {
    return 1e4 / x.book.mid() >= min_tick_bps_ && sign(s) * x.f[F::LeaderRet10sBps] >= min_leader_move_bps_ &&
           sign(s) * x.f[F::Ret1sBps] <= max_own_move_bps_;
  }
  double capture_ = 0.8, confidence_ = 0.5, min_leader_move_bps_ = 2, max_own_move_bps_ = 1, min_tick_bps_ = 0.5;
};

inline std::unique_ptr<IStrategy> make_strategy(const std::string& instance, const Config& c, StrategyId id) {
  if (id >= kMaxStrategies) throw std::runtime_error("too many strategies");
  const std::string type = c.str("strategy." + instance + ".type", instance);
  if (type == "naive_maker") return std::make_unique<NaiveMaker>(instance, c, id);
  if (type == "passive_maker") return std::make_unique<PassiveMaker>(instance, c, id);
  if (type == "momentum_taker") return std::make_unique<MomentumTaker>(instance, c, id);
  if (type == "latent_value_taker") return std::make_unique<LatentValueTaker>(instance, c, id);
  throw std::runtime_error("unknown strategy type: " + type);
}

}  // namespace hft

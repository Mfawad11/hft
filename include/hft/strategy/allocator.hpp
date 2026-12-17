// Turns the intents of several strategies into one intent per instrument.
//
// Framework. Each side of each instrument has one slot and the strategies compete for it:
//
//   score = edge_bps * confidence * regime_multiplier * performance_multiplier
//
//  - edge_bps and confidence come from the strategy: expected net value of a fill after fees, and how
//    far it trusts that number. Costs, spread and volatility are already priced into them.
//  - regime_multiplier is configuration: the product of the strategy's multipliers for every flag
//    that is set. 0 switches the strategy off in that regime. All default to 1, since any other value
//    is a claim about the market that has to be demonstrated first.
//  - performance_multiplier is evidence: 1 unless realised markouts are negative, then falling with
//    their t-statistic to a floor, and 0 while suspended. It never exceeds 1, because rewarding
//    recent winners mostly rewards luck.
//
// A negative edge (a deliberate loss to reduce inventory) is divided by the multipliers instead, so
// that a lower multiplier always means a worse score.
//
// Winner takes the slot instead of blending. Sizes are never added up, and the result is cut to the
// remaining position room, so running more strategies cannot create more exposure than one could.
// An IOC that strictly reduces the net position outranks everything else on its side: it is an exit
// that has been decided, and a passive quote with a better score might never fill.
// If the two winners would trade with each other (bid >= ask), only the better ranked one survives.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/signal/regime.hpp"
#include "hft/strategy/strategy.hpp"

namespace hft {

struct AllocatorConfig {
  double memory_fills = 200;       // fills after which a markout's weight has fallen to 1/e
  double min_fills = 50;           // no judgement before this many
  double fills_per_cluster = 3;    // fills share price paths: effective sample = fills / this
  double suspend_t = 3.0;          // suspend when the t-statistic is below -this
  double cooldown_s = 3600;        // then start again with a clean record
  double performance_floor = 0.25; // multiplier just before suspension
  std::array<std::array<double, kNumRegimeFlags>, kMaxStrategies> regime_multiplier;

  AllocatorConfig() { for (auto& row : regime_multiplier) row.fill(1.0); }

  // Reads allocator.*; allocator.mult_<flag> applies to every strategy and
  // allocator.mult_<strategy>_<flag> overrides it for one. `names` is indexed by StrategyId.
  static AllocatorConfig from_config(const Config& c, std::span<const std::string> names) {
    if (names.size() > kMaxStrategies) throw std::runtime_error("too many strategies");
    AllocatorConfig a;
    const auto get = [&](const char* key, double& v) { v = c.num(std::string("allocator.") + key, v); };
    get("memory_fills", a.memory_fills); get("min_fills", a.min_fills); get("fills_per_cluster", a.fills_per_cluster);
    get("suspend_t", a.suspend_t); get("cooldown_s", a.cooldown_s); get("performance_floor", a.performance_floor);
    for (std::size_t f = 0; f < kNumRegimeFlags; ++f) {
      const double common = c.num(std::string("allocator.mult_") + kRegimeFlagNames[f], 1.0);
      for (std::size_t s = 0; s < names.size(); ++s)
        a.regime_multiplier[s][f] = c.num("allocator.mult_" + names[s] + "_" + kRegimeFlagNames[f], common);
    }
    a.validate();
    return a;
  }
  void validate() const {
    if (!(memory_fills >= 2) || !(min_fills >= 2) || !(fills_per_cluster >= 1) || !(suspend_t > 0) || !(cooldown_s > 0) ||
        !(performance_floor > 0 && performance_floor <= 1))
      throw std::runtime_error("allocator: parameter out of range");
    for (const auto& row : regime_multiplier)
      for (const double m : row) if (!(m >= 0 && std::isfinite(m))) throw std::runtime_error("allocator: multipliers must be finite and >= 0");
  }
};

class StrategyAllocator {
 public:
  StrategyAllocator(const AllocatorConfig& cfg, std::size_t n_strategies)
      : cfg_(cfg), n_(n_strategies), keep_(std::exp(-1.0 / cfg.memory_fills)) {
    cfg_.validate();
    if (n_ > kMaxStrategies) throw std::runtime_error("too many strategies");
  }

  // `intents` is indexed by StrategyId.
  void combine(std::span<const Intent> intents, const StrategyContext& x, Intent& out) {
    now_ = std::max(now_, x.now);
    std::array<Candidate, 2> best{};
    for (std::size_t id = 0; id < std::min(intents.size(), n_); ++id) {
      const double m = multiplier(static_cast<StrategyId>(id), x.regime);
      for (const Side s : {Side::Buy, Side::Sell}) {
        const QuoteIntent& q = intents[id][s];
        if (!q.active()) continue;
        const bool exits = is_aggressive(q.tif) && x.position * sign(s) < 0 && q.qty <= std::abs(x.position);
        if (m <= 0 && !exits) continue;  // a suspended strategy may still close what it opened
        Candidate c{&q, static_cast<StrategyId>(id), exits, score(q, m)};
        if (!std::isfinite(c.score)) continue;
        Candidate& b = best[static_cast<std::size_t>(s)];
        if (!b.q || outranks(c, b)) b = c;
      }
    }
    Candidate &bid = best[0], &ask = best[1];
    if (bid.q && ask.q && bid.q->px >= ask.q->px) (outranks(ask, bid) ? bid : ask).q = nullptr;
    out = {};
    for (const Side s : {Side::Buy, Side::Sell}) {
      const Candidate& c = best[static_cast<std::size_t>(s)];
      if (!c.q) continue;
      const Lots room = s == Side::Buy ? x.max_position - x.position : x.max_position + x.position;
      const Lots qty = std::min(c.q->qty, room);
      if (qty <= 0) continue;
      out[s] = *c.q;
      out[s].qty = qty;
      out[s].strategy = c.id;
    }
  }

  // Realised value of one fill: its markout at the strategy's own horizon after fees, in bps in the
  // direction of the trade. Time is taken from the latest combine().
  void on_fill_markout(StrategyId id, double net_bps) {
    if (id >= n_ || !std::isfinite(net_bps)) return;
    Record& r = records_[id];
    if (now_ < r.suspended_until) return;  // late markouts of fills that led to the suspension
    r.w = keep_ * r.w + 1;
    r.w2 = keep_ * keep_ * r.w2 + 1;
    r.x = keep_ * r.x + net_bps;
    r.xx = keep_ * r.xx + net_bps * net_bps;
    ++r.fills;
    if (static_cast<double>(r.fills) >= cfg_.min_fills && t_stat(r) < -cfg_.suspend_t) {
      const std::uint64_t times = r.suspensions + 1;
      r = {};
      r.suspensions = times;
      r.suspended_until = now_ + static_cast<Nanos>(cfg_.cooldown_s * 1e9);
    }
  }

  struct Stats {
    double mean_bps = 0, t_stat = 0, multiplier = 1;
    std::uint64_t fills = 0, suspensions = 0;  // fills since the last clean start
    bool suspended = false;
  };
  Stats stats(StrategyId id) const {
    const Record& r = records_.at(id);
    return {r.w > 0 ? r.x / r.w : 0, t_stat(r), performance(r), r.fills, r.suspensions, now_ < r.suspended_until};
  }
  bool suspended(StrategyId id) const { return now_ < records_.at(id).suspended_until; }

 private:
  struct Record {
    double w = 0, w2 = 0, x = 0, xx = 0;
    std::uint64_t fills = 0, suspensions = 0;
    Nanos suspended_until = std::numeric_limits<Nanos>::min();
  };
  struct Candidate {
    const QuoteIntent* q = nullptr;
    StrategyId id = 0;
    bool exits = false;
    double score = 0;
  };
  static bool outranks(const Candidate& a, const Candidate& b) { return a.exits != b.exits ? a.exits : a.score > b.score; }

  static double score(const QuoteIntent& q, double m) {
    const double scale = std::max(q.confidence * m, 1e-9);
    return q.edge_bps >= 0 ? q.edge_bps * scale : q.edge_bps / scale;
  }
  double multiplier(StrategyId id, const RegimeState& regime) const {
    double m = performance(records_[id]);
    for (std::size_t f = 0; f < kNumRegimeFlags; ++f) if (regime.flags >> f & 1) m *= cfg_.regime_multiplier[id][f];
    return m;
  }
  double performance(const Record& r) const {
    if (now_ < r.suspended_until) return 0;
    if (static_cast<double>(r.fills) < cfg_.min_fills) return 1;
    return 1 - (1 - cfg_.performance_floor) * std::clamp(-t_stat(r) / cfg_.suspend_t, 0.0, 1.0);
  }
  // Mean over standard error with Kish's effective sample size, deflated for clustered fills.
  double t_stat(const Record& r) const {
    if (r.fills < 2) return 0;
    const double mean = r.x / r.w;
    const double var = std::max(r.xx / r.w - mean * mean, 0.0);
    const double n_eff = r.w * r.w / r.w2 / cfg_.fills_per_cluster;
    const double se = std::sqrt(std::max(var, 1e-12) / n_eff);
    return mean / se;
  }

  AllocatorConfig cfg_;
  std::size_t n_;
  double keep_;
  Nanos now_ = std::numeric_limits<Nanos>::min() / 2;
  std::array<Record, kMaxStrategies> records_{};
};

}  // namespace hft

// Strategy plug-in contract. Strategies are pure decision functions of the context: they own no
// orders, talk to no gateway and cannot bypass allocation, execution or risk.
#pragma once
#include <array>
#include <string_view>

#include "hft/core/orders.hpp"
#include "hft/md/book.hpp"
#include "hft/signal/feature_ids.hpp"

namespace hft {

enum RegimeFlag : std::uint16_t {
  kRegimeWarmup = 1 << 0,
  kRegimeHighVol = 1 << 1,
  kRegimeLowVol = 1 << 2,
  kRegimeTrending = 1 << 3,
  kRegimeMeanReverting = 1 << 4,
  kRegimeIlliquid = 1 << 5,        // depth well below its own average
  kRegimeWideSpread = 1 << 6,
  kRegimeLiquidityShock = 1 << 7,  // sudden depth collapse
  kRegimeAbnormal = 1 << 8,        // extreme volatility or activity: nothing should trade
};

struct RegimeState {
  std::uint16_t flags = kRegimeWarmup;
  double efficiency = 0;  // Kaufman efficiency ratio in [0,1]; high = trending
  bool any(std::uint16_t mask) const { return (flags & mask) != 0; }
};

struct StrategyContext {
  InstrId instr;
  Nanos now;  // local time
  const InstrumentSpec& spec;
  const L2Book& book;  // valid() is guaranteed
  const FeatureVector& f;
  const RegimeState& regime;
  FeeSchedule fees;
  Lots position;      // net filled position
  Lots max_position;  // absolute limit the strategy should respect (risk enforces its own)
};

// Desired resting or aggressive order on one side. qty == 0: want nothing there.
struct QuoteIntent {
  Ticks px = 0;
  Lots qty = 0;
  Tif tif = Tif::PostOnly;
  StrategyId strategy = 0;
  double edge_bps = 0;    // expected net edge per unit notional AFTER fees, conditional on a fill
  double confidence = 0;  // [0,1]
  bool reduce_only = false;  // the venue, too, must refuse it if it would open a position
  bool active() const { return qty > 0; }
};

struct Intent {
  std::array<QuoteIntent, 2> side{};  // indexed by Side
  QuoteIntent& operator[](Side s) { return side[static_cast<std::size_t>(s)]; }
  const QuoteIntent& operator[](Side s) const { return side[static_cast<std::size_t>(s)]; }
};

class IStrategy {
 public:
  virtual ~IStrategy() = default;
  virtual std::string_view name() const = 0;
  virtual void evaluate(const StrategyContext& ctx, Intent& out) = 0;  // out arrives cleared
};

}  // namespace hft

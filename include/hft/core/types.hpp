// Fundamental value types. Prices and quantities are integers (ticks / lots) everywhere on the
// hot path: exact comparison, no rounding drift, cheap arithmetic. Doubles appear only in signal
// mathematics and money aggregation.
#pragma once
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace hft {

using Nanos = std::int64_t;   // UTC nanoseconds unless a name says otherwise
using Ticks = std::int32_t;   // price in units of tick_size
using Lots = std::int64_t;    // quantity in units of lot_size
using InstrId = std::uint8_t;
using OrderId = std::uint64_t;
using StrategyId = std::uint8_t;

inline constexpr Nanos kMicro = 1'000;
inline constexpr Nanos kMilli = 1'000'000;
inline constexpr Nanos kSecond = 1'000'000'000;
inline constexpr Nanos kDay = 86'400 * kSecond;
inline constexpr std::size_t kMaxInstruments = 8;
inline constexpr std::size_t kMaxStrategies = 8;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }
constexpr int sign(Side s) { return s == Side::Buy ? 1 : -1; }
constexpr const char* to_string(Side s) { return s == Side::Buy ? "Buy" : "Sell"; }

// A decimal string "0.1237" is parsed as an integer with `decimals` fractional digits and divided
// by `unit` (the tick or lot expressed in that integer scale). Exact for any decimal tick.
struct DecimalScale {
  int decimals = 0;
  std::int64_t unit = 1;

  static DecimalScale from_step(double step) {
    if (!(step > 0)) throw std::invalid_argument("step must be positive");
    for (int d = 0; d <= 10; ++d) {
      const double scaled = step * std::pow(10.0, d);
      const double rounded = std::round(scaled);
      if (rounded >= 1 && std::abs(scaled - rounded) < 1e-6 * rounded)
        return {d, static_cast<std::int64_t>(rounded)};
    }
    throw std::invalid_argument("step not representable with 10 decimals");
  }
};

struct InstrumentSpec {
  std::string symbol;
  double tick_size = 0;
  double lot_size = 0;
  double min_notional = 5.0;
  DecimalScale px_scale{};
  DecimalScale qty_scale{};

  static InstrumentSpec make(std::string sym, double tick, double lot, double min_notional = 5.0) {
    return {std::move(sym), tick, lot, min_notional, DecimalScale::from_step(tick),
            DecimalScale::from_step(lot)};
  }
  double price(double ticks) const { return ticks * tick_size; }
  double qty(Lots lots) const { return static_cast<double>(lots) * lot_size; }
  double notional(double ticks, Lots lots) const { return price(ticks) * qty(lots); }
};

}  // namespace hft

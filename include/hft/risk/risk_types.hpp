// Vocabulary of the independent risk layer. Execution depends only on IRiskGate.
#pragma once
#include "hft/core/orders.hpp"

namespace hft {

enum class RiskState : std::uint8_t {
  Disarmed,    // initial state; rejects everything until arm() with a reconciled account
  Normal,
  ReduceOnly,  // only orders that strictly reduce absolute position
  Halted,      // kill switch: latched, cleared only by an explicit operator re-arm
};

enum class RiskReject : std::uint8_t {
  None, NotArmed, Halted, ReduceOnly, InvalidOrder, MaxOrderNotional, MaxPosition, MaxGrossExposure, MaxLeverage,
  StrategyCapital, StrategySuspended, PriceBand, MaxSpread, MaxSlippage, StaleData, NoMark, RateLimit, MaxOpenOrders,
  Volatility, Connectivity, Latency, Count
};

enum class KillReason : std::uint8_t {
  None, Manual, DailyLoss, Drawdown, PositionMismatch, RejectStorm, StaleData, Connectivity, ModelInstability,
  InternalError, Count
};

constexpr const char* to_string(RiskState s) {
  constexpr const char* n[] = {"Disarmed", "Normal", "ReduceOnly", "Halted"};
  return n[static_cast<int>(s)];
}
constexpr const char* to_string(RiskReject r) {
  constexpr const char* n[] = {"None", "NotArmed", "Halted", "ReduceOnly", "InvalidOrder", "MaxOrderNotional", "MaxPosition",
    "MaxGrossExposure", "MaxLeverage", "StrategyCapital", "StrategySuspended", "PriceBand", "MaxSpread", "MaxSlippage",
    "StaleData", "NoMark", "RateLimit", "MaxOpenOrders", "Volatility", "Connectivity", "Latency"};
  return n[static_cast<int>(r)];
}
constexpr const char* to_string(KillReason r) {
  constexpr const char* n[] = {"None", "Manual", "DailyLoss", "Drawdown", "PositionMismatch", "RejectStorm", "StaleData",
    "Connectivity", "ModelInstability", "InternalError"};
  return n[static_cast<int>(r)];
}

class IRiskGate {
 public:
  virtual ~IRiskGate() = default;
  // Last step before transmission, for every order without exception. On None the order's full
  // quantity is reserved against exposure limits until terminal exec reports release it.
  virtual RiskReject check_and_reserve(const OrderRequest& o, Nanos now) = 0;
  // The gateway refused to transmit an approved order: drop its reservation.
  virtual void release(OrderId id) = 0;
};

}  // namespace hft

// Order-entry contract shared by strategies, execution, risk, simulator and venue adapters.
#pragma once
#include <array>

#include "hft/core/types.hpp"

namespace hft {

// There is deliberately no naked market order: aggressive orders are IOC/FOK limits whose price is
// the worst acceptable fill.
enum class Tif : std::uint8_t { PostOnly, Gtc, Ioc, Fok };
constexpr bool is_aggressive(Tif t) { return t == Tif::Ioc || t == Tif::Fok; }

struct FeeSchedule {
  double maker_bps = 0;  // positive = cost, negative = rebate
  double taker_bps = 0;
};

struct OrderRequest {
  OrderId id = 0;  // client order id: unique and strictly increasing, also across restarts
  InstrId instr = 0;
  Side side = Side::Buy;
  Tif tif = Tif::PostOnly;
  StrategyId strategy = 0;
  bool reduce_only = false;
  Ticks px = 0;
  Lots qty = 0;
  Nanos decision_ns = 0;  // local time of the market event that caused this order
};

enum class ExecType : std::uint8_t {
  Ack,           // order is live
  Reject,        // terminal: never became live
  Fill,          // last_qty traded at last_px; terminal when leaves_qty == 0
  Cancelled,     // terminal: user cancel, IOC/FOK remainder, or venue-initiated
  CancelReject,  // cancel refused (usually already terminal); the order keeps its state
};

enum class VenueReason : std::uint8_t {
  None, PostOnlyWouldCross, InsufficientMargin, RateLimited, InvalidParams, UnknownOrder, NotConnected, Other
};

struct ExecReport {
  OrderId id = 0;
  std::uint64_t exec_id = 0;  // unique per fill, 0 otherwise. Reports may be duplicated or reordered.
  InstrId instr = 0;
  Side side = Side::Buy;
  ExecType type = ExecType::Ack;
  VenueReason reason = VenueReason::None;
  bool maker = false;
  Ticks last_px = 0;
  Lots last_qty = 0;
  Lots cum_qty = 0;     // total filled including this report
  Lots leaves_qty = 0;  // remaining live quantity after this report
  double fee = 0;       // quote currency, positive = cost
  Nanos exch_ns = 0;
  Nanos recv_ns = 0;    // local time at which the client learns about it
};

struct OpenOrderInfo {
  OrderId id = 0;
  InstrId instr = 0;
  Side side = Side::Buy;
  Ticks px = 0;
  Lots qty = 0;
  Lots cum_qty = 0;
};

// The venue's authoritative view, used for reconciliation at start-up and after any uncertainty.
struct AccountSnapshot {
  static constexpr std::size_t kMaxOpen = 256;
  Nanos exch_ns = 0;  // venue state as of this time; later execs are not included
  Nanos recv_ns = 0;
  bool complete = false;  // false: truncated or failed query; must NOT be used to reconcile
  std::array<Lots, kMaxInstruments> position{};
  std::size_t n_open = 0;
  std::array<OpenOrderInfo, kMaxOpen> open{};
};

class IExecListener {
 public:
  virtual ~IExecListener() = default;
  virtual void on_exec(const ExecReport& r) = 0;
  virtual void on_account(const AccountSnapshot& s) = 0;
  virtual void on_gateway_state(bool connected, Nanos now) = 0;
};

// Asynchronous order entry. Results arrive through IExecListener. A `false` return guarantees the
// request was NOT transmitted; `true` guarantees nothing except that it may have been.
class IOrderGateway {
 public:
  virtual ~IOrderGateway() = default;
  virtual bool send(const OrderRequest& o, Nanos now) = 0;
  virtual bool cancel(OrderId id, InstrId instr, Nanos now) = 0;
  virtual bool cancel_all(Nanos now) = 0;
  virtual bool request_account(Nanos now) = 0;  // answered by on_account
  virtual bool connected() const = 0;
};

}  // namespace hft

// Profit and loss accounting by instrument and by strategy.
//
// The ground truth is cash: every fill moves `qty * px` between cash and position, both exact
// integers (lots, tick-lots), so
//     total PnL before costs = cash + position * mark
// holds without rounding and is additive over strategies. Average cost only decides how that total is
// split into realised and unrealised. Each strategy owns a virtual sub-position; when two strategies
// hold opposite positions the net book is flat and calls the result realised while the strategy books
// still call it unrealised. The splits differ, the totals do not.
//
// Fees and funding are stored as integer nano-units of quote currency for the same reason.
// Range: |cash| < 9.2e18 tick-lots and costs < 9.2e9 quote units, far beyond any permitted exposure.
#pragma once
#include <array>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <span>
#include <stdexcept>

#include "hft/exec/order_manager.hpp"

namespace hft {

struct Pnl {
  double realized = 0;    // before fees and funding
  double unrealized = 0;
  double fees = 0;        // positive = paid
  double funding = 0;     // positive = paid
  double net() const { return realized + unrealized - fees - funding; }
  Pnl& operator+=(const Pnl& o) {
    realized += o.realized; unrealized += o.unrealized; fees += o.fees; funding += o.funding;
    return *this;
  }
};

// A round trip runs from flat to flat (a fill through zero ends one and starts the next). Its result is
// net of the fees and funding paid during it, so it does not depend on how orders were sliced.
struct TripStats {
  std::uint64_t trips = 0, wins = 0, losses = 0;  // trips - wins - losses broke exactly even
  double gross_profit = 0;                        // sum of winning trips
  double gross_loss = 0;                          // sum of losing trips, as a positive number
  // Empty while undefined: no trips yet, or no losing trip to divide by.
  std::optional<double> win_rate() const { return trips ? std::optional(static_cast<double>(wins) / static_cast<double>(trips)) : std::nullopt; }
  std::optional<double> profit_factor() const { return gross_loss > 0 ? std::optional(gross_profit / gross_loss) : std::nullopt; }
  TripStats& operator+=(const TripStats& o) {
    trips += o.trips; wins += o.wins; losses += o.losses;
    gross_profit += o.gross_profit; gross_loss += o.gross_loss;
    return *this;
  }
};

// One position with average-cost accounting. Quantities in lots, prices in ticks.
class PositionBook {
 public:
  void set_unit_value(double quote_per_tick_lot) { unit_ = quote_per_tick_lot; }

  void fill(Side side, Ticks px, Lots qty, std::int64_t fee_nano, bool maker) {
    ++fills_;
    maker_fills_ += maker;
    volume_ += qty;
    turnover_ += std::int64_t{px} * qty;
    move(sign(side) * qty, px, fee_nano);
  }
  // Changes the position at `px` without a trade, fee or PnL at that price.
  void move(Lots dq, Ticks px, std::int64_t fee_nano = 0) {
    const bool through_zero = (pos_ > 0 && dq < -pos_) || (pos_ < 0 && dq > -pos_);
    if (!through_zero) { trade(dq, px, fee_nano); return; }
    const Lots close = -pos_;
    const auto close_fee = static_cast<std::int64_t>(std::llround(static_cast<double>(fee_nano) * (static_cast<double>(close) / static_cast<double>(dq))));
    trade(close, px, close_fee);
    trade(dq - close, px, fee_nano - close_fee);
  }
  void pay_funding(std::int64_t nano) { funding_ += nano; }

  Lots position() const { return pos_; }
  double avg_px() const { return pos_ ? open_cost_ / static_cast<double>(pos_) : 0; }  // ticks
  Pnl pnl(double mark_ticks) const {
    Pnl p;
    p.realized = (static_cast<double>(cash_) + open_cost_) * unit_;
    if (pos_ != 0) p.unrealized = (static_cast<double>(pos_) * mark_ticks - open_cost_) * unit_;
    p.fees = static_cast<double>(fees_) * 1e-9;
    p.funding = static_cast<double>(funding_) * 1e-9;
    return p;
  }
  const TripStats& trips() const { return trips_; }
  std::uint64_t fills() const { return fills_; }
  std::uint64_t maker_fills() const { return maker_fills_; }
  Lots volume() const { return volume_; }                                         // lots traded, both sides
  double turnover() const { return static_cast<double>(turnover_) * unit_; }      // quote currency

  std::int64_t cash_tick_lots() const { return cash_; }
  std::int64_t fees_nano() const { return fees_; }
  std::int64_t funding_nano() const { return funding_; }

 private:
  // dq opens, adds, reduces or exactly closes; it never crosses zero.
  void trade(Lots dq, Ticks px, std::int64_t fee_nano) {
    if (dq == 0) return;
    if (pos_ == 0) { trip_cash_ = cash_; trip_costs_ = fees_ + funding_; }
    const Lots next = pos_ + dq;
    cash_ -= dq * px;
    fees_ += fee_nano;
    if (next == 0) open_cost_ = 0;  // exact again whenever flat: no drift over a long run
    else if (std::llabs(next) > std::llabs(pos_)) open_cost_ += static_cast<double>(dq * px);
    else open_cost_ *= static_cast<double>(next) / static_cast<double>(pos_);
    pos_ = next;
    if (next != 0) return;
    const double result = static_cast<double>(cash_ - trip_cash_) * unit_ - static_cast<double>(fees_ + funding_ - trip_costs_) * 1e-9;
    ++trips_.trips;
    if (result > 0) { ++trips_.wins; trips_.gross_profit += result; }
    else if (result < 0) { ++trips_.losses; trips_.gross_loss -= result; }
  }

  double unit_ = 0;
  Lots pos_ = 0;
  std::int64_t cash_ = 0;   // minus what was paid for the position, tick-lots
  double open_cost_ = 0;    // position * average price, signed, tick-lots
  std::int64_t fees_ = 0, funding_ = 0;
  std::int64_t trip_cash_ = 0, trip_costs_ = 0;
  std::int64_t turnover_ = 0;
  Lots volume_ = 0;
  std::uint64_t fills_ = 0, maker_fills_ = 0;
  TripStats trips_{};
};

class Ledger {
 public:
  static constexpr std::size_t kOwners = kMaxStrategies + 1;  // the last one is kUnattributed

  explicit Ledger(std::span<const InstrumentSpec> specs) : n_(specs.size()) {
    if (specs.empty() || specs.size() > kMaxInstruments) throw std::invalid_argument("ledger: instrument count");
    for (std::size_t i = 0; i < n_; ++i) {
      unit_[i] = specs[i].tick_size * specs[i].lot_size;
      net_[i].set_unit_value(unit_[i]);
      for (auto& owner : owned_) owner[i].set_unit_value(unit_[i]);
    }
  }

  // Books what OrderManager::on_exec actually applied; a no-op for duplicates and non-fills.
  void on_exec(const ExecReport& r, const ApplyResult& applied) {
    if (applied.fill_qty <= 0) return;
    const OrderRequest& o = applied.order->req;
    const auto fee = static_cast<std::int64_t>(std::llround(r.fee * 1e9));
    net_[o.instr].fill(o.side, r.last_px, applied.fill_qty, fee, r.maker);
    book(o.strategy, o.instr).fill(o.side, r.last_px, applied.fill_qty, fee, r.maker);
  }
  // Longs pay when rate > 0. Each strategy is charged on its own virtual position; the net charge is
  // the sum of those, which equals position * mark * rate. Returns false, booking nothing, when a
  // position exists but the charge is not a finite number (no mark yet, e.g. right after recovery).
  bool on_funding(InstrId i, double rate, double mark_ticks) {
    if (!std::isfinite(rate * mark_ticks)) return net_[i].position() == 0;
    std::int64_t total = 0;
    for (auto& owner : owned_) {
      if (owner[i].position() == 0) continue;
      const auto paid = static_cast<std::int64_t>(std::llround(static_cast<double>(owner[i].position()) * mark_ticks * unit_[i] * rate * 1e9));
      owner[i].pay_funding(paid);
      total += paid;
    }
    net_[i].pay_funding(total);
    return true;
  }
  // Position that changed outside our own order flow: start-up baseline or an operator-approved
  // correction. Enters at `px`, so it has no PnL effect at that price.
  void adjust(InstrId i, StrategyId owner, Lots delta, Ticks px) {
    net_[i].move(delta, px);
    book(owner, i).move(delta, px);
  }

  const PositionBook& net(InstrId i) const { return net_[i]; }
  const PositionBook& owned(StrategyId s, InstrId i) const { return owned_[owner_index(s)][i]; }
  Lots position(InstrId i) const { return net_[i].position(); }
  Lots strategy_position(StrategyId s, InstrId i) const { return owned_[owner_index(s)][i].position(); }

  // `marks` holds one price per instrument in ticks. A missing mark (NaN) is fine while flat and makes
  // the result NaN otherwise: an unknown PnL must not look like a number.
  Pnl portfolio_pnl(std::span<const double> marks) const { return sum(net_, marks); }
  Pnl strategy_pnl(StrategyId s, std::span<const double> marks) const { return sum(owned_[owner_index(s)], marks); }
  TripStats portfolio_trips() const { return trips(net_); }
  TripStats strategy_trips(StrategyId s) const { return trips(owned_[owner_index(s)]); }
  std::uint64_t strategy_fills(StrategyId s) const { return fills(owned_[owner_index(s)]); }
  std::uint64_t portfolio_fills() const { return fills(net_); }

  // Signed position value in quote currency.
  double notional(InstrId i, double mark_ticks) const {
    const Lots p = net_[i].position();
    return p == 0 ? 0.0 : static_cast<double>(p) * mark_ticks * unit_[i];
  }
  double gross_exposure(std::span<const double> marks) const {
    double g = 0;
    for (std::size_t i = 0; i < n_; ++i) g += std::abs(notional(static_cast<InstrId>(i), marks[i]));
    return g;
  }
  double net_exposure(std::span<const double> marks) const {
    double g = 0;
    for (std::size_t i = 0; i < n_; ++i) g += notional(static_cast<InstrId>(i), marks[i]);
    return g;
  }

  // Invariant: strategy books add up to the net book exactly, in integers.
  bool attribution_is_exact() const {
    for (std::size_t i = 0; i < n_; ++i) {
      Lots pos = 0;
      std::int64_t cash = 0, fees = 0, funding = 0;
      for (const auto& owner : owned_) {
        pos += owner[i].position();
        cash += owner[i].cash_tick_lots();
        fees += owner[i].fees_nano();
        funding += owner[i].funding_nano();
      }
      const PositionBook& n = net_[i];
      if (pos != n.position() || cash != n.cash_tick_lots() || fees != n.fees_nano() || funding != n.funding_nano()) return false;
    }
    return true;
  }

 private:
  using Row = std::array<PositionBook, kMaxInstruments>;

  static std::size_t owner_index(StrategyId s) { return std::min<std::size_t>(s, kUnattributed); }
  PositionBook& book(StrategyId s, InstrId i) { return owned_[owner_index(s)][i]; }
  Pnl sum(const Row& row, std::span<const double> marks) const {
    Pnl p;
    for (std::size_t i = 0; i < n_; ++i) p += row[i].pnl(marks[i]);
    return p;
  }
  TripStats trips(const Row& row) const {
    TripStats t;
    for (std::size_t i = 0; i < n_; ++i) t += row[i].trips();
    return t;
  }
  std::uint64_t fills(const Row& row) const {
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < n_; ++i) n += row[i].fills();
    return n;
  }

  std::size_t n_;
  std::array<double, kMaxInstruments> unit_{};
  Row net_{};
  std::array<Row, kOwners> owned_{};
};

}  // namespace hft

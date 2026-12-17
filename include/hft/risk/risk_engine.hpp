// Independent pre-trade gate and real-time risk monitor. Policy table: docs/contracts.md.
//
// Independence: all state is derived from the orders this class approved, venue reports and market
// data. It never reads the order manager, the allocator or a strategy, so a bug there surfaces as a
// rejection or a halt instead of a silently widened limit.
//
// Fail closed: the engine starts Disarmed; an unknown mark, volatility or connection state rejects;
// comparisons are written so that NaN rejects.
//
// Exposure is always the worst case: the filled position plus every outstanding order on the side
// that would extend it, valued at the current mid.
//
// Single threaded, no allocation after construction (except the operator note of a re-arm). A kill
// request raised on another thread must be handed to the engine thread.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/md/book.hpp"
#include "hft/risk/risk_types.hpp"

namespace hft {

// Every field is required in the configuration. There are no defaults in code on purpose: a limit
// somebody forgot must stop start-up, not fall back to a number nobody chose.
struct RiskLimits {
  double max_order_notional = 0;     // quote currency, one order
  double max_position_notional = 0;  // one instrument, worst case
  double max_gross_exposure = 0;     // all instruments, worst case
  double max_leverage = 0;           // worst-case gross exposure / equity
  bool allow_leverage = false;       // must be true for max_leverage > 1
  double max_daily_loss = 0;         // quote currency per UTC day, all costs included -> Halted
  double soft_drawdown = 0;          // fraction of peak equity -> ReduceOnly
  double max_drawdown = 0;           // fraction of peak equity -> Halted
  double max_orders_per_s = 0;       // token bucket refill rate
  std::int64_t order_burst = 0;      // token bucket size
  std::int64_t max_open_orders = 0;
  double strategy_max_notional = 0;    // one strategy, worst case over all instruments
  double strategy_max_daily_loss = 0;  // quote currency per UTC day -> strategy suspended
  double price_band_bps = 0;           // |limit price - mid|
  double max_spread_bps = 0;
  double max_slippage_bps = 0;  // how far beyond the opposite touch a non-post-only limit may reach
  Nanos max_data_age = 0;       // local time since the last book update
  Nanos max_feed_delay = 0;     // |local - exchange| time of an update; includes clock error
  double max_vol_bps = 0;       // bps per sqrt(second)
  Nanos max_tick_to_order = 0;
  std::int64_t latency_breaches = 0;  // trips when slow decisions outnumber fast ones by this many
  std::int64_t reject_storm_count = 0;
  Nanos reject_storm_window = 0;
  Nanos breaker_cooldown = 0;  // a breaker clears once its condition has been gone this long
  Nanos inflight_grace = 0;    // how long venue messages may be in flight before absence means loss
  bool flatten_on_halt = false;  // permit reduce-only IOC/FOK orders while Halted (see flatten_allowed)

  static RiskLimits from_config(const Config& c) {
    auto duration = [&](const char* key, Nanos unit) {
      const double v = c.num(key) * static_cast<double>(unit);
      if (!(v >= 1 && v < 1e18)) throw std::invalid_argument(std::string("risk limit out of range: ") + key);
      return static_cast<Nanos>(v);
    };
    RiskLimits l;
    l.max_order_notional = c.num("risk.max_order_notional");
    l.max_position_notional = c.num("risk.max_position_notional");
    l.max_gross_exposure = c.num("risk.max_gross_exposure");
    l.max_leverage = c.num("risk.max_leverage");
    l.allow_leverage = c.flag("risk.allow_leverage");
    l.max_daily_loss = c.num("risk.max_daily_loss");
    l.soft_drawdown = c.num("risk.soft_drawdown");
    l.max_drawdown = c.num("risk.max_drawdown");
    l.max_orders_per_s = c.num("risk.max_orders_per_s");
    l.order_burst = c.integer("risk.order_burst");
    l.max_open_orders = c.integer("risk.max_open_orders");
    l.strategy_max_notional = c.num("risk.strategy_max_notional");
    l.strategy_max_daily_loss = c.num("risk.strategy_max_daily_loss");
    l.price_band_bps = c.num("risk.price_band_bps");
    l.max_spread_bps = c.num("risk.max_spread_bps");
    l.max_slippage_bps = c.num("risk.max_slippage_bps");
    l.max_data_age = duration("risk.max_data_age_ms", kMilli);
    l.max_feed_delay = duration("risk.max_feed_delay_ms", kMilli);
    l.max_vol_bps = c.num("risk.max_vol_bps");
    l.max_tick_to_order = duration("risk.max_tick_to_order_us", kMicro);
    l.latency_breaches = c.integer("risk.latency_breaches");
    l.reject_storm_count = c.integer("risk.reject_storm_count");
    l.reject_storm_window = duration("risk.reject_storm_window_s", kSecond);
    l.breaker_cooldown = duration("risk.breaker_cooldown_ms", kMilli);
    l.inflight_grace = duration("risk.inflight_grace_ms", kMilli);
    l.flatten_on_halt = c.flag("risk.flatten_on_halt");
    l.validate();
    return l;
  }

  void validate() const {
    auto require = [](bool ok, const std::string& what) {
      if (!ok) throw std::invalid_argument("risk limits: " + what);
    };
    const std::pair<const char*, double> positive[] = {
        {"max_order_notional", max_order_notional},
        {"max_position_notional", max_position_notional},
        {"max_gross_exposure", max_gross_exposure},
        {"max_leverage", max_leverage},
        {"max_daily_loss", max_daily_loss},
        {"soft_drawdown", soft_drawdown},
        {"max_drawdown", max_drawdown},
        {"max_orders_per_s", max_orders_per_s},
        {"strategy_max_notional", strategy_max_notional},
        {"strategy_max_daily_loss", strategy_max_daily_loss},
        {"price_band_bps", price_band_bps},
        {"max_spread_bps", max_spread_bps},
        {"max_slippage_bps", max_slippage_bps},
        {"max_data_age", static_cast<double>(max_data_age)},
        {"max_feed_delay", static_cast<double>(max_feed_delay)},
        {"max_vol_bps", max_vol_bps},
        {"max_tick_to_order", static_cast<double>(max_tick_to_order)},
        {"reject_storm_window", static_cast<double>(reject_storm_window)},
        {"breaker_cooldown", static_cast<double>(breaker_cooldown)},
        {"inflight_grace", static_cast<double>(inflight_grace)}};
    for (const auto& [name, v] : positive)
      require(std::isfinite(v) && v > 0, std::string(name) + " must be finite and positive");
    require(soft_drawdown < max_drawdown, "soft_drawdown must be below max_drawdown");
    require(max_drawdown < 1, "max_drawdown is a fraction of peak equity and must be below 1");
    require(max_order_notional <= max_position_notional, "max_order_notional exceeds max_position_notional");
    require(max_position_notional <= max_gross_exposure, "max_position_notional exceeds max_gross_exposure");
    require(strategy_max_notional <= max_gross_exposure, "strategy_max_notional exceeds max_gross_exposure");
    require(strategy_max_daily_loss <= max_daily_loss, "strategy_max_daily_loss exceeds max_daily_loss");
    require(max_slippage_bps <= price_band_bps, "max_slippage_bps exceeds price_band_bps");
    require(max_leverage <= 1 || allow_leverage, "max_leverage > 1 needs allow_leverage = true");
    require(max_orders_per_s <= 1e6, "max_orders_per_s above 1e6");
    require(order_burst >= 1 && order_burst <= 100'000, "order_burst outside [1, 100000]");
    require(max_open_orders >= 1 && max_open_orders <= static_cast<std::int64_t>(AccountSnapshot::kMaxOpen),
            "max_open_orders outside [1, " + std::to_string(AccountSnapshot::kMaxOpen) + "]");
    require(latency_breaches >= 1, "latency_breaches must be at least 1");
    require(reject_storm_count >= 1 && reject_storm_count <= 4096, "reject_storm_count outside [1, 4096]");
  }
};

class RiskEngine final : public IRiskGate {
 public:
  // Owner of positions and orders inherited from an account snapshot.
  static constexpr std::size_t kUnattributed = kMaxStrategies;

  struct LimitUse {
    std::string_view name;
    double value;
    double limit;
    std::string_view unit;
  };
  struct Breaker {
    std::string_view name;
    bool tripped;
  };

  RiskEngine(const RiskLimits& limits, std::span<const InstrumentSpec> specs, double capital)
      : lim_(limits), n_(specs.size()), capital_(capital), equity_(capital), peak_(capital), day_start_equity_(capital) {
    lim_.validate();
    if (n_ == 0 || n_ > kMaxInstruments) throw std::invalid_argument("risk: unsupported number of instruments");
    if (!std::isfinite(capital) || capital <= 0) throw std::invalid_argument("risk: capital must be finite and positive");
    for (std::size_t i = 0; i < n_; ++i) {
      const double unit = specs[i].tick_size * specs[i].lot_size;
      // The upper bound keeps every lot count that passes the notional checks exact in a double.
      if (!std::isfinite(unit) || unit <= 0 || lim_.max_gross_exposure / unit > 4e15)
        throw std::invalid_argument("risk: unusable tick or lot size for " + specs[i].symbol);
      inst_[i].unit = unit;
    }
    token_cost_ = std::max<Nanos>(1, std::llround(1e9 / lim_.max_orders_per_s));
    credit_ = token_cost_ * lim_.order_burst;
    slots_.resize(kSlots);
    fills_.resize(kFills);
    reject_times_.assign(static_cast<std::size_t>(lim_.reject_storm_count), std::numeric_limits<Nanos>::min() / 2);
  }

  // ---------------------------------------------------------------- pre-trade gate

  RiskReject check_and_reserve(const OrderRequest& o, Nanos t) override {
    const Nanos now = touch(t);
    Slot* slot = nullptr;
    const RiskReject verdict = check(o, now, slot);
    ++decisions_[static_cast<std::size_t>(verdict)];
    if (verdict != RiskReject::None) return verdict;
    credit_ -= token_cost_;
    last_id_ = o.id;
    issued_ = true;
    open_slot(*slot, o.id, o.instr, o.side, o.strategy, o.qty, 0, now);
    return RiskReject::None;
  }

  void release(OrderId id) override {
    Slot* s = find(id);
    if (!s || !s->open || s->filled != 0) return;  // anything else is not a clean non-transmission
    s->released = true;
    close(*s, 0, now_);
  }

  // ---------------------------------------------------------------- lifecycle

  // Disarmed -> Normal. Refuses an incomplete snapshot, one older than a fill already reported to us,
  // and one holding a position in an instrument without a fresh mark. `capital` passed at construction
  // is taken as the account equity at this moment; inherited positions are valued from the current mid.
  bool arm(const AccountSnapshot& s, Nanos t) {
    const Nanos now = touch(t);
    if (state_ != RiskState::Disarmed || !can_sync(s, now)) return false;
    sync(s);
    return resume(now);
  }

  // Halted -> Normal, by explicit operator decision. Accounting is continued, positions and open orders
  // are replaced by the venue's. A daily loss limit stays a daily limit: while the current UTC day is
  // beyond it this returns false. Only a drawdown halt resets the equity peak.
  bool rearm_after_halt(const AccountSnapshot& s, std::string_view operator_note, Nanos t) {
    const Nanos now = touch(t);
    if (state_ != RiskState::Halted || operator_note.find_first_not_of(" \t\r\n") == std::string_view::npos ||
        !can_sync(s, now))
      return false;
    evaluate(now);  // rolls the UTC day if it changed while halted
    if (!within(daily_loss(), lim_.max_daily_loss)) return false;
    sync(s);
    if (reason_ == KillReason::Drawdown) peak_ = equity_;
    operator_note_ = operator_note;
    return resume(now);
  }

  // Carries the loss baselines across a process restart, so a crash loop cannot reset the daily limit.
  // Call before arm(). Values from an earlier UTC day only keep the equity peak.
  void restore_baselines(double day_start_equity, double peak_equity, Nanos as_of) {
    if (state_ != RiskState::Disarmed) throw std::logic_error("risk: baselines can only be restored before arming");
    if (!(std::isfinite(day_start_equity) && std::isfinite(peak_equity) && peak_equity > 0))
      throw std::invalid_argument("risk: invalid baselines");
    day_start_equity_ = day_start_equity;
    peak_ = peak_equity;
    day_ = as_of / kDay;
  }

  void kill(KillReason why, Nanos t) {
    const Nanos now = touch(t);
    if (why == KillReason::None) why = KillReason::InternalError;
    // Recorded even when already halted: a later doubt about the position must also stop flattening.
    if (why == KillReason::PositionMismatch || why == KillReason::InternalError) position_trusted_ = false;
    if (state_ == RiskState::Halted) return;  // the first cause is the one worth investigating
    state_ = RiskState::Halted;
    reason_ = why;
    request_cancel_all(now);
  }

  void resume_strategy(StrategyId s, Nanos t) {
    touch(t);
    if (s >= kMaxStrategies) return;
    strat_[s].suspended = false;
    strat_[s].day_start_pnl = strategy_pnl(s);
  }

  // ---------------------------------------------------------------- inputs

  void on_book(InstrId i, const L2Book& book, Nanos t) {
    if (i >= n_) return;
    const Nanos now = touch(t);
    Instrument& in = inst_[i];
    if (!book.valid()) {
      if (in.book_ok) request_cancel(i);
      in.book_ok = false;
      return;
    }
    const bool was_bad = in.has_mark && (!in.book_ok || in.delayed || now - in.last_book > lim_.max_data_age);
    const bool delayed = std::abs(now - book.exch_ns()) > lim_.max_feed_delay;
    if (delayed && !in.delayed) request_cancel(i);
    if (was_bad) in.fresh_from = now + lim_.breaker_cooldown;
    in.bid = book.bid().px;
    in.ask = book.ask().px;
    in.mid = book.mid();
    in.last_book = now;
    in.delayed = delayed;
    in.has_mark = in.book_ok = true;
    in.stale_reported = false;
    if (in.total.pos != 0) evaluate(now);
  }

  // Orders are rejected (Volatility) until this has been called once for the instrument.
  void on_volatility(InstrId i, double vol_bps_per_sqrt_s) {
    if (i >= n_) return;
    Instrument& in = inst_[i];
    const bool was_ok = !volatile_now(in, now_);
    in.vol = vol_bps_per_sqrt_s;
    if (vol_in_range(in)) return;
    in.calm_from = now_ + lim_.breaker_cooldown;
    if (was_ok) request_cancel(i);
  }

  // Orders are rejected (Connectivity) until both links have been reported up. After an outage the
  // cancel request is raised on both edges: resting orders are in an unknown state either way.
  void on_connectivity(bool md_ok, bool oe_ok, Nanos t) {
    const Nanos now = touch(t);
    const bool ok = md_ok && oe_ok;
    if (ok == conn_ok_) return;
    conn_ok_ = ok;
    if (ok && !conn_seen_) {
      conn_seen_ = true;
      return;
    }
    if (ok) conn_from_ = now + lim_.breaker_cooldown;
    request_cancel_all(now);
  }

  void on_tick_to_order(Nanos latency, Nanos t) {
    const Nanos now = touch(t);
    if (latency >= 0 && latency <= lim_.max_tick_to_order) {
      if (latency_score_ > 0) --latency_score_;
      return;
    }
    if (++latency_score_ < lim_.latency_breaches) return;
    latency_score_ = 0;
    if (now >= latency_from_) request_cancel_all(now);
    latency_from_ = now + lim_.breaker_cooldown;
  }

  // amount_paid in quote currency, positive = we paid. Shared among position owners pro rata.
  void on_funding(InstrId i, double amount_paid) {
    if (i >= n_ || !std::isfinite(amount_paid)) return kill(KillReason::InternalError, now_);
    Instrument& in = inst_[i];
    in.funding += amount_paid;
    if (in.total.pos != 0)
      for (std::size_t s = 0; s <= kMaxStrategies; ++s)
        strat_[s].costs += amount_paid * static_cast<double>(in.by_owner[s].pos) / static_cast<double>(in.total.pos);
    evaluate(now_);
  }

  void on_exec(const ExecReport& r) {
    const Nanos now = touch(r.recv_ns);
    Slot* s = find(r.id);
    switch (r.type) {
      case ExecType::Ack:
        if (!s) on_unknown(r, now);
        break;
      case ExecType::CancelReject:
        break;
      case ExecType::Reject:
        if (!s) return on_unknown(r, now);
        if (s->open && r.reason != VenueReason::PostOnlyWouldCross) count_reject(now);
        close(*s, r.cum_qty, r.exch_ns);
        break;
      case ExecType::Cancelled:
        if (!s) return on_unknown(r, now);
        close(*s, r.cum_qty, r.exch_ns);
        break;
      case ExecType::Fill:
        on_fill(r, s, now);
        break;
    }
  }

  // Call periodically (100 ms to 1 s): ages data, expires grace periods, revalues, repeats the cancel
  // request while a halted engine still has open orders.
  void on_timer(Nanos t) {
    const Nanos now = touch(t);
    for (std::size_t i = 0; i < n_; ++i) {
      Instrument& in = inst_[i];
      if (in.book_ok && !in.stale_reported && now - in.last_book > lim_.max_data_age) {
        in.stale_reported = true;
        request_cancel(static_cast<InstrId>(i));
      }
    }
    settle_pending();
    if (std::any_of(pending_.begin(), pending_.end(), [&](const PendingMatch& p) { return p.active && p.deadline <= now; }))
      kill(KillReason::PositionMismatch, now);
    evaluate(now);
    if (state_ == RiskState::Halted && open_orders_ > 0 && now - cancel_requested_ >= kCancelRetry) request_cancel_all(now);
  }

  // Compares our positions with the venue's as of the snapshot's exchange time. A difference that fills
  // still in flight on outstanding orders could explain gets `inflight_grace` to resolve; any other
  // difference halts immediately. For instruments that match, reservations of orders the venue no longer
  // knows are dropped, which is how an Unknown order's exposure is finally released.
  // Returns true only when everything matched.
  bool verify_positions(const AccountSnapshot& s, Nanos t) {
    const Nanos now = touch(t);
    if (!s.complete || s.n_open > s.open.size() || s.exch_ns < history_from_) return false;
    if (state_ == RiskState::Disarmed) return false;
    settle_pending();
    bool all_match = true;
    std::array<bool, kMaxInstruments> match{};
    for (std::size_t i = 0; i < kMaxInstruments; ++i) {
      if (i >= n_) {
        if (s.position[i] != 0) all_match = false, kill(KillReason::PositionMismatch, now);
        continue;
      }
      const Lots diff = s.position[i] - position_as_of(i, s.exch_ns);
      match[i] = diff == 0;
      if (match[i]) {
        pending_[i].active = false;
        continue;
      }
      all_match = false;
      const Lots in_flight = inst_[i].total.reserved[diff > 0 ? 0 : 1];
      if (std::abs(diff) > in_flight) {
        kill(KillReason::PositionMismatch, now);
        continue;
      }
      // An older unexplained difference keeps its own deadline.
      if (!pending_[i].active) pending_[i] = {true, s.exch_ns, s.position[i], now + lim_.inflight_grace};
    }
    adopt_open_orders(s, now);
    for (Slot& slot : slots_) {
      if (slot.reserved == 0 && !slot.open) continue;
      if (!match[slot.instr]) continue;
      const bool missing = slot.open && slot.sent_ns + lim_.inflight_grace < s.exch_ns && !listed(s, slot.id);
      const bool settled = !slot.open && slot.closed_ns + lim_.inflight_grace < s.exch_ns;
      if (missing || settled) {
        slot.venue_cum = slot.filled;
        close(slot, slot.filled, s.exch_ns);
      }
    }
    return all_match;
  }

  // ---------------------------------------------------------------- requests to the engine

  // True once per request. Covers everything, including instrument-level requests nobody consumed.
  bool cancel_all_required() {
    const bool r = cancel_all_ || cancel_mask_ != 0;
    cancel_all_ = false;
    cancel_mask_ = 0;
    return r;
  }
  // Optional refinement: an instrument-level breaker (stale data, volatility, invalid book) tripped.
  bool cancel_required(InstrId i) {
    const std::uint32_t bit = 1u << i;
    const bool r = (cancel_mask_ & bit) != 0;
    cancel_mask_ &= ~bit;
    return r;
  }

  // ---------------------------------------------------------------- views

  RiskState state() const { return state_; }
  KillReason kill_reason() const { return reason_; }
  // While Halted, orders that are reduce-only, IOC/FOK and strictly reducing may still pass, subject to
  // every data, price, size and rate check. Never when our own position is in doubt. The halt stays latched.
  bool flatten_allowed() const { return state_ == RiskState::Halted && lim_.flatten_on_halt && position_trusted_; }
  const std::string& operator_note() const { return operator_note_; }
  const RiskLimits& limits() const { return lim_; }

  double equity() const { return equity_; }
  double peak_equity() const { return peak_; }
  double day_start_equity() const { return day_start_equity_; }
  double drawdown() const { return std::max(0.0, (peak_ - equity_) / peak_); }            // fraction
  double daily_loss() const { return std::max(0.0, day_start_equity_ - equity_); }        // quote currency
  double leverage() const { return equity_ > 0 ? worst_case_exposure() / equity_ : std::numeric_limits<double>::infinity(); }

  double gross_exposure() const {  // filled positions only
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].value(std::abs(inst_[i].total.pos));
    return v;
  }
  double net_exposure() const {
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].value(inst_[i].total.pos);
    return v;
  }
  double worst_case_exposure() const {  // including outstanding orders
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].value(inst_[i].total.worst());
    return v;
  }
  double realised_pnl() const {  // before fees and funding, quote currency
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].total.realised * inst_[i].unit;
    return v;
  }
  double fees() const {
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].fees;
    return v;
  }
  double funding() const {
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].funding;
    return v;
  }

  Lots position(InstrId i) const { return inst_.at(i).total.pos; }
  double average_price_ticks(InstrId i) const { return inst_.at(i).total.avg; }
  Lots reserved(InstrId i, Side s) const { return inst_.at(i).total.reserved[idx(s)]; }
  Lots strategy_position(StrategyId s, InstrId i) const { return inst_.at(i).by_owner.at(s).pos; }
  std::int64_t open_orders() const { return open_orders_; }

  // Net of fees and funding, marked to mid. Inventory closed by another strategy's fill is realised here
  // at that fill's price, so the strategies (plus kUnattributed) always add up to the account.
  double strategy_pnl(std::size_t s) const {
    double v = -strat_.at(s).costs;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].by_owner[s].pnl(inst_[i].mark(inst_[i].by_owner[s])) * inst_[i].unit;
    return v;
  }
  double strategy_exposure(std::size_t s) const {
    double v = 0;
    for (std::size_t i = 0; i < n_; ++i) v += inst_[i].value(inst_[i].by_owner.at(s).worst());
    return v;
  }
  bool strategy_suspended(StrategyId s) const { return strat_.at(s).suspended; }

  std::uint64_t approved() const { return decisions_[0]; }
  std::uint64_t rejects(RiskReject r) const { return decisions_.at(static_cast<std::size_t>(r)); }
  std::uint64_t duplicate_fills() const { return duplicates_; }
  std::uint64_t unknown_reports() const { return unknown_reports_; }

  bool is_stale(InstrId i) const { return !inst_.at(i).book_ok || stale(inst_[i], now_); }
  bool is_volatile(InstrId i) const { return volatile_now(inst_.at(i), now_); }

  // Instrument-level breakers are reported for instruments that have been offered orders; a signal-only
  // instrument (the leader) never trips them.
  std::array<Breaker, 4> breakers() const {
    bool any_stale = false, any_vol = false;
    for (std::size_t i = 0; i < n_; ++i) {
      if (!inst_[i].traded) continue;
      any_stale |= is_stale(static_cast<InstrId>(i));
      any_vol |= is_volatile(static_cast<InstrId>(i));
    }
    return {{{"stale_data", any_stale},
             {"connectivity", !conn_ok_ || now_ < conn_from_},
             {"volatility", any_vol},
             {"latency", now_ < latency_from_}}};
  }

  std::array<LimitUse, 8> limit_usage() const {
    double position_max = 0, strategy_max = 0, strategy_loss = 0;
    for (std::size_t i = 0; i < n_; ++i) position_max = std::max(position_max, inst_[i].value(inst_[i].total.worst()));
    for (std::size_t s = 0; s < kMaxStrategies; ++s) {
      strategy_max = std::max(strategy_max, strategy_exposure(s));
      if (strat_[s].active) strategy_loss = std::max(strategy_loss, strat_[s].day_start_pnl - strategy_pnl(s));
    }
    return {{{"position_notional", position_max, lim_.max_position_notional, "USDT"},
             {"gross_exposure", worst_case_exposure(), lim_.max_gross_exposure, "USDT"},
             {"leverage", leverage(), lim_.max_leverage, "x"},
             {"daily_loss", daily_loss(), lim_.max_daily_loss, "USDT"},
             {"drawdown", drawdown() * 100, lim_.max_drawdown * 100, "%"},
             {"open_orders", static_cast<double>(open_orders_), static_cast<double>(lim_.max_open_orders), "orders"},
             {"strategy_notional", strategy_max, lim_.strategy_max_notional, "USDT"},
             {"strategy_daily_loss", strategy_loss, lim_.strategy_max_daily_loss, "USDT"}}};
  }

 private:
  static constexpr std::size_t kSlots = 512;  // power of two, at least twice kMaxOpen
  static constexpr std::size_t kFills = 512;
  static constexpr Nanos kCancelRetry = kSecond;
  static_assert(kSlots >= 2 * AccountSnapshot::kMaxOpen && (kSlots & (kSlots - 1)) == 0);

  static constexpr std::size_t idx(Side s) { return static_cast<std::size_t>(s); }
  // True when value <= limit up to rounding; false for NaN.
  static bool within(double value, double limit) { return value <= limit + 1e-9 * std::abs(limit); }

  // Average-cost position of one owner in one instrument plus its outstanding orders. Prices are ticks,
  // PnL is tick-lots.
  struct Exposure {
    Lots pos = 0;
    std::array<Lots, 2> reserved{};
    double avg = 0;
    double realised = 0;

    // Lots held in the direction of `s` once every outstanding order on that side, and `extra`, filled.
    Lots extended(Side s, Lots extra = 0) const { return sign(s) * pos + reserved[idx(s)] + extra; }
    Lots worst() const { return std::max(extended(Side::Buy), extended(Side::Sell)); }
    double pnl(double mark) const { return realised + static_cast<double>(pos) * (mark - avg); }

    void trade(int dir, Lots qty, double px) {
      const Lots held = std::abs(pos);
      if (dir * pos >= 0) {
        avg = (avg * static_cast<double>(held) + px * static_cast<double>(qty)) / static_cast<double>(held + qty);
        pos += dir * qty;
        return;
      }
      realised += static_cast<double>(std::min(qty, held)) * (px - avg) * (pos > 0 ? 1 : -1);
      pos += dir * qty;
      if (qty > held) avg = px;  // flipped: the remainder opened here
      else if (pos == 0) avg = 0;
    }
    void mark_to(double mark, Lots new_pos) {  // continue accounting from a venue position
      realised = pnl(mark);
      pos = new_pos;
      avg = new_pos ? mark : 0;
      reserved = {};
    }
  };

  struct Instrument {
    Exposure total;
    double mid = 0, bid = 0, ask = 0;  // ticks; last valid book
    double unit = 0;                   // quote value of one tick-lot
    Nanos last_book = 0;
    Nanos fresh_from = 0;  // stale-data breaker cool-down
    Nanos calm_from = 0;   // volatility breaker cool-down
    double vol = std::numeric_limits<double>::quiet_NaN();
    bool has_mark = false, book_ok = false, delayed = false, stale_reported = false, traded = false;
    double fees = 0, funding = 0;
    // Invariant: every owner's position has the sign of total.pos and they sum to it.
    std::array<Exposure, kMaxStrategies + 1> by_owner{};

    double value(Lots lots) const { return static_cast<double>(lots) * mid * unit; }
    double mark(const Exposure& e) const { return has_mark ? mid : e.avg; }
  };

  struct Strategy {
    double costs = 0;  // fees and funding
    double day_start_pnl = 0;
    bool active = false;  // has traded
    bool suspended = false;
  };

  // One approved order. Closed entries stay as history until their slot is needed, so late fills still
  // find their strategy.
  struct Slot {
    OrderId id = 0;
    Lots qty = 0;
    Lots filled = 0;     // from reports we have processed
    Lots venue_cum = 0;  // highest cumulative quantity the venue has mentioned
    Lots reserved = 0;
    Nanos sent_ns = 0;    // local
    Nanos closed_ns = 0;  // exchange
    InstrId instr = 0;
    Side side = Side::Buy;
    std::uint8_t owner = 0;
    bool open = false;
    bool released = false;
  };

  struct FillRec {
    Nanos exch_ns = std::numeric_limits<Nanos>::min();
    Lots signed_qty = 0;
    InstrId instr = 0;
  };

  struct PendingMatch {
    bool active = false;
    Nanos as_of = 0;
    Lots venue = 0;
    Nanos deadline = 0;
  };

  // Remembers at least the last kGen exec ids in two fixed tables: when the young one fills up it
  // becomes the old one. 0 marks an empty cell, so 0 is not a storable id.
  class RecentIds {
   public:
    bool insert(std::uint64_t id) {  // false if already present
      if (contains(young_, id) || contains(old_, id)) return false;
      if (count_ == kGen) {
        std::swap(young_, old_);
        std::fill(young_.begin(), young_.end(), 0);
        count_ = 0;
      }
      std::size_t i = hash(id);
      while (young_[i] != 0) i = (i + 1) & (kCells - 1);
      young_[i] = id;
      ++count_;
      return true;
    }

   private:
    static constexpr std::size_t kGen = 1024, kCells = 4 * kGen;
    static std::size_t hash(std::uint64_t id) { return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> 52); }
    static_assert(kCells == std::size_t{1} << 12);
    static bool contains(const std::vector<std::uint64_t>& cells, std::uint64_t id) {
      for (std::size_t i = hash(id); cells[i] != 0; i = (i + 1) & (kCells - 1))
        if (cells[i] == id) return true;
      return false;
    }
    std::vector<std::uint64_t> young_ = std::vector<std::uint64_t>(kCells, 0);
    std::vector<std::uint64_t> old_ = std::vector<std::uint64_t>(kCells, 0);
    std::size_t count_ = 0;
  };

  Nanos touch(Nanos t) { return now_ = std::max(now_, t); }

  // -------- gate internals

  bool stale(const Instrument& in, Nanos now) const {
    return in.delayed || now - in.last_book > lim_.max_data_age || now < in.fresh_from;
  }
  bool vol_in_range(const Instrument& in) const { return in.vol >= 0 && within(in.vol, lim_.max_vol_bps); }
  bool volatile_now(const Instrument& in, Nanos now) const { return !vol_in_range(in) || now < in.calm_from; }

  RiskReject check(const OrderRequest& o, Nanos now, Slot*& slot) {
    if (state_ == RiskState::Disarmed) return RiskReject::NotArmed;
    if (state_ == RiskState::Halted && !(flatten_allowed() && o.reduce_only && is_aggressive(o.tif))) return RiskReject::Halted;
    if (o.instr >= n_ || o.qty <= 0 || o.px <= 0 || o.strategy >= kMaxStrategies || o.id <= last_id_ || idx(o.side) > 1 ||
        static_cast<unsigned>(o.tif) > static_cast<unsigned>(Tif::Fok))
      return RiskReject::InvalidOrder;
    if (!conn_ok_ || now < conn_from_) return RiskReject::Connectivity;

    Instrument& in = inst_[o.instr];
    in.traded = true;
    if (!in.book_ok) return RiskReject::NoMark;
    if (stale(in, now)) return RiskReject::StaleData;

    const bool buy = o.side == Side::Buy;
    const double px = o.px, bps = in.mid * 1e-4;
    if (!within(std::abs(px - in.mid), lim_.price_band_bps * bps)) return RiskReject::PriceBand;
    // Evaluated in floating point before any integer sum, so an absurd quantity cannot overflow below.
    if (!within(static_cast<double>(o.qty) * std::max(px, in.mid) * in.unit, lim_.max_order_notional))
      return RiskReject::MaxOrderNotional;
    if (o.tif != Tif::PostOnly && !within(buy ? px - in.ask : in.bid - px, lim_.max_slippage_bps * bps))
      return RiskReject::MaxSlippage;

    // Strictly reducing: the position cannot flip even if every outstanding order on this side fills.
    const Lots closable = -sign(o.side) * in.total.pos;
    const bool reducing = closable > 0 && in.total.reserved[idx(o.side)] + o.qty <= closable;
    if (!reducing) {
      if (o.reduce_only || state_ == RiskState::ReduceOnly) return RiskReject::ReduceOnly;
      if (!within(in.ask - in.bid, lim_.max_spread_bps * bps)) return RiskReject::MaxSpread;
      if (volatile_now(in, now)) return RiskReject::Volatility;
      if (now < latency_from_) return RiskReject::Latency;
      if (strat_[o.strategy].suspended) return RiskReject::StrategySuspended;
      if (const RiskReject r = check_exposure(o, in, now); r != RiskReject::None) return r;
    }
    if (open_orders_ >= lim_.max_open_orders || !(slot = free_slot(o.id))) return RiskReject::MaxOpenOrders;
    credit_ = std::min(token_cost_ * lim_.order_burst, credit_ + (now - credit_at_));
    credit_at_ = now;
    return credit_ >= token_cost_ ? RiskReject::None : RiskReject::RateLimit;
  }

  RiskReject check_exposure(const OrderRequest& o, const Instrument& in, Nanos now) const {
    const Lots extended = in.total.extended(o.side, o.qty);
    if (!within(in.value(extended), lim_.max_position_notional)) return RiskReject::MaxPosition;

    const Exposure& own_here = in.by_owner[o.strategy];
    const Lots own_extended = own_here.extended(o.side, o.qty);
    double gross = in.value(std::max(in.total.worst(), extended));
    double own = in.value(std::max(own_here.worst(), own_extended));
    for (std::size_t i = 0; i < n_; ++i) {
      const Instrument& x = inst_[i];
      const Lots lots = x.total.worst();
      if (i == o.instr || lots == 0) continue;
      if (!x.book_ok || stale(x, now)) return RiskReject::StaleData;  // portfolio value unknown
      gross += x.value(lots);
      own += x.value(x.by_owner[o.strategy].worst());
    }
    // An order that does not add to the worst case must stay possible after a price move has carried the
    // book past a limit.
    if (extended > in.total.worst()) {
      if (!within(gross, lim_.max_gross_exposure)) return RiskReject::MaxGrossExposure;
      if (!(equity_ > 0) || !within(gross, lim_.max_leverage * equity_)) return RiskReject::MaxLeverage;
    }
    if (own_extended > own_here.worst() && !within(own, lim_.strategy_max_notional)) return RiskReject::StrategyCapital;
    return RiskReject::None;
  }

  // -------- reservation table: direct mapped by id with linear probing

  Slot* find(OrderId id) {
    if (id == 0) return nullptr;
    for (std::size_t k = 0; k < kSlots; ++k) {
      Slot& s = slots_[(id + k) & (kSlots - 1)];
      if (s.id == id) return &s;
    }
    return nullptr;
  }
  Slot* free_slot(OrderId id) {
    for (std::size_t k = 0; k < kSlots; ++k) {
      Slot& s = slots_[(id + k) & (kSlots - 1)];
      if (!s.open && s.reserved == 0) return &s;
    }
    return nullptr;
  }
  void open_slot(Slot& s, OrderId id, InstrId instr, Side side, std::size_t owner, Lots qty, Lots cum, Nanos sent) {
    s = Slot{};
    s.id = id;
    s.instr = instr;
    s.side = side;
    s.owner = static_cast<std::uint8_t>(owner);
    s.qty = qty;
    s.filled = s.venue_cum = cum;
    s.sent_ns = sent;
    s.open = true;
    ++open_orders_;
    settle(s);
  }
  void close(Slot& s, Lots venue_cum, Nanos exch_ns) {
    if (s.open) {
      s.open = false;
      s.closed_ns = exch_ns;
      --open_orders_;
    }
    s.venue_cum = std::clamp(venue_cum, s.venue_cum, std::max(s.venue_cum, s.qty));
    settle(s);
  }
  // Reserve whatever can still turn into position: all of an open order, or, for a closed one, the fills
  // the venue has counted but whose reports have not reached us.
  void settle(Slot& s) {
    const Lots want = std::max<Lots>(0, (s.open ? s.qty : s.venue_cum) - s.filled);
    const Lots delta = want - s.reserved;
    s.reserved = want;
    inst_[s.instr].total.reserved[idx(s.side)] += delta;
    inst_[s.instr].by_owner[s.owner].reserved[idx(s.side)] += delta;
  }
  static bool listed(const AccountSnapshot& s, OrderId id) {
    return std::any_of(s.open.begin(), s.open.begin() + static_cast<std::ptrdiff_t>(s.n_open),
                       [&](const OpenOrderInfo& o) { return o.id == id; });
  }
  // Orders the venue shows as open but we do not count: take them on as exposure. An id we never issued
  // means something is trading this account behind our back.
  void adopt_open_orders(const AccountSnapshot& s, Nanos now) {
    for (std::size_t k = 0; k < s.n_open; ++k) {
      const OpenOrderInfo& o = s.open[k];
      if (o.id > last_id_ || o.instr >= n_ || o.qty <= 0) {
        kill(KillReason::InternalError, now);
        continue;
      }
      Slot* slot = find(o.id);
      if (slot && (slot->open || slot->closed_ns > s.exch_ns)) continue;  // known, or closed since
      const std::size_t owner = slot ? slot->owner : kUnattributed;
      const Lots booked = slot ? slot->filled : o.cum_qty;  // fills we have not seen yet stay reserved
      if (slot) slot->venue_cum = slot->filled, settle(*slot);
      if (!slot) slot = free_slot(o.id);
      if (slot) open_slot(*slot, o.id, o.instr, o.side, owner, o.qty, booked, now);
      else kill(KillReason::InternalError, now);
    }
  }

  // -------- execution reports

  void on_unknown(const ExecReport& r, Nanos now) {
    ++unknown_reports_;
    // Old ids can outlive our history, and before our first order any id may belong to the previous
    // session (its start-up cancellations, for example). A newer id never passed this gate.
    if (state_ != RiskState::Disarmed && issued_ && r.id > last_id_) kill(KillReason::InternalError, now);
  }

  void on_fill(const ExecReport& r, Slot* s, Nanos now) {
    if (r.exec_id == 0 || r.last_qty <= 0 || r.last_px <= 0 || r.instr >= n_ || idx(r.side) > 1 || !std::isfinite(r.fee) ||
        (s && (s->instr != r.instr || s->side != r.side)))
      return kill(KillReason::InternalError, now);
    if (!seen_.insert(r.exec_id)) {
      ++duplicates_;
      return;
    }
    last_fill_exch_ = std::max(last_fill_exch_, r.exch_ns);
    if (state_ == RiskState::Disarmed) return;   // the arming snapshot must be newer than this fill
    if (r.exch_ns <= synced_exch_) return;       // already part of the snapshot we started from

    Instrument& in = inst_[r.instr];
    const std::size_t owner = s ? s->owner : kUnattributed;
    attribute(in, owner, sign(r.side), r.last_qty, r.last_px);
    in.fees += r.fee;
    strat_[owner].costs += r.fee;
    strat_[owner].active = true;
    remember_fill(r);

    if (!s || s->released) {
      ++unknown_reports_;
      kill(KillReason::PositionMismatch, now);  // a real position from an order we do not stand behind
    } else {
      s->filled += r.last_qty;
      s->venue_cum = std::max(s->venue_cum, std::min(r.cum_qty, s->qty));
      if (s->filled > s->qty) kill(KillReason::PositionMismatch, now);
      if (r.leaves_qty <= 0 || s->filled >= s->qty) close(*s, s->venue_cum, r.exch_ns);
      else settle(*s);
    }
    settle_pending();
    evaluate(now);
  }

  // A fill against the net position closes inventory wherever it sits: the executing strategy's own first,
  // then the others'. Without this, two strategies working opposite sides would accumulate offsetting
  // books and exhaust their capital limits while the account is flat.
  static void attribute(Instrument& in, std::size_t owner, int dir, Lots qty, double px) {
    Lots closing = std::min(qty, std::max<Lots>(0, -dir * in.total.pos));
    const Lots opening = qty - closing;
    in.total.trade(dir, qty, px);
    auto take = [&](Exposure& e) {
      const Lots c = std::min(closing, std::abs(e.pos));
      if (c > 0) e.trade(dir, c, px);
      closing -= c;
    };
    take(in.by_owner[owner]);
    for (Exposure& e : in.by_owner) take(e);
    if (opening > 0) in.by_owner[owner].trade(dir, opening, px);
  }

  void count_reject(Nanos now) {
    reject_times_[reject_next_] = now;
    reject_next_ = (reject_next_ + 1) % reject_times_.size();
    if (now - reject_times_[reject_next_] <= lim_.reject_storm_window) kill(KillReason::RejectStorm, now);
  }

  // -------- reconciliation

  void remember_fill(const ExecReport& r) {
    FillRec& f = fills_[fill_next_];
    history_from_ = std::max(history_from_, f.exch_ns);
    f = {r.exch_ns, sign(r.side) * r.last_qty, r.instr};
    fill_next_ = (fill_next_ + 1) % kFills;
  }
  // Exact for times at or after history_from_.
  Lots position_as_of(std::size_t i, Nanos exch_ns) const {
    Lots p = inst_[i].total.pos;
    for (const FillRec& f : fills_)
      if (f.instr == i && f.exch_ns > exch_ns) p -= f.signed_qty;
    return p;
  }
  void settle_pending() {  // late reports may have explained a difference
    for (std::size_t i = 0; i < n_; ++i)
      if (PendingMatch& p = pending_[i]; p.active && position_as_of(i, p.as_of) == p.venue) p.active = false;
  }

  bool can_sync(const AccountSnapshot& s, Nanos now) const {
    if (!s.complete || s.n_open > static_cast<std::size_t>(lim_.max_open_orders) || s.exch_ns < last_fill_exch_) return false;
    for (std::size_t i = 0; i < kMaxInstruments; ++i)
      if (s.position[i] != 0 && (i >= n_ || !inst_[i].book_ok || stale(inst_[i], now))) return false;
    for (std::size_t k = 0; k < s.n_open; ++k)
      if (s.open[k].id == 0 || s.open[k].instr >= n_ || s.open[k].qty <= s.open[k].cum_qty) return false;
    return true;
  }
  void sync(const AccountSnapshot& s) {
    for (Slot& slot : slots_) slot = Slot{};
    for (FillRec& f : fills_) f = FillRec{};
    for (PendingMatch& p : pending_) p = PendingMatch{};
    open_orders_ = 0;
    for (std::size_t i = 0; i < n_; ++i) {
      Instrument& in = inst_[i];
      in.total.mark_to(in.mark(in.total), s.position[i]);
      for (std::size_t k = 0; k <= kMaxStrategies; ++k)
        in.by_owner[k].mark_to(in.mark(in.by_owner[k]), k == kUnattributed ? s.position[i] : 0);
    }
    for (std::size_t k = 0; k < s.n_open; ++k) {
      const OpenOrderInfo& o = s.open[k];
      open_slot(*free_slot(o.id), o.id, o.instr, o.side, kUnattributed, o.qty, o.cum_qty, now_);
      last_id_ = std::max(last_id_, o.id);
    }
    position_trusted_ = true;
    synced_exch_ = s.exch_ns;
    history_from_ = s.exch_ns;
  }
  bool resume(Nanos now) {
    state_ = RiskState::Normal;
    reason_ = KillReason::None;
    evaluate(now);
    return state_ != RiskState::Halted;
  }

  // -------- valuation

  void evaluate(Nanos now) {
    double pnl = 0;
    for (std::size_t i = 0; i < n_; ++i) {
      const Instrument& in = inst_[i];
      pnl += in.total.pnl(in.mark(in.total)) * in.unit - in.fees - in.funding;
    }
    equity_ = capital_ + pnl;
    if (!std::isfinite(equity_)) return kill(KillReason::InternalError, now);
    if (const std::int64_t day = now / kDay; day != day_) {
      day_ = day;
      day_start_equity_ = equity_;
      for (std::size_t s = 0; s < kMaxStrategies; ++s) {
        strat_[s].suspended = false;
        strat_[s].day_start_pnl = strategy_pnl(s);
      }
    }
    if (state_ != RiskState::Normal && state_ != RiskState::ReduceOnly) return;

    peak_ = std::max(peak_, equity_);
    if (!within(daily_loss(), lim_.max_daily_loss)) return kill(KillReason::DailyLoss, now);
    if (!within(drawdown(), lim_.max_drawdown)) return kill(KillReason::Drawdown, now);
    if (!within(drawdown(), lim_.soft_drawdown)) {
      soft_breach_ = now;
      if (state_ == RiskState::Normal) {
        state_ = RiskState::ReduceOnly;
        request_cancel_all(now);  // resting orders may be adding risk
      }
    } else if (state_ == RiskState::ReduceOnly && now - soft_breach_ >= lim_.breaker_cooldown) {
      state_ = RiskState::Normal;  // the cool-down stops flapping around the threshold
    }
    for (std::size_t s = 0; s < kMaxStrategies; ++s) {
      Strategy& st = strat_[s];
      if (!st.active || st.suspended || within(st.day_start_pnl - strategy_pnl(s), lim_.strategy_max_daily_loss)) continue;
      st.suspended = true;
      request_cancel_all(now);
    }
  }

  void request_cancel_all(Nanos now) {
    cancel_all_ = true;
    cancel_requested_ = now;
  }
  void request_cancel(InstrId i) {
    const Exposure& e = inst_[i].total;
    if (e.reserved[0] != 0 || e.reserved[1] != 0) cancel_mask_ |= 1u << i;
  }

  // Hot state first.
  RiskState state_ = RiskState::Disarmed;
  KillReason reason_ = KillReason::None;
  bool conn_ok_ = false, conn_seen_ = false, cancel_all_ = false;
  bool position_trusted_ = true;
  bool issued_ = false;  // has approved an order of its own
  std::uint32_t cancel_mask_ = 0;
  Nanos now_ = 0;
  Nanos conn_from_ = 0, latency_from_ = 0;
  OrderId last_id_ = 0;
  std::int64_t open_orders_ = 0;
  Nanos token_cost_ = 0, credit_ = 0, credit_at_ = 0;
  RiskLimits lim_;
  std::size_t n_;
  double capital_, equity_, peak_, day_start_equity_;
  std::array<Instrument, kMaxInstruments> inst_{};
  std::array<Strategy, kMaxStrategies + 1> strat_{};
  std::vector<Slot> slots_;

  std::int64_t day_ = std::numeric_limits<std::int64_t>::min();
  Nanos soft_breach_ = 0, cancel_requested_ = 0;
  std::int64_t latency_score_ = 0;
  std::vector<Nanos> reject_times_;
  std::size_t reject_next_ = 0;

  RecentIds seen_;
  std::vector<FillRec> fills_;
  std::size_t fill_next_ = 0;
  Nanos history_from_ = std::numeric_limits<Nanos>::min();  // position_as_of is exact from here on
  Nanos last_fill_exch_ = std::numeric_limits<Nanos>::min();
  Nanos synced_exch_ = std::numeric_limits<Nanos>::min();
  std::array<PendingMatch, kMaxInstruments> pending_{};

  std::array<std::uint64_t, static_cast<std::size_t>(RiskReject::Count)> decisions_{};
  std::uint64_t duplicates_ = 0, unknown_reports_ = 0;
  std::string operator_note_;
};

}  // namespace hft

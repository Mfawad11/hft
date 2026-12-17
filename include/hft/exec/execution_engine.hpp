// Turns the desired order per side into order traffic: the least of it that keeps the venue in line
// with the intent. Every order passes risk, then the order manager, then the journal, then the gateway.
//
// Rules, in order of precedence:
//   1. Reduce risk first. Cancels are issued before new orders, are never delayed by the re-quote
//      interval or back-off after venue rejects, and own the last `cancel_reserve` rate-limit tokens.
//   2. One order per side. With cancel_before_replace (default) the next order waits until the venue has
//      confirmed the end of the previous one, so a side never carries two orders' exposure.
//      An order in state Unknown counts as live.
//   3. Never trade with ourselves: a new order may not reach any own opposite order that might be live.
//   4. Keep queue position: a resting order at the desired price stays unless its remaining size is
//      below keep_qty_fraction (too small) or above max_oversize (more exposure than wanted) of the
//      desired size.
//
// reconcile() is called on every market data update. It does not allocate and reads no clock.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/exec/journal.hpp"
#include "hft/exec/order_manager.hpp"
#include "hft/md/book.hpp"
#include "hft/risk/risk_types.hpp"
#include "hft/strategy/strategy.hpp"

namespace hft {

// --- Passive or aggressive? -----------------------------------------------------------------------

struct ExecutionEstimate {
  double half_spread_bps = 0;  // mid to the opposite touch
  double impact_bps = 0;       // extra cost of eating through displayed depth, see walk_impact_bps
  FeeSchedule fees;
  double fill_prob = 0;        // of a post-only order at our touch within the decision horizon
  double adverse_bps = 0;      // expected move against us over the horizon, given that it filled
  double miss_bps = 0;         // expected cost when it does not fill (chasing later, or the edge forgone)
};

struct ExecutionChoice {
  enum class Route : std::uint8_t { None, Post, Cross };
  Route route = Route::None;  // None: neither cost is a finite number, do nothing
  double cost_bps = std::numeric_limits<double>::infinity();  // of the chosen route, versus mid
  double post_bps = std::numeric_limits<double>::infinity();
  double cross_bps = std::numeric_limits<double>::infinity();
};

// Expected cost of trading one unit now, relative to mid; negative = expected gain. Ties post.
//   cross = half spread + taker fee + impact
//   post  = p * (-half spread + maker fee + adverse selection) + (1 - p) * cost of missing
inline ExecutionChoice choose_execution(const ExecutionEstimate& e) {
  ExecutionChoice c;
  const double p = std::clamp(e.fill_prob, 0.0, 1.0);
  const double cross = e.half_spread_bps + e.fees.taker_bps + e.impact_bps;
  const double post = p * (e.fees.maker_bps - e.half_spread_bps + e.adverse_bps) + (1.0 - p) * e.miss_bps;
  if (std::isfinite(cross)) c.cross_bps = cross;
  if (std::isfinite(post)) c.post_bps = post;
  if (!std::isfinite(c.cross_bps) && !std::isfinite(c.post_bps)) return c;
  c.route = c.post_bps <= c.cross_bps ? ExecutionChoice::Route::Post : ExecutionChoice::Route::Cross;
  c.cost_bps = std::min(c.post_bps, c.cross_bps);
  return c;
}

// Average price paid beyond the touch when `qty` takes the displayed depth at once, in bps of mid.
// Infinite when the displayed book cannot absorb it.
inline double walk_impact_bps(const L2Book& book, Side taker, Lots qty) {
  const BookSide& levels = book.side(opposite(taker));
  if (!book.valid() || qty <= 0) return std::numeric_limits<double>::infinity();
  const Ticks touch = levels.best().px;
  double beyond = 0;
  Lots left = qty;
  for (std::size_t i = 0; i < levels.size() && left > 0; ++i) {
    const Level l = levels.at(i);
    const Lots take = std::min<Lots>(left, l.qty);
    beyond += static_cast<double>(take) * std::abs(static_cast<double>(l.px) - touch);
    left -= take;
  }
  if (left > 0) return std::numeric_limits<double>::infinity();
  return beyond / static_cast<double>(qty) / book.mid() * 1e4;
}

// --- Configuration --------------------------------------------------------------------------------

struct ExecConfig {
  double keep_qty_fraction = 0.5;      // replace a resting order once less than this part of the desired size remains
  double max_oversize = 1.5;           // replace it when more than this multiple of the desired size is resting
  bool cancel_before_replace = true;
  bool cancel_unacked = false;         // also cancel orders the venue has not acknowledged yet
  Nanos min_requote = 50 * kMilli;     // between new passive orders on one side; does not delay cancels
  Nanos ioc_cooldown = 250 * kMilli;   // between aggressive orders on one side
  double max_msgs_per_sec = 10;        // orders plus cancels, all instruments
  int burst = 10;
  int cancel_reserve = 4;              // tokens new orders must leave for cancels
  Nanos reject_backoff = 250 * kMilli; // doubles with each consecutive venue reject on that side
  Nanos post_only_backoff = 50 * kMilli;  // same for "would cross", which is normal in a moving market
  Nanos backoff_max = 10 * kSecond;
  Nanos ack_timeout = 2 * kSecond;
  Nanos cancel_timeout = 2 * kSecond;
  Nanos account_interval = 1 * kSecond;   // between account queries while something is unresolved

  static ExecConfig from_config(const Config& c) {
    ExecConfig e;
    const auto ms = [&](const char* k, Nanos d) { return static_cast<Nanos>(c.num(k, static_cast<double>(d) / kMilli) * kMilli); };
    e.keep_qty_fraction = c.num("exec.keep_qty_fraction", e.keep_qty_fraction);
    e.max_oversize = c.num("exec.max_oversize", e.max_oversize);
    e.cancel_before_replace = c.flag("exec.cancel_before_replace", e.cancel_before_replace);
    e.cancel_unacked = c.flag("exec.cancel_unacked", e.cancel_unacked);
    e.min_requote = ms("exec.min_requote_ms", e.min_requote);
    e.ioc_cooldown = ms("exec.ioc_cooldown_ms", e.ioc_cooldown);
    e.max_msgs_per_sec = c.num("exec.max_msgs_per_sec", e.max_msgs_per_sec);
    e.burst = static_cast<int>(c.integer("exec.burst", e.burst));
    e.cancel_reserve = static_cast<int>(c.integer("exec.cancel_reserve", e.cancel_reserve));
    e.reject_backoff = ms("exec.reject_backoff_ms", e.reject_backoff);
    e.post_only_backoff = ms("exec.post_only_backoff_ms", e.post_only_backoff);
    e.backoff_max = ms("exec.backoff_max_ms", e.backoff_max);
    e.ack_timeout = ms("exec.ack_timeout_ms", e.ack_timeout);
    e.cancel_timeout = ms("exec.cancel_timeout_ms", e.cancel_timeout);
    e.account_interval = ms("exec.account_interval_ms", e.account_interval);
    e.validate();
    return e;
  }
  void validate() const {
    const auto need = [](bool ok, const char* what) { if (!ok) throw std::runtime_error(std::string("exec: ") + what); };
    need(keep_qty_fraction >= 0 && keep_qty_fraction <= 1, "keep_qty_fraction must be in [0, 1]");
    need(max_oversize >= 1, "max_oversize must be at least 1");
    need(max_msgs_per_sec > 0 && max_msgs_per_sec <= 1e6, "max_msgs_per_sec out of range");
    need(cancel_reserve >= 0 && burst > cancel_reserve, "burst must exceed cancel_reserve, or no order could ever be sent");
    need(min_requote >= 0 && ioc_cooldown >= 0, "intervals must not be negative");
    need(reject_backoff > 0 && post_only_backoff > 0 && backoff_max >= reject_backoff && backoff_max >= post_only_backoff, "back-off must be positive and at most backoff_max");
    need(ack_timeout > 0 && cancel_timeout > 0 && account_interval > 0, "timeouts must be positive");
  }
};

struct ExecCounters {
  std::uint64_t orders_sent = 0;      // handed to the gateway, passive and aggressive
  std::uint64_t aggressive_sent = 0;
  std::uint64_t cancels_sent = 0;
  std::uint64_t cancel_alls = 0;
  std::uint64_t kept = 0;             // reconcile passes that left a resting order in place
  std::array<std::uint64_t, static_cast<std::size_t>(RiskReject::Count)> risk_rejects{};
  // Desired orders dropped before risk saw them:
  std::uint64_t bad_intent = 0;       // non-positive price, or both sides wanted at crossing prices
  std::uint64_t would_cross = 0;      // post-only price at or through the opposite touch
  std::uint64_t not_marketable = 0;   // aggressive limit that cannot reach the opposite touch
  std::uint64_t below_min_notional = 0;
  // Desired orders postponed (counted once per reconcile pass):
  std::uint64_t waiting = 0;          // an earlier order on that side may still be live
  std::uint64_t self_cross = 0;       // an own opposite order is in reach
  std::uint64_t interval = 0;         // min_requote or ioc_cooldown
  std::uint64_t backoff = 0;
  std::uint64_t rate_limited = 0;
  std::uint64_t cancels_deferred = 0; // rate limit, or pause after a refused cancel
  // Faults:
  std::uint64_t venue_refusals = 0;   // rejected, or cancelled by the venue without having traded
  std::uint64_t not_sent = 0;         // the gateway refused to transmit an order or a cancel
  std::uint64_t journal_failures = 0;
  std::uint64_t pool_exhausted = 0;
  std::uint64_t timeouts = 0;         // orders moved to Unknown
  std::uint64_t account_requests = 0;
};

// Message budget in integer nanoseconds of credit. In any window of length t at most burst + rate * t
// messages pass.
class TokenBucket {
 public:
  TokenBucket(double per_sec, int burst) : cost_(static_cast<Nanos>(std::ceil(static_cast<double>(kSecond) / per_sec))), cap_(cost_ * burst), credit_(cap_) {}
  // True if one token can be taken while leaving `reserve` behind.
  bool available(Nanos now, int reserve) {
    if (now > last_) {
      credit_ = last_ == 0 ? cap_ : std::min(cap_, credit_ + std::min(now - last_, cap_));
      last_ = now;
    }
    return credit_ >= cost_ * (1 + reserve);
  }
  void take() { credit_ -= cost_; }

 private:
  Nanos cost_, cap_, credit_;
  Nanos last_ = 0;
};

// --- Engine ---------------------------------------------------------------------------------------

class ExecutionEngine {
 public:
  ExecutionEngine(const ExecConfig& cfg, std::span<const InstrumentSpec> specs, OrderManager& oms, IRiskGate& risk, IOrderGateway& gateway)
      : cfg_(validated(cfg)), specs_(specs.begin(), specs.end()), oms_(oms), risk_(risk), gw_(gateway), bucket_(cfg.max_msgs_per_sec, cfg.burst) {
    if (specs.size() != oms.instruments()) throw std::invalid_argument("exec: instrument count differs from the order manager's");
  }

  // Optional but required for crash recovery. Orders are journalled before they are sent; if that
  // fails they are not sent. The owner of the engine journals venue reports.
  void attach_journal(JournalWriter* journal) { journal_ = journal; }

  // Moves the instrument's orders towards `desired`. An invalid book, or a cancel_all in progress,
  // means "want nothing". `decision_ns` is the local time of the event behind the intent.
  void reconcile(InstrId instr, const Intent& desired, const L2Book& book, Nanos now, Nanos decision_ns) {
    if (!gw_.connected()) return;  // nothing can be transmitted; on_gateway_state handles the orders
    Intent want;
    if (book.valid() && !draining_) want = sanitise(instr, desired, book);

    // Pass 1: look at what is working, cancel what is not wanted.
    std::array<Working, 2> working{};
    oms_.for_each_open(instr, [&](Order& o) { inspect(o, want[o.req.side], working[static_cast<std::size_t>(o.req.side)], now); });

    // Pass 2: place what is missing.
    for (const Side s : {Side::Buy, Side::Sell}) {
      const QuoteIntent& q = want[s];
      const Working& w = working[static_cast<std::size_t>(s)];
      if (!q.active() || w.kept) continue;
      const bool may_place = cfg_.cancel_before_replace ? w.open == 0 : (w.open == w.cancelling && w.open <= 1);
      if (!may_place) { ++n_.waiting; continue; }
      const Working& opp = working[static_cast<std::size_t>(opposite(s))];
      if (opp.open > 0 && reaches(s, q.px, opp.closest)) { ++n_.self_cross; continue; }
      if (submit(instr, s, q, now, decision_ns)) {
        Working& mine = working[static_cast<std::size_t>(s)];
        mine.closest = mine.open ? closer(s, mine.closest, q.px) : q.px;
        ++mine.open;
      }
    }
  }

  // Call regularly (10 to 100 times per second): timeouts, account queries, unfinished cancel_all.
  void on_timer(Nanos now) {
    oms_.housekeeping(now);
    const bool up = gw_.connected();
    for (std::size_t i = 0; i < specs_.size(); ++i) {
      oms_.for_each_open(static_cast<InstrId>(i), [&](Order& o) {
        const bool no_ack = o.state == OrderState::PendingNew && now - o.sent_ns >= cfg_.ack_timeout;
        const bool no_cancel = o.state == OrderState::PendingCancel && now - o.cancel_sent_ns >= cfg_.cancel_timeout;
        // An aggressive order ends by itself, so silence after its acknowledgement is suspicious too.
        const bool no_end = o.state == OrderState::Live && is_aggressive(o.req.tif) && now - o.last_ns >= cfg_.ack_timeout;
        if (no_ack || no_cancel || no_end) {
          oms_.mark_unknown(o, now);
          ++n_.timeouts;
        }
      });
    }
    if (draining_) drain(now, up);
    // Only for open questions. Routine polling of a healthy account is the engine owner's business.
    const bool wanted = oms_.needs_account() || oms_.last_reconciled_ns() < account_wanted_since_;
    if (!up || !wanted || now < next_account_) return;
    n_.account_requests += gw_.request_account(now);
    next_account_ = now + cfg_.account_interval;
  }

  // Cancels everything, including orders whose fate is unknown, and keeps at it from on_timer until the
  // venue has accepted the sweep and no order is left. New orders are withheld meanwhile. Afterwards
  // trading resumes if, and only if, the risk gate approves: a halt is the risk engine's latch.
  void cancel_all(Nanos now) {
    draining_ = true;
    drain_sent_ = false;
    drain(now, gw_.connected());
  }
  bool draining() const { return draining_; }

  // On disconnect nothing we believe about working orders is certain any more; on reconnect ask.
  void on_gateway_state(bool connected, Nanos now) {
    if (!connected) { oms_.mark_all_unknown(now); return; }
    account_wanted_since_ = now;  // stays wanted until a snapshot has been reconciled
    next_account_ = now;
    on_timer(now);
  }

  const ExecCounters& counters() const { return n_; }
  const ExecConfig& config() const { return cfg_; }

 private:
  struct Working {        // one side of one instrument during a reconcile pass
    int open = 0;         // orders that may be live, whatever their state
    int cancelling = 0;   // of those, the ones with a cancel under way
    bool kept = false;    // one of them is what we want
    Ticks closest = 0;    // best price among them: the first an opposite order would hit
  };
  struct SideState {
    OrderId last_id = 0;    // last order sent on this side
    OrderId judged_id = 0;  // last one whose outcome has been taken into account
    Nanos next_passive = 0;
    Nanos next_aggressive = 0;
    Nanos backoff_until = 0;
    int failures = 0;       // consecutive venue refusals
  };

  static const ExecConfig& validated(const ExecConfig& c) { c.validate(); return c; }
  static Ticks closer(Side s, Ticks a, Ticks b) { return s == Side::Buy ? std::max(a, b) : std::min(a, b); }
  // Would an order on side s at px trade with an opposite order at opp?
  static bool reaches(Side s, Ticks px, Ticks opp) { return s == Side::Buy ? px >= opp : px <= opp; }

  // Drops whatever must not be sent. A dropped side also has its resting order cancelled.
  Intent sanitise(InstrId instr, const Intent& desired, const L2Book& book) {
    Intent want = desired;
    for (const Side s : {Side::Buy, Side::Sell}) {
      QuoteIntent& q = want[s];
      if (!q.active()) { q = {}; continue; }
      const bool crosses = reaches(s, q.px, book.side(opposite(s)).best().px);
      std::uint64_t* why = nullptr;
      if (q.px <= 0) why = &n_.bad_intent;
      else if (q.tif == Tif::PostOnly && crosses) why = &n_.would_cross;
      else if (is_aggressive(q.tif) && !crosses) why = &n_.not_marketable;
      else if (specs_[instr].notional(q.px, q.qty) < specs_[instr].min_notional) why = &n_.below_min_notional;
      if (why) { ++*why; q = {}; }
    }
    QuoteIntent& bid = want[Side::Buy];
    QuoteIntent& ask = want[Side::Sell];
    if (bid.active() && ask.active() && bid.px >= ask.px) {
      // Contradictory intent. Keep the urgent side, else the better one, else neither.
      ++n_.bad_intent;
      const auto rank = [](const QuoteIntent& q) { return (is_aggressive(q.tif) ? 1e9 : 0.0) + q.edge_bps * q.confidence; };
      const double b = rank(bid), a = rank(ask);
      if (!(b > a)) bid = {};
      if (!(a > b)) ask = {};
    }
    return want;
  }

  void inspect(Order& o, const QuoteIntent& q, Working& w, Nanos now) {
    w.closest = w.open ? closer(o.req.side, w.closest, o.req.px) : o.req.px;
    ++w.open;
    if (o.state == OrderState::PendingCancel) { ++w.cancelling; return; }
    if (o.state == OrderState::Unknown) return;  // only a late report or a snapshot helps
    if (is_aggressive(o.req.tif) && now - o.sent_ns < cfg_.ack_timeout) return;  // ends by itself
    const bool passive = !is_aggressive(q.tif) && !is_aggressive(o.req.tif);
    if (!w.kept && !o.adopted && q.active() && passive && q.px == o.req.px && size_fits(o.leaves(), q.qty)) {
      w.kept = true;
      ++n_.kept;
      return;
    }
    if (o.state == OrderState::PendingNew && !cfg_.cancel_unacked) return;  // the cancel could overtake the order
    if (request_cancel(o, now)) ++w.cancelling;
  }

  bool size_fits(Lots remaining, Lots wanted) const {
    const double r = static_cast<double>(remaining), w = static_cast<double>(wanted);
    return r >= cfg_.keep_qty_fraction * w && r <= cfg_.max_oversize * w;
  }

  bool submit(InstrId instr, Side side, const QuoteIntent& q, Nanos now, Nanos decision_ns) {
    SideState& st = side_[instr][static_cast<std::size_t>(side)];
    judge_last_order(st);
    const bool aggressive = is_aggressive(q.tif);
    Nanos& next = aggressive ? st.next_aggressive : st.next_passive;
    if (now < st.backoff_until || now < venue_backoff_until_) { ++n_.backoff; return false; }
    if (now < next) { ++n_.interval; return false; }
    if (!bucket_.available(now, cfg_.cancel_reserve)) { ++n_.rate_limited; return false; }

    OrderRequest r;
    r.id = oms_.next_id();
    r.instr = instr;
    r.side = side;
    r.tif = q.tif;
    r.reduce_only = q.reduce_only;
    r.strategy = q.strategy;
    r.px = q.px;
    r.qty = q.qty;
    r.decision_ns = decision_ns;

    if (const RiskReject why = risk_.check_and_reserve(r, now); why != RiskReject::None) {
      ++n_.risk_rejects[static_cast<std::size_t>(why)];
      next = now + cfg_.min_requote;  // do not ask again on every tick
      return false;
    }
    // From here on the reservation must either travel with a sent order or be released.
    Order* o = oms_.create(r, now);
    if (!o) {
      risk_.release(r.id);
      ++n_.pool_exhausted;
      next = now + cfg_.min_requote;
      return false;
    }
    st.last_id = r.id;
    next = now + (aggressive ? cfg_.ioc_cooldown : cfg_.min_requote);
    if (journal_ && !journal_->append_order(r, now)) {
      ++n_.journal_failures;
      abandon(*o, now);
      return false;
    }
    bucket_.take();
    if (!gw_.send(r, now)) {
      ++n_.not_sent;
      if (journal_ && !journal_->append_not_sent(r.id, instr, now)) ++n_.journal_failures;
      abandon(*o, now);
      return false;
    }
    ++n_.orders_sent;
    n_.aggressive_sent += aggressive;
    return true;
  }
  void abandon(Order& o, Nanos now) {
    const OrderId id = o.req.id;
    oms_.mark_not_sent(o, now);
    risk_.release(id);
  }

  // Learns from the previous order's outcome before placing the next one: refusals grow the pause,
  // any other ending clears it.
  void judge_last_order(SideState& st) {
    if (st.last_id == st.judged_id) return;
    const Order* o = oms_.find(st.last_id);
    if (o && !o->terminal()) return;
    st.judged_id = st.last_id;
    if (!o) return;
    const bool venue_cancelled = o->state == OrderState::Cancelled && !o->cancel_requested && !o->inferred && !is_aggressive(o->req.tif) && o->venue_cum == 0;
    if (o->state != OrderState::Rejected && !venue_cancelled) { st.failures = 0; return; }
    ++st.failures;
    ++n_.venue_refusals;
    const Nanos base = o->reason == VenueReason::PostOnlyWouldCross ? cfg_.post_only_backoff : cfg_.reject_backoff;
    const Nanos until = o->done_ns + growing(base, st.failures);
    Nanos& hold = o->reason == VenueReason::RateLimited ? venue_backoff_until_ : st.backoff_until;
    hold = std::max(hold, until);
  }
  Nanos growing(Nanos base, int failures) const {
    const int doublings = std::min(failures - 1, 30);
    return base > (cfg_.backoff_max >> doublings) ? cfg_.backoff_max : base << doublings;
  }

  bool request_cancel(Order& o, Nanos now) {
    if (o.cancel_rejects > 0 && now < o.last_ns + growing(cfg_.reject_backoff, o.cancel_rejects)) { ++n_.cancels_deferred; return false; }
    if (!bucket_.available(now, 0)) { ++n_.cancels_deferred; return false; }
    if (journal_ && !journal_->append_cancel(o.req.id, o.req.instr, now)) ++n_.journal_failures;  // cancel anyway: it only removes risk
    bucket_.take();
    oms_.mark_cancel_sent(o, now);
    if (!gw_.cancel(o.req.id, o.req.instr, now)) {
      ++n_.not_sent;
      oms_.mark_cancel_not_sent(o);
      return false;
    }
    ++n_.cancels_sent;
    return true;
  }

  void drain(Nanos now, bool up) {
    if (!up) return;  // retried from on_timer
    if (!drain_sent_) {
      if (journal_ && !journal_->append_cancel_all(now)) ++n_.journal_failures;
      if (bucket_.available(now, 0)) bucket_.take();  // never withheld, but it does use up budget
      drain_sent_ = gw_.cancel_all(now);
      if (drain_sent_) {
        ++n_.cancel_alls;
        // Orders still in flight may reach the book after the sweep: they stay PendingNew and are
        // cancelled one by one once acknowledged.
        for_all_open([&](Order& o) { if (o.state == OrderState::Live || o.state == OrderState::Unknown) oms_.mark_cancel_sent(o, now); });
      } else {
        ++n_.not_sent;
      }
    }
    for_all_open([&](Order& o) {
      const bool retry_unknown = o.state == OrderState::Unknown && now - std::max(o.cancel_sent_ns, o.sent_ns) >= cfg_.cancel_timeout;
      if (o.state == OrderState::Live || retry_unknown) request_cancel(o, now);
    });
    if (drain_sent_ && oms_.open_count() == 0) draining_ = false;
  }
  template <class Fn>
  void for_all_open(Fn&& fn) {
    for (std::size_t i = 0; i < specs_.size(); ++i) oms_.for_each_open(static_cast<InstrId>(i), fn);
  }

  ExecConfig cfg_;
  std::vector<InstrumentSpec> specs_;
  OrderManager& oms_;
  IRiskGate& risk_;
  IOrderGateway& gw_;
  JournalWriter* journal_ = nullptr;
  TokenBucket bucket_;
  std::array<std::array<SideState, 2>, kMaxInstruments> side_{};
  Nanos venue_backoff_until_ = 0;  // the venue told us to slow down: applies to every side
  Nanos next_account_ = 0;
  Nanos account_wanted_since_ = 0;
  bool draining_ = false;
  bool drain_sent_ = false;
  ExecCounters n_{};
};

}  // namespace hft

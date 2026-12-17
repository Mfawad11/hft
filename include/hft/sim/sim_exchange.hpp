// Simulated venue for backtests and paper trading: the "Simulated exchange semantics" of
// docs/contracts.md. Comments here only add what that page leaves open.
//
// Two clocks meet in this class. The exchange side (on_market, advance) runs in matching-engine time
// and is driven in time order. The client side (IOrderGateway, report delivery) runs in local time.
// A request sent at local time t reaches the venue at t + order latency; a report created at exchange
// time e reaches the client at e + ack latency. Each direction is FIFO: jitter never reorders it.
//
// Decisions the contract page leaves open:
//  * Data hole (Disconnect message, sequence gap, crossed feed): the venue is still up, only our view
//    of it is gone. Resting orders STAY LIVE and cancels work, but nothing fills. The first valid book
//    settles them: crossed means filled at our price, otherwise the queue estimate is capped by the
//    displayed size. An order arriving in the hole is acknowledged with an unknown queue position.
//  * Order-link outage (fault injection): requests and reports that would arrive inside the window are
//    lost without notice. Resting orders stay live; there is no cancel-on-disconnect.
//  * A price deeper than the feed displays (always the case behind the touch of a BBO-only feed) has an
//    unknown queue. At-price prints do not fill it; only a trade-through or a crossed quote does.
//  * An IOC/FOK waiting for its book update has, at the real venue, already executed. A cancel for it is
//    therefore refused, and account snapshots list it as open until the simulator settles it.
//  * A Gtc order that crosses the last known book executes like an IOC and rests its remainder.
//  * Reduce-only orders are cut to the position and never flip it. There is no margin model, no
//    self-trade prevention and no venue-side rate limit.
#pragma once
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/core/orders.hpp"
#include "hft/md/book.hpp"

namespace hft {
namespace sim {

inline constexpr Nanos kNever = std::numeric_limits<Nanos>::max();

// SplitMix64 with hand-written distributions: std:: distributions differ between standard libraries,
// which would make a seed reproducible on one toolchain only. Every consumer gets its own stream, so
// switching one feature on (say, faults) does not shift the random numbers of another (latency).
class Rng {
 public:
  Rng(std::uint64_t seed, std::uint64_t stream)
      : s_(mix(seed + 0x9E3779B97F4A7C15ull) ^ mix(stream * 0xD1B54A32D192ED03ull + 0x8CB92BA72F3D8DD7ull)) {}
  std::uint64_t next() { return mix(s_ += 0x9E3779B97F4A7C15ull); }
  double uniform() { return static_cast<double>(next() >> 11) * 0x1.0p-53; }  // [0, 1)
  double exponential(double mean) { return -mean * std::log1p(-uniform()); }
  double normal() {  // Box-Muller, one value per call so that the draw count is fixed
    const double r = std::sqrt(-2.0 * std::log1p(-uniform()));
    return r * std::cos(2.0 * std::numbers::pi * uniform());
  }

 private:
  static std::uint64_t mix(std::uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::uint64_t s_;
};

// Delay = base + lognormal jitter. The lognormal gives the long right tail of real network delays.
struct LatencyModel {
  Nanos base = 0;
  Nanos jitter_median = 0;  // 0 disables jitter
  double jitter_sigma = 0;  // standard deviation of log(jitter)

  Nanos draw(Rng& rng) const {
    if (jitter_median == 0) return base;
    return base + static_cast<Nanos>(static_cast<double>(jitter_median) * std::exp(jitter_sigma * rng.normal()));
  }
  // Reads <prefix>_latency_us (required: a forgotten latency must not become zero),
  // <prefix>_jitter_us and <prefix>_jitter_sigma.
  static LatencyModel from_config(const Config& c, const std::string& prefix) {
    LatencyModel m;
    m.base = static_cast<Nanos>(c.num(prefix + "_latency_us") * static_cast<double>(kMicro));
    m.jitter_median = static_cast<Nanos>(c.num(prefix + "_jitter_us", 0.0) * static_cast<double>(kMicro));
    m.jitter_sigma = c.num(prefix + "_jitter_sigma", 0.0);
    m.validate(prefix);
    return m;
  }
  void validate(const std::string& what) const {
    if (base < 0 || jitter_median < 0 || !(jitter_sigma >= 0 && jitter_sigma <= 3))
      throw std::invalid_argument("invalid latency model: " + what);
  }
};

struct FaultConfig {
  double drop_report_prob = 0;       // the client never learns about the event
  double duplicate_report_prob = 0;  // a second copy arrives later, possibly after newer reports
  double reject_prob = 0;            // new orders refused with VenueReason::Other
  double disconnects_per_day = 0;    // order-link outages as a Poisson process ...
  Nanos disconnect_mean = 0;         // ... with exponentially distributed length
  std::vector<std::pair<Nanos, Nanos>> disconnect_windows;  // or an explicit list of [start, end)
  // Fills reported during an outage arrive just before the link is announced up again, as the real
  // gateway reads them from the venue's history first. Other reports stay lost. false: fills do too.
  bool backfill_on_reconnect = true;
};

// FIFO on a circular buffer that only allocates when it has to grow.
template <class T>
class RingQueue {
 public:
  RingQueue() : buf_(64) {}
  bool empty() const { return n_ == 0; }
  std::size_t size() const { return n_; }
  T& front() { return buf_[head_]; }
  const T& front() const { return buf_[head_]; }
  void pop_front() {
    head_ = (head_ + 1) & (buf_.size() - 1);
    --n_;
  }
  void push_back(T v) {
    if (n_ == buf_.size()) grow();
    buf_[(head_ + n_) & (buf_.size() - 1)] = std::move(v);
    ++n_;
  }

 private:
  void grow() {
    std::vector<T> bigger(buf_.size() * 2);
    for (std::size_t i = 0; i < n_; ++i) bigger[i] = std::move(buf_[(head_ + i) & (buf_.size() - 1)]);
    buf_ = std::move(bigger);
    head_ = 0;
  }
  std::vector<T> buf_;
  std::size_t head_ = 0, n_ = 0;
};

// Outages of the order-entry link: sorted, disjoint [start, end) windows, given or drawn lazily.
class LinkSchedule {
 public:
  LinkSchedule(const FaultConfig& f, std::uint64_t seed)
      : windows_(f.disconnect_windows), rng_(seed, 4), mean_down_(static_cast<double>(f.disconnect_mean)),
        mean_gap_(f.disconnects_per_day > 0 ? static_cast<double>(kDay) / f.disconnects_per_day : 0) {}

  // Anchors the random process at the first instant the simulation knows about.
  void start(Nanos t0) { if (mean_gap_ > 0 && windows_.empty()) extend(t0); }

  bool down(Nanos t) {
    if (windows_.empty()) return false;
    while (mean_gap_ > 0 && windows_.back().second <= t) extend(windows_.back().second);
    for (std::size_t i = windows_.size(); i-- > 0;)
      if (windows_[i].first <= t) return t < windows_[i].second;
    return false;
  }
  Nanos up_again(Nanos t) {  // end of the outage that contains t
    for (const auto& [a, b] : windows_) if (a <= t && t < b) return b;
    return t;
  }
  Nanos next_change() const {
    if (next_ >= windows_.size()) return kNever;
    return in_outage_ ? windows_[next_].second : windows_[next_].first;
  }
  bool pop_change() {  // returns the new link state
    if (in_outage_ && ++next_ == windows_.size() && mean_gap_ > 0) extend(windows_.back().second);
    in_outage_ = !in_outage_;
    return !in_outage_;
  }

 private:
  void extend(Nanos from) {
    const Nanos start = from + 1 + static_cast<Nanos>(rng_.exponential(mean_gap_));
    const Nanos length = 1 + static_cast<Nanos>(rng_.exponential(mean_down_));
    windows_.emplace_back(start, start + length);
  }
  std::vector<std::pair<Nanos, Nanos>> windows_;
  Rng rng_;
  double mean_down_, mean_gap_;
  std::size_t next_ = 0;
  bool in_outage_ = false;
};

}  // namespace sim

struct SimConfig {
  sim::LatencyModel order_latency;                   // client -> matching engine
  sim::LatencyModel ack_latency;                     // matching engine -> client
  FeeSchedule fees;                                  // default schedule
  std::map<std::string, FeeSchedule> fee_overrides;  // by symbol
  // Share of a size decrease at our price that prints do not explain and that we assume was cancelled
  // AHEAD of us. 0 is conservative, 1 is the optimistic bound.
  double cancel_ahead_frac = 0;
  // The contract fills an order completely when the market trades through it. true limits that fill to
  // the printed volume: a sensitivity check for orders that are not small next to the prints.
  bool cap_through_fills = false;
  sim::FaultConfig faults;
  std::uint64_t seed = 1;

  static SimConfig from_config(const Config& c) {
    SimConfig s;
    s.order_latency = sim::LatencyModel::from_config(c, "sim.order");
    s.ack_latency = sim::LatencyModel::from_config(c, "sim.ack");
    s.cancel_ahead_frac = c.num("sim.cancel_ahead_frac", 0.0);
    s.cap_through_fills = c.flag("sim.cap_through_fills", false);
    s.seed = static_cast<std::uint64_t>(c.integer("sim.seed", 1));
    s.fees = {c.num("fees.maker_bps"), c.num("fees.taker_bps")};
    // Overrides are keys of the form fees.<SYMBOL>.maker_bps / .taker_bps; a missing half inherits.
    std::istringstream keys(c.canonical());
    for (std::string line; std::getline(keys, line);) {
      const std::string key = line.substr(0, line.find('='));
      const auto dot = key.rfind('.');
      if (!key.starts_with("fees.") || dot <= 4) continue;
      const std::string field = key.substr(dot + 1);
      FeeSchedule& f = s.fee_overrides.try_emplace(key.substr(5, dot - 5), s.fees).first->second;
      if (field == "maker_bps") f.maker_bps = c.num(key);
      else if (field == "taker_bps") f.taker_bps = c.num(key);
      else throw std::runtime_error("unknown fee key: " + key);
    }
    sim::FaultConfig& f = s.faults;
    f.drop_report_prob = c.num("sim.fault.drop_report_prob", 0.0);
    f.duplicate_report_prob = c.num("sim.fault.duplicate_report_prob", 0.0);
    f.reject_prob = c.num("sim.fault.reject_prob", 0.0);
    f.disconnects_per_day = c.num("sim.fault.disconnects_per_day", 0.0);
    f.disconnect_mean = static_cast<Nanos>(c.num("sim.fault.disconnect_mean_ms", 0.0) * static_cast<double>(kMilli));
    f.backfill_on_reconnect = c.flag("sim.fault.backfill_on_reconnect", true);
    if (c.has("sim.fault.disconnect_windows")) {
      for (const std::string& w : c.list("sim.fault.disconnect_windows")) {  // start_ns:end_ns, ...
        const auto colon = w.find(':');
        if (colon == std::string::npos) throw std::runtime_error("disconnect window must be start_ns:end_ns, got " + w);
        f.disconnect_windows.emplace_back(std::stoll(w.substr(0, colon)), std::stoll(w.substr(colon + 1)));
      }
    }
    s.validate();
    return s;
  }

  void validate() const {
    auto prob = [](double p) { return p >= 0 && p <= 1; };
    order_latency.validate("order");
    ack_latency.validate("ack");
    if (!prob(cancel_ahead_frac)) throw std::invalid_argument("sim.cancel_ahead_frac must be in [0,1]");
    if (!prob(faults.drop_report_prob) || !prob(faults.duplicate_report_prob) || !prob(faults.reject_prob))
      throw std::invalid_argument("fault probabilities must be in [0,1]");
    if (!(faults.disconnects_per_day >= 0) || (faults.disconnects_per_day > 0 && faults.disconnect_mean <= 0))
      throw std::invalid_argument("random disconnects need a positive mean length");
    if (faults.disconnects_per_day > 0 && !faults.disconnect_windows.empty())
      throw std::invalid_argument("use either random or explicit disconnects, not both");
    Nanos last = std::numeric_limits<Nanos>::min();
    for (const auto& [a, b] : faults.disconnect_windows) {
      if (a < last || b <= a) throw std::invalid_argument("disconnect windows must be sorted, disjoint and non-empty");
      last = b;
    }
    if (!std::isfinite(fees.maker_bps) || !std::isfinite(fees.taker_bps)) throw std::invalid_argument("fees must be finite");
  }
};

struct SimStats {
  std::uint64_t orders = 0, acks = 0, rejects = 0, cancels = 0, cancel_rejects = 0;
  std::uint64_t maker_fills = 0, taker_fills = 0;
  std::uint64_t requests_lost = 0;  // arrived during a link outage
  std::uint64_t reports_lost = 0;   // dropped by fault injection or due during a link outage
  std::uint64_t reports_backfilled = 0;  // fills during an outage, delivered on reconnect
  std::uint64_t reports_duplicated = 0;
  std::uint64_t book_faults = 0;    // gaps, crossed books, deltas without snapshot, disconnects
};

// Per-instrument volumes, in lots, from which a report states how large we were relative to the market.
struct SimVolume {
  Lots printed = 0;         // public volume that could have met displayed orders (RPI excluded)
  Lots maker = 0, taker = 0;
  Lots joined = 0;          // our resting quantity, summed over orders joining a displayed level ...
  Lots joined_behind = 0;   // ... and the displayed size in front of them
  double participation() const { return printed > 0 ? static_cast<double>(maker + taker) / static_cast<double>(printed) : 0.0; }
  double relative_order_size() const { return joined_behind > 0 ? static_cast<double>(joined) / static_cast<double>(joined_behind) : 0.0; }
};

class SimExchange final : public IOrderGateway {
 public:
  static constexpr Lots kUnknownQueue = std::numeric_limits<Lots>::max();

  // InstrId is the index into `specs`.
  SimExchange(SimConfig cfg, std::span<const InstrumentSpec> specs)
      : cfg_(checked(std::move(cfg))), rng_order_(cfg_.seed, 1), rng_ack_(cfg_.seed, 2), rng_fault_(cfg_.seed, 3),
        link_(cfg_.faults, cfg_.seed) {
    if (specs.empty() || specs.size() > kMaxInstruments) throw std::invalid_argument("SimExchange: unsupported instrument count");
    for (const InstrumentSpec& s : specs) {
      const auto it = cfg_.fee_overrides.find(s.symbol);
      venues_.push_back(std::make_unique<Venue>(s, it == cfg_.fee_overrides.end() ? cfg_.fees : it->second));
    }
    for (const auto& [symbol, fees] : cfg_.fee_overrides)
      if (std::none_of(specs.begin(), specs.end(), [&](const InstrumentSpec& s) { return s.symbol == symbol; }))
        throw std::invalid_argument("fee override for unknown symbol " + symbol);
    reports_.reserve(256);
  }

  // ---- IOrderGateway: client side, local time --------------------------------------------------
  bool send(const OrderRequest& o, Nanos now) override { return transmit({Request::New, 0, o}, now); }
  bool cancel(OrderId id, InstrId instr, Nanos now) override {
    Request r{Request::Cancel, 0, {}};
    r.order.id = id;
    r.order.instr = instr;
    return transmit(r, now);
  }
  bool cancel_all(Nanos now) override { return transmit({Request::CancelAll, 0, {}}, now); }
  bool request_account(Nanos now) override { return transmit({Request::Account, 0, {}}, now); }
  bool connected() const override { return connected_; }  // as last told to the client

  // ---- exchange side: matching-engine time, non-decreasing -------------------------------------
  void on_market(const MdMsg& m) { on_market(m, m.h.instr); }
  // Event logs store instrument 0 in a read-only mapping; the id is passed separately so that the
  // message need not be copied just to re-stamp it.
  void on_market(const MdMsg& m, InstrId instr) {
    assert(instr < venues_.size());
    const Nanos t = m.h.exch_ns;
    if (market_ns_ == 0) link_.start(t);
    if (next_arrival_ns() < t) admit_until(t - 1);  // ties: the market event goes first
    market_ns_ = std::max(market_ns_, t);
    Venue& v = *venues_[instr];
    if (m.h.type == MsgType::Trade) {
      on_print(v, m);
    } else if (m.h.type == MsgType::Disconnect) {
      v.book.invalidate();
      ++stats_.book_faults;
    } else {
      on_book(v, m);
    }
  }
  // Admits requests that arrive up to and including t. Requires that every market event with
  // exch_ns <= t has been fed already.
  void advance(Nanos t) { admit_until(t); }
  Nanos next_arrival_ns() const { return inbox_.empty() ? sim::kNever : inbox_.front().arrive_ns; }
  Nanos market_ns() const { return market_ns_; }

  // ---- report delivery: client side, local time ------------------------------------------------
  // Earliest undelivered exec report (compare its recv_ns with the local clock), or nullptr.
  const ExecReport* peek_report() const { return reports_.empty() ? nullptr : &reports_.front().r; }
  void pop_report() {
    std::pop_heap(reports_.begin(), reports_.end(), Later{});
    reports_.pop_back();
  }
  const AccountSnapshot* peek_account() const { return accounts_.empty() ? nullptr : accounts_.front().snapshot.get(); }
  void pop_account() { accounts_.pop_front(); }

  Nanos next_client_event_ns() const {
    Nanos t = link_.next_change();
    if (!reports_.empty()) t = std::min(t, reports_.front().r.recv_ns);
    if (!accounts_.empty()) t = std::min(t, accounts_.front().snapshot->recv_ns);
    return t;
  }
  // Delivers the earliest client event (link change, exec report or account snapshot) due at or before
  // `upto`; false if there is none. `floor` raises the reported receive time: in live stepping the
  // event that caused a report can itself become known only after the report was nominally due.
  bool deliver_next(IExecListener& to, Nanos upto, Nanos floor = 0) {
    const Nanos t = next_client_event_ns();
    if (t > upto || t == sim::kNever) return false;
    const Nanos seen = std::max(t, floor);
    if (link_.next_change() == t) {
      connected_ = link_.pop_change();
      to.on_gateway_state(connected_, seen);
      return true;
    }
    const bool report_due = !reports_.empty() && reports_.front().r.recv_ns == t;
    const bool account_due = !accounts_.empty() && accounts_.front().snapshot->recv_ns == t;
    if (report_due && (!account_due || reports_.front().seq < accounts_.front().seq)) {
      ExecReport r = reports_.front().r;  // popped first: the listener may send new orders
      pop_report();
      r.recv_ns = seen;
      to.on_exec(r);
    } else {
      const std::unique_ptr<AccountSnapshot> s = std::move(accounts_.front().snapshot);
      accounts_.pop_front();
      s->recv_ns = seen;
      to.on_account(*s);
    }
    return true;
  }

  // ---- venue truth, for reconciliation tests and reporting --------------------------------------
  std::size_t instruments() const { return venues_.size(); }
  const InstrumentSpec& spec(InstrId i) const { return venues_[i]->spec; }
  const FeeSchedule& fees(InstrId i) const { return venues_[i]->fees; }
  const SimConfig& config() const { return cfg_; }
  const SimStats& stats() const { return stats_; }
  const SimVolume& volume(InstrId i) const { return venues_[i]->volume; }
  Lots venue_position(InstrId i) const { return venues_[i]->position; }
  std::size_t venue_open_orders() const {
    std::size_t n = 0;
    for (const auto& v : venues_) n += v->resting[0].size() + v->resting[1].size() + v->aggressive.size();
    return n;
  }
  // Estimated market quantity in front of a resting order; kUnknownQueue if unknown, -1 if not resting.
  Lots queue_ahead(OrderId id) const {
    for (const auto& v : venues_)
      for (const auto& side : v->resting)
        for (const Order& o : side)
          if (o.req.id == id) return o.ahead;
    return -1;
  }

 private:
  struct Request {
    enum Kind : std::uint8_t { New, Cancel, CancelAll, Account } kind = New;
    Nanos arrive_ns = 0;
    OrderRequest order;
  };
  struct Order {
    OrderRequest req;
    Nanos live_ns = 0;      // arrival at the venue
    Lots rem = 0;
    Lots cum = 0;
    Lots ahead = 0;         // market quantity in front of us; own orders are accounted separately
    Lots ahead_before = 0;  // `ahead` before the latest book update, for prints that arrive late (live)
    Lots displayed = 0;     // market size at our price in the latest book update
    bool cancel_requested = false;  // Gtc still waiting for its aggressive part to settle
  };
  struct Print { Ticks px; Lots qty; Side passive; };
  struct Taken { Ticks px; Lots qty; Side side; };
  struct Venue {
    Venue(InstrumentSpec s, FeeSchedule f) : spec(std::move(s)), fees(f) {}
    InstrumentSpec spec;
    FeeSchedule fees;
    L2Book book;
    Lots position = 0;
    std::array<std::vector<Order>, 2> resting;  // by Side, best price first, then arrival
    std::vector<Order> aggressive;              // waiting for a book update at or after their arrival
    std::vector<Print> prints;                  // since the last book update; only for cancel_ahead_frac
    SimVolume volume;
  };
  struct QueuedReport { std::uint64_t seq; ExecReport r; };
  struct QueuedAccount { std::uint64_t seq = 0; std::unique_ptr<AccountSnapshot> snapshot; };
  struct Later {
    bool operator()(const QueuedReport& a, const QueuedReport& b) const {
      return a.r.recv_ns != b.r.recv_ns ? a.r.recv_ns > b.r.recv_ns : a.seq > b.seq;
    }
  };

  static SimConfig checked(SimConfig c) { c.validate(); return c; }
  static std::size_t index(Side s) { return static_cast<std::size_t>(s); }
  static Lots reducible(const Venue& v, Side s) { return std::max<Lots>(0, -sign(s) * v.position); }
  // Multiplying prices by sign(side) makes "larger is more aggressive" true for both sides.
  static bool crosses(const L2Book& b, Side s, Ticks px) {
    const Ticks touch = b.side(opposite(s)).best().px;
    return px * sign(s) >= touch * sign(s);
  }
  static Lots visible(const L2Book& b, Side s, Ticks px) {
    const BookSide& side = b.side(s);
    if (!b.valid() || side.empty() || px * sign(s) < side.at(side.size() - 1).px * sign(s)) return kUnknownQueue;
    return side.qty_at(px);
  }

  // ---- requests ---------------------------------------------------------------------------------
  bool transmit(Request r, Nanos now) {
    if (link_.down(now)) return false;
    last_arrival_ns_ = std::max(last_arrival_ns_, now + cfg_.order_latency.draw(rng_order_));
    r.arrive_ns = last_arrival_ns_;
    inbox_.push_back(r);
    return true;
  }
  void admit_until(Nanos t) {
    while (!inbox_.empty() && inbox_.front().arrive_ns <= t) {
      const Request r = inbox_.front();
      inbox_.pop_front();
      if (link_.down(r.arrive_ns)) { ++stats_.requests_lost; continue; }
      switch (r.kind) {
        case Request::New: admit_order(r.order, r.arrive_ns); break;
        case Request::Cancel: admit_cancel(r.order, r.arrive_ns); break;
        case Request::CancelAll: admit_cancel_all(r.arrive_ns); break;
        case Request::Account: admit_account(r.arrive_ns); break;
      }
    }
  }
  void admit_order(const OrderRequest& o, Nanos t) {
    ++stats_.orders;
    const bool injected = rng_fault_.uniform() < cfg_.faults.reject_prob;
    const VenueReason why = injected ? VenueReason::Other : refusal(o);
    if (why != VenueReason::None) {
      ExecReport r = report(o, ExecType::Reject, t);
      r.reason = why;
      ++stats_.rejects;
      emit(r);
      return;
    }
    Venue& v = *venues_[o.instr];
    Order ord;
    ord.req = o;
    ord.live_ns = t;
    ord.rem = o.reduce_only ? std::min(o.qty, reducible(v, o.side)) : o.qty;
    ExecReport ack = report(o, ExecType::Ack, t);
    ack.leaves_qty = ord.rem;
    ++stats_.acks;
    emit(ack);
    if (is_aggressive(o.tif) || (o.tif == Tif::Gtc && v.book.valid() && crosses(v.book, o.side, o.px))) {
      v.aggressive.push_back(ord);
      // A book update stamped exactly at the arrival time was applied first (tie rule) and is already
      // "the first update at or after arrival". Anything older is stale and must not be used.
      if (v.book.valid() && v.book.exch_ns() == t) match_aggressive(v, t);
    } else {
      rest(v, ord);
    }
  }
  VenueReason refusal(const OrderRequest& o) const {
    if (o.instr >= venues_.size() || o.qty <= 0 || o.px <= 0) return VenueReason::InvalidParams;
    const Venue& v = *venues_[o.instr];
    auto same_id = [&](const Order& x) { return x.req.id == o.id; };
    for (const auto* list : {&v.resting[0], &v.resting[1], &v.aggressive})
      if (std::any_of(list->begin(), list->end(), same_id)) return VenueReason::InvalidParams;
    if (o.reduce_only) {
      if (reducible(v, o.side) == 0) return VenueReason::InvalidParams;
    } else if (v.spec.notional(o.px, o.qty) < v.spec.min_notional) {
      return VenueReason::InvalidParams;
    }
    if (o.tif == Tif::PostOnly && v.book.valid() && crosses(v.book, o.side, o.px)) return VenueReason::PostOnlyWouldCross;
    return VenueReason::None;
  }
  void admit_cancel(const OrderRequest& c, Nanos t) {
    if (c.instr < venues_.size()) {
      Venue& v = *venues_[c.instr];
      for (auto& side : v.resting) {
        for (auto it = side.begin(); it != side.end(); ++it) {
          if (it->req.id != c.id) continue;
          close(*it, t);
          side.erase(it);
          return;
        }
      }
      for (Order& o : v.aggressive)
        if (o.req.id == c.id && o.req.tif == Tif::Gtc) { o.cancel_requested = true; return; }
    }
    ExecReport r = report(c, ExecType::CancelReject, t);
    r.reason = VenueReason::UnknownOrder;
    ++stats_.cancel_rejects;
    emit(r);
  }
  void admit_cancel_all(Nanos t) {
    for (auto& v : venues_) {
      for (auto& side : v->resting) {
        for (Order& o : side) close(o, t);
        side.clear();
      }
      for (Order& o : v->aggressive) if (o.req.tif == Tif::Gtc) o.cancel_requested = true;
    }
  }
  void admit_account(Nanos t) {
    auto s = std::make_unique<AccountSnapshot>();
    s->exch_ns = t;
    s->complete = true;
    for (std::size_t i = 0; i < venues_.size(); ++i) {
      const Venue& v = *venues_[i];
      s->position[i] = v.position;
      for (const auto* list : {&v.resting[0], &v.resting[1], &v.aggressive}) {
        for (const Order& o : *list) {
          if (s->n_open == AccountSnapshot::kMaxOpen) { s->complete = false; break; }
          s->open[s->n_open++] = {o.req.id, o.req.instr, o.req.side, o.req.px, o.cum + o.rem, o.cum};
        }
      }
    }
    s->recv_ns = report_time(t);
    if (link_.down(s->recv_ns)) { ++stats_.reports_lost; return; }
    accounts_.push_back({++seq_, std::move(s)});
  }

  // ---- matching ---------------------------------------------------------------------------------
  void rest(Venue& v, Order o) {
    o.displayed = o.ahead = o.ahead_before = visible(v.book, o.req.side, o.req.px);
    if (o.displayed != kUnknownQueue && o.displayed > 0) {
      v.volume.joined += o.rem;
      v.volume.joined_behind += o.displayed;
    }
    auto& side = v.resting[index(o.req.side)];
    const int mul = sign(o.req.side);
    const auto at = std::find_if(side.begin(), side.end(), [&](const Order& x) { return x.req.px * mul < o.req.px * mul; });
    side.insert(at, o);
  }

  void on_print(Venue& v, const MdMsg& m) {
    if (m.h.flags & kFlagRpi) return;
    const Level p = m.levels[0];
    v.volume.printed += p.qty;
    const Side passive = opposite(m.aggressor());
    if (cfg_.cancel_ahead_frac > 0) v.prints.push_back({p.px, p.qty, passive});
    if (!v.book.valid()) return;
    Lots volume = p.qty;
    if (!v.resting[index(passive)].empty()) match_print(v, passive, p.px, volume, m.h.exch_ns, true);
    // A buyer lifting an offer BELOW our bid proves an offer our bid would have met first.
    if (!v.resting[index(opposite(passive))].empty()) match_print(v, opposite(passive), p.px, volume, m.h.exch_ns, false);
  }
  // `volume` is what the print still has to give. Own orders are served in price-time priority and
  // each lot they take is gone for the next one, so no printed lot is counted twice.
  void match_print(Venue& v, Side side, Ticks px, Lots& volume, Nanos t, bool at_price_counts) {
    auto& orders = v.resting[index(side)];
    const int mul = sign(side);
    // Live only: the print can arrive after a book update that already reflects it. It then consumes
    // the queue as it stood before that update.
    const bool late = t <= v.book.exch_ns();
    bool closed = false;
    for (Order& o : orders) {
      if (px * mul > o.req.px * mul) break;  // the market has not come this far
      if (o.live_ns >= t) continue;          // not resting yet (ties: prints go before arrivals)
      if (px * mul < o.req.px * mul) {
        const Lots q = cfg_.cap_through_fills ? std::min(volume, o.rem) : o.rem;
        if (q > 0) execute(v, o, o.req.px, q, true, t);
        volume -= std::min(volume, q);
      } else if (at_price_counts && volume > 0) {
        Lots& ahead = late ? o.ahead_before : o.ahead;
        if (ahead == kUnknownQueue) continue;
        const Lots eaten = std::min(volume, ahead);
        ahead -= eaten;
        if (late) o.ahead = std::min(o.ahead, o.ahead_before);
        const Lots q = std::min(volume - eaten, o.rem);
        if (q > 0) execute(v, o, o.req.px, q, true, t);
        volume -= q;
      }
      closed |= o.rem == 0;
    }
    if (closed) drop_closed(orders);
  }

  void on_book(Venue& v, const MdMsg& m) {
    const bool continuous = v.book.valid();
    const BookStatus st = v.book.apply(m);
    if (st == BookStatus::Duplicate) return;
    if (st == BookStatus::Ok) {
      for (const Side s : {Side::Buy, Side::Sell}) if (!v.resting[index(s)].empty()) requeue(v, s, m.h.exch_ns, continuous);
      // After requeue, so that the rest of a Gtc does not meet the very quotes it has just taken.
      if (!v.aggressive.empty()) match_aggressive(v, m.h.exch_ns);
    } else {
      ++stats_.book_faults;
    }
    v.prints.clear();
  }
  // Re-estimates our queue positions from a new book; fills what the opposite side has reached.
  void requeue(Venue& v, Side s, Nanos t, bool continuous) {
    auto& orders = v.resting[index(s)];
    bool closed = false;
    for (Order& o : orders) {
      if (crosses(v.book, s, o.req.px)) {
        execute(v, o, o.req.px, o.rem, true, t);
        closed |= o.rem == 0;
        continue;
      }
      const Lots shown = visible(v.book, s, o.req.px);
      o.ahead_before = o.ahead;
      if (shown != kUnknownQueue) {
        if (cfg_.cancel_ahead_frac > 0 && continuous && o.displayed != kUnknownQueue && o.ahead != kUnknownQueue) {
          const Lots cancelled = o.displayed - printed_at(v, s, o.req.px) - shown;
          if (cancelled > 0) o.ahead -= std::min(o.ahead, static_cast<Lots>(cfg_.cancel_ahead_frac * static_cast<double>(cancelled)));
        }
        o.ahead = std::min(o.ahead, shown);
      }
      o.displayed = shown;
    }
    if (closed) drop_closed(orders);
  }
  static Lots printed_at(const Venue& v, Side passive, Ticks px) {
    Lots q = 0;
    for (const Print& p : v.prints) if (p.px == px && p.passive == passive) q += p.qty;
    return q;
  }

  void match_aggressive(Venue& v, Nanos t) {
    taken_.clear();
    std::size_t waiting = 0;
    for (std::size_t i = 0; i < v.aggressive.size(); ++i) {
      Order o = v.aggressive[i];
      if (o.live_ns > t) { v.aggressive[waiting++] = o; continue; }  // live only: update predates the order
      const bool fillable = o.req.tif != Tif::Fok || depth_within(v, o) >= o.rem;
      if (fillable) walk_book(v, o, t);
      if (o.rem == 0) continue;
      if (o.req.tif == Tif::Gtc && !o.cancel_requested) rest(v, o);
      else close(o, t);
    }
    v.aggressive.resize(waiting);
  }
  // Displayed quantity left at a level after what our own orders took from this same update.
  Lots available(const Level& l, Side taker) const {
    Lots q = l.qty;
    for (const Taken& x : taken_) if (x.px == l.px && x.side == taker) q -= x.qty;
    return q;
  }
  Lots depth_within(const Venue& v, const Order& o) const {
    const BookSide& opp = v.book.side(opposite(o.req.side));
    const int mul = sign(o.req.side);
    Lots sum = 0;
    for (std::size_t i = 0; i < opp.size() && sum < o.rem; ++i) {
      const Level l = opp.at(i);
      if (l.px * mul > o.req.px * mul) break;
      sum += available(l, o.req.side);
    }
    return sum;
  }
  void walk_book(Venue& v, Order& o, Nanos t) {
    const BookSide& opp = v.book.side(opposite(o.req.side));
    const int mul = sign(o.req.side);
    for (std::size_t i = 0; i < opp.size() && o.rem > 0; ++i) {
      const Level l = opp.at(i);
      if (l.px * mul > o.req.px * mul) return;
      const Lots q = std::min(o.rem, available(l, o.req.side));
      if (q <= 0) continue;
      taken_.push_back({l.px, q, o.req.side});
      execute(v, o, l.px, q, false, t);
    }
  }

  void execute(Venue& v, Order& o, Ticks px, Lots qty, bool maker, Nanos t) {
    t = std::max(t, o.live_ns);
    if (o.req.reduce_only) qty = std::min(qty, reducible(v, o.req.side));
    if (qty > 0) {
      o.rem -= qty;
      o.cum += qty;
      v.position += sign(o.req.side) * qty;
      (maker ? v.volume.maker : v.volume.taker) += qty;
      ++(maker ? stats_.maker_fills : stats_.taker_fills);
      ExecReport r = report(o.req, ExecType::Fill, t);
      r.exec_id = ++exec_seq_;
      r.maker = maker;
      r.last_px = px;
      r.last_qty = qty;
      r.cum_qty = o.cum;
      r.leaves_qty = o.rem;
      r.fee = v.spec.notional(px, qty) * (maker ? v.fees.maker_bps : v.fees.taker_bps) * 1e-4;
      emit(r);
    }
    if (o.req.reduce_only && o.rem > 0 && reducible(v, o.req.side) == 0) close(o, t);
  }
  void close(Order& o, Nanos t) {  // cancels what is left
    ExecReport r = report(o.req, ExecType::Cancelled, std::max(t, o.live_ns));
    r.cum_qty = o.cum;
    o.rem = 0;
    ++stats_.cancels;
    emit(r);
  }
  static void drop_closed(std::vector<Order>& orders) {
    std::erase_if(orders, [](const Order& o) { return o.rem == 0; });
  }

  // ---- reports ----------------------------------------------------------------------------------
  static ExecReport report(const OrderRequest& o, ExecType type, Nanos t) {
    ExecReport r;
    r.id = o.id;
    r.instr = o.instr;
    r.side = o.side;
    r.type = type;
    r.exch_ns = t;
    return r;
  }
  Nanos report_time(Nanos exch_ns) {
    last_report_ns_ = std::max(last_report_ns_, exch_ns + cfg_.ack_latency.draw(rng_ack_));
    return last_report_ns_;
  }
  void emit(ExecReport r) {
    r.recv_ns = report_time(r.exch_ns);
    const bool drop = rng_fault_.uniform() < cfg_.faults.drop_report_prob;
    const bool duplicate = rng_fault_.uniform() < cfg_.faults.duplicate_report_prob;
    if (drop) { ++stats_.reports_lost; return; }
    if (link_.down(r.recv_ns)) {
      if (!cfg_.faults.backfill_on_reconnect || r.type != ExecType::Fill) { ++stats_.reports_lost; return; }
      r.recv_ns = link_.up_again(r.recv_ns) - 1;
      ++stats_.reports_backfilled;
      push_report(r);
      return;
    }
    push_report(r);
    if (!duplicate) return;
    r.recv_ns += 1 + cfg_.ack_latency.draw(rng_fault_);  // outside the FIFO: newer reports may overtake it
    if (link_.down(r.recv_ns)) return;
    ++stats_.reports_duplicated;
    push_report(r);
  }
  void push_report(const ExecReport& r) {
    reports_.push_back({++seq_, r});
    std::push_heap(reports_.begin(), reports_.end(), Later{});
  }

  SimConfig cfg_;
  sim::Rng rng_order_, rng_ack_, rng_fault_;
  sim::LinkSchedule link_;
  bool connected_ = true;
  std::vector<std::unique_ptr<Venue>> venues_;
  std::vector<Taken> taken_;  // scratch of match_aggressive
  sim::RingQueue<Request> inbox_;
  std::vector<QueuedReport> reports_;  // min-heap on (recv_ns, seq)
  sim::RingQueue<QueuedAccount> accounts_;
  Nanos last_arrival_ns_ = 0, last_report_ns_ = 0, market_ns_ = 0;
  std::uint64_t seq_ = 0, exec_seq_ = 0;
  SimStats stats_;
};

}  // namespace hft

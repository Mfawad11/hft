// Order lifecycle bookkeeping: what we asked the venue to do, what it answered, and what we
// therefore believe is live. Single threaded. All memory is allocated in the constructor.
//
//   PendingNew -> Live -> (PendingCancel) -> Filled | Cancelled,   PendingNew -> Rejected
//   any pending state -> Unknown on timeout or disconnect; resolved by a late report or a snapshot
//
// Venue reports may be lost, duplicated or reordered, so transitions are driven by what a report
// proves, not by the order in which reports arrive:
//   - A fill is applied exactly once, whatever state the order is in, because the position is real.
//   - A finished order stays resolvable for `terminal_grace` so late duplicates are recognised.
//   - Absence from a snapshot only proves something about orders old enough to have been in it.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>

#include "hft/core/config.hpp"
#include "hft/core/orders.hpp"

namespace hft {

enum class OrderState : std::uint8_t { Free, PendingNew, Live, PendingCancel, Unknown, Filled, Cancelled, Rejected };

constexpr const char* to_string(OrderState s) {
  constexpr const char* n[] = {"Free", "PendingNew", "Live", "PendingCancel", "Unknown", "Filled", "Cancelled", "Rejected"};
  return n[static_cast<int>(s)];
}
constexpr bool is_open(OrderState s) { return s >= OrderState::PendingNew && s <= OrderState::Unknown; }
constexpr bool is_terminal(OrderState s) { return s >= OrderState::Filled; }

// Owner of fills no strategy asked for: adopted venue orders and position adjustments. One past the
// last real strategy, so per-strategy arrays that may see it need kMaxStrategies + 1 entries.
inline constexpr StrategyId kUnattributed = static_cast<StrategyId>(kMaxStrategies);

struct Order {
  OrderRequest req{};
  OrderState state = OrderState::Free;
  VenueReason reason = VenueReason::None;  // latest reject/cancel reason given by the venue
  bool cancel_requested = false;           // we asked for a cancel at least once
  bool adopted = false;                    // found at the venue, not sent by this process
  bool inferred = false;                   // terminal state deduced from a snapshot, not reported
  std::uint8_t cancel_rejects = 0;         // consecutive refused cancels
  Lots cum_qty = 0;                        // sum of the unique fills applied here
  Lots venue_cum = 0;                      // highest cumulative fill the venue has told us; >= cum_qty
  std::int64_t fill_value = 0;             // sum(px * qty) of applied fills, tick-lots
  double fees = 0;
  Nanos sent_ns = 0;
  Nanos ack_ns = 0;          // first proof that the order was live (ack, fill or snapshot)
  Nanos cancel_sent_ns = 0;  // non-zero only while a cancel is unanswered
  Nanos last_ns = 0;
  Nanos done_ns = 0;         // local time it became terminal
  Nanos done_exch_ns = 0;    // venue time of the same event
  Nanos resolve_after = 0;   // earliest snapshot time at which absence proves the order is gone

  bool open() const { return is_open(state); }
  bool terminal() const { return is_terminal(state); }
  Lots leaves() const { return req.qty - venue_cum; }        // what can still trade
  bool fill_gap() const { return venue_cum > cum_qty; }      // the venue counted a fill we have not seen
  double avg_fill_px() const { return cum_qty ? static_cast<double>(fill_value) / static_cast<double>(cum_qty) : 0; }  // ticks
};

enum class ApplyStatus : std::uint8_t {
  Applied,
  Duplicate,     // already known, or overtaken by later news; nothing changed
  UnknownOrder,  // not ours or long recycled. For a Fill the position may be wrong: reconcile
  Invalid,       // contradicts the order (overfill, wrong side, no exec id); nothing changed, reconcile
};

struct ApplyResult {
  ApplyStatus status = ApplyStatus::Invalid;
  Lots fill_qty = 0;       // newly filled quantity, exactly once per unique fill
  Order* order = nullptr;  // valid until the slot is recycled
};

enum class ReconcileAction : std::uint8_t {
  NowLive,     // unresolved order confirmed open by the venue
  Gone,        // unresolved order absent from the venue: finished, fills (if any) show up as a position difference
  Missing,     // believed open but absent: now Unknown, the next snapshot decides
  Adopted,     // open at the venue, unknown to us: tracked from now on so that it can be cancelled
  NotAdopted,  // same, but it cannot be tracked (no id or pool full): use cancel_all
  Revived,     // believed finished but the venue still lists it
  FillGap,     // the venue counts more fills on this order than we have received
};

struct ReconcileResult {
  struct Item { OrderId id = 0; ReconcileAction action = ReconcileAction::NowLive; };
  static constexpr std::size_t kMaxItems = 2 * AccountSnapshot::kMaxOpen;

  bool applied = false;  // false: incomplete, undated or out-of-order snapshot; nothing was touched
  std::array<Lots, kMaxInstruments> position_diff{};  // venue minus ours, both as of the snapshot
  bool position_mismatch = false;   // some difference is non-zero; may still be a report in flight
  bool mismatch_confirmed = false;  // the same difference has outlived `mismatch_confirm`: it is real
  bool truncated = false;           // more than kMaxItems findings, some are not listed
  std::size_t n_items = 0;
  std::array<Item, kMaxItems> items{};

  void add(OrderId id, ReconcileAction a) {
    if (n_items < kMaxItems) items[n_items++] = {id, a};
    else truncated = true;
  }
  std::size_t count(ReconcileAction a) const {
    return static_cast<std::size_t>(std::count_if(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(n_items), [a](const Item& i) { return i.action == a; }));
  }
};

struct OmsConfig {
  std::size_t capacity = 4096;           // tracked orders: open plus recently finished
  std::size_t fill_memory = 8192;        // exec ids remembered for de-duplication
  Nanos terminal_grace = 60 * kSecond;
  Nanos snapshot_margin = 1 * kSecond;   // order latency plus clock error tolerated when reading absence
  Nanos mismatch_confirm = 1 * kSecond;

  static OmsConfig from_config(const Config& c) {
    OmsConfig o;
    const auto ms = [&](const char* k, Nanos d) { return static_cast<Nanos>(c.num(k, static_cast<double>(d) / kMilli) * kMilli); };
    o.capacity = static_cast<std::size_t>(c.integer("oms.capacity", static_cast<std::int64_t>(o.capacity)));
    o.fill_memory = static_cast<std::size_t>(c.integer("oms.fill_memory", static_cast<std::int64_t>(o.fill_memory)));
    o.terminal_grace = ms("oms.terminal_grace_ms", o.terminal_grace);
    o.snapshot_margin = ms("oms.snapshot_margin_ms", o.snapshot_margin);
    o.mismatch_confirm = ms("oms.mismatch_confirm_ms", o.mismatch_confirm);
    o.validate();
    return o;
  }
  void validate() const {
    if (capacity < 1 || capacity > (1u << 24) || fill_memory < 1 || fill_memory > (1u << 24)) throw std::runtime_error("oms: capacity and fill_memory must be in [1, 2^24]");
    if (terminal_grace < 0 || snapshot_margin < 0 || mismatch_confirm < 0) throw std::runtime_error("oms: durations must not be negative");
  }
};

namespace detail {

// Fixed-capacity index from non-zero 64-bit keys to 32-bit values. Linear probing at a load of at
// most 1/2 with backward-shift deletion, so lookups stay short however long the process runs.
class FlatIndex {
 public:
  static constexpr std::uint32_t kNone = ~std::uint32_t{0};

  explicit FlatIndex(std::size_t max_entries)
      : mask_(std::bit_ceil(2 * max_entries) - 1),
        shift_(64 - std::countr_zero(mask_ + 1)),
        cells_(std::make_unique<Cell[]>(mask_ + 1)) {}

  std::uint32_t find(std::uint64_t key) const {
    for (std::size_t i = home(key); cells_[i].key != 0; i = (i + 1) & mask_)
      if (cells_[i].key == key) return cells_[i].value;
    return kNone;
  }
  // Precondition: key != 0, absent, and fewer than max_entries keys stored.
  void insert(std::uint64_t key, std::uint32_t value) {
    std::size_t i = home(key);
    while (cells_[i].key != 0) i = (i + 1) & mask_;
    cells_[i] = {key, value};
  }
  void erase(std::uint64_t key) {
    std::size_t hole = home(key);
    while (cells_[hole].key != key) {
      if (cells_[hole].key == 0) return;
      hole = (hole + 1) & mask_;
    }
    // Pull later members of the probe chain back unless that would move one before its home cell.
    for (std::size_t j = (hole + 1) & mask_; cells_[j].key != 0; j = (j + 1) & mask_) {
      if (((j - home(cells_[j].key)) & mask_) < ((j - hole) & mask_)) continue;
      cells_[hole] = cells_[j];
      hole = j;
    }
    cells_[hole] = {};
  }

 private:
  struct Cell { std::uint64_t key = 0; std::uint32_t value = 0; };
  std::size_t home(std::uint64_t k) const { return static_cast<std::size_t>((k * 0x9E3779B97F4A7C15ull) >> shift_); }
  std::size_t mask_;
  int shift_;
  std::unique_ptr<Cell[]> cells_;
};

// The most recent fills: exec-id de-duplication, plus "what traded after time T" for comparing our
// position with a snapshot taken at T.
class FillMemory {
 public:
  struct Entry { std::uint64_t exec_id = 0; Nanos exch_ns = 0; Lots signed_qty = 0; InstrId instr = 0; };

  explicit FillMemory(std::size_t n) : cap_(n), ring_(std::make_unique<Entry[]>(n)), index_(n) {}

  bool contains(std::uint64_t exec_id) const { return index_.find(exec_id) != FlatIndex::kNone; }
  void add(const Entry& e) {
    const auto i = static_cast<std::uint32_t>(next_++ % cap_);
    Entry& slot = ring_[i];
    if (slot.exec_id != 0) {
      index_.erase(slot.exec_id);
      forgotten_ns_ = std::max(forgotten_ns_, slot.exch_ns);
    }
    slot = e;
    index_.insert(e.exec_id, i);
  }
  // False when a fill later than t has already been overwritten, i.e. net_after(t) would lie.
  bool covers(Nanos t) const { return forgotten_ns_ <= t; }
  Lots net_after(InstrId instr, Nanos t) const {
    Lots sum = 0;
    for (std::size_t i = 0, n = std::min<std::size_t>(next_, cap_); i < n; ++i)
      if (ring_[i].instr == instr && ring_[i].exch_ns > t) sum += ring_[i].signed_qty;
    return sum;
  }

 private:
  std::size_t cap_;
  std::unique_ptr<Entry[]> ring_;
  FlatIndex index_;
  std::uint64_t next_ = 0;
  Nanos forgotten_ns_ = 0;
};

}  // namespace detail

class OrderManager {
 public:
  struct Stats {
    std::uint64_t duplicates = 0;
    std::uint64_t unknown_order = 0;
    std::uint64_t invalid = 0;           // includes overfills
    std::uint64_t overfills = 0;
    std::uint64_t fills_before_ack = 0;
    std::uint64_t late_fills = 0;        // applied after the order was already terminal
    std::uint64_t revived = 0;
    std::uint64_t pool_exhausted = 0;
  };

  OrderManager(std::span<const InstrumentSpec> specs, OrderId first_id, const OmsConfig& cfg = {})
      : cfg_(validated(cfg)), n_instr_(specs.size()), next_id_(first_id),
        slots_(std::make_unique<Slot[]>(cfg.capacity)), index_(cfg.capacity), fills_(cfg.fill_memory) {
    if (specs.empty() || specs.size() > kMaxInstruments) throw std::invalid_argument("oms: instrument count");
    if (first_id == 0) throw std::invalid_argument("oms: order id 0 is reserved");
    for (std::size_t i = cfg.capacity; i-- > 0;) push_front(free_, static_cast<std::uint32_t>(i));
  }
  OrderManager(const OrderManager&) = delete;
  OrderManager& operator=(const OrderManager&) = delete;

  OrderId next_id() { return next_id_++; }

  // Registers an order as PendingNew; call it before transmitting. nullptr means "do not send": the
  // request is malformed or no slot is free (finished orders are not evicted before their grace ends).
  Order* create(const OrderRequest& r, Nanos now) {
    if (r.id == 0 || r.qty <= 0 || r.instr >= n_instr_ || index_.find(r.id) != FlatIndex::kNone) { ++stats_.invalid; return nullptr; }
    Slot* s = allocate(r.id, r.instr, now);
    if (!s) return nullptr;
    s->req = r;
    s->sent_ns = s->last_ns = now;
    s->resolve_after = now + cfg_.snapshot_margin;
    return s;
  }

  Order* find(OrderId id) { return lookup(id); }
  const Order* find(OrderId id) const { return const_cast<OrderManager*>(this)->lookup(id); }

  ApplyResult on_exec(const ExecReport& r) {
    Slot* s = lookup(r.id);
    if (!s) {
      if (r.type == ExecType::Fill && r.exec_id != 0 && fills_.contains(r.exec_id)) { ++stats_.duplicates; return {ApplyStatus::Duplicate, 0, nullptr}; }
      ++stats_.unknown_order;
      if (r.type == ExecType::Fill) suspect_ = true;
      return {ApplyStatus::UnknownOrder, 0, nullptr};
    }
    switch (r.type) {
      case ExecType::Ack: return apply_ack(*s, r);
      case ExecType::Reject: return apply_reject(*s, r);
      case ExecType::Fill: return apply_fill(*s, r);
      case ExecType::Cancelled: return apply_cancelled(*s, r);
      case ExecType::CancelReject: return apply_cancel_reject(*s, r);
    }
    ++stats_.invalid;
    return {ApplyStatus::Invalid, 0, s};
  }

  // --- Transitions caused by this process ---------------------------------------------------------

  // The gateway guaranteed that the order never left: it is finished without venue involvement.
  void mark_not_sent(Order& o, Nanos now) {
    Slot& s = slot(o);
    if (!s.open()) return;
    s.reason = VenueReason::NotConnected;
    finish(s, OrderState::Rejected, now, now, false);
  }
  // Call before transmitting the cancel; undo with mark_cancel_not_sent if the gateway refuses it.
  // An Unknown order stays Unknown: the cancel does not tell us anything about it yet.
  void mark_cancel_sent(Order& o, Nanos now) {
    Slot& s = slot(o);
    if (!s.open()) return;
    s.cancel_requested = true;
    s.cancel_sent_ns = now;
    s.last_ns = now;
    if (s.state != OrderState::Unknown) set_state(s, OrderState::PendingCancel);
  }
  void mark_cancel_not_sent(Order& o) {
    Slot& s = slot(o);
    if (!s.open()) return;
    s.cancel_sent_ns = 0;
    if (s.state == OrderState::PendingCancel) set_state(s, s.ack_ns ? OrderState::Live : OrderState::PendingNew);
  }
  // No answer in time, or the connection that would have carried it is gone.
  void mark_unknown(Order& o, Nanos now) {
    Slot& s = slot(o);
    if (!s.open() || s.state == OrderState::Unknown) return;
    s.last_ns = now;
    s.resolve_after = std::max(s.sent_ns, s.cancel_sent_ns) + cfg_.snapshot_margin;
    set_state(s, OrderState::Unknown);
  }
  void mark_all_unknown(Nanos now) {
    for (std::size_t i = 0; i < n_instr_; ++i) for_each_open(static_cast<InstrId>(i), [&](Order& o) { mark_unknown(o, now); });
  }

  // --- Reconciliation -----------------------------------------------------------------------------

  // Compares our view with the venue's. The caller decides what a confirmed mismatch means (it should
  // trip the kill switch); this class never edits its own position to make a difference disappear.
  ReconcileResult reconcile(const AccountSnapshot& snap, Nanos now) {
    ReconcileResult r;
    const Nanos t = snap.exch_ns;
    if (!snap.complete || t <= 0 || t < last_snapshot_exch_ || snap.n_open > AccountSnapshot::kMaxOpen || !fills_.covers(t)) return r;
    r.applied = true;
    last_snapshot_exch_ = t;
    last_reconciled_ns_ = now;
    ++epoch_;

    for (std::size_t i = 0; i < snap.n_open; ++i) {
      const OpenOrderInfo& v = snap.open[i];
      Slot* s = lookup(v.id);
      if (!s) {
        s = static_cast<Slot*>(adopt(v, now));
        r.add(v.id, s ? ReconcileAction::Adopted : ReconcileAction::NotAdopted);
        if (s) s->seen = epoch_;
        continue;
      }
      s->seen = epoch_;
      if (s->terminal()) {
        if (s->done_exch_ns + cfg_.snapshot_margin >= t) continue;  // finished after the snapshot was taken
        revive(*s, now);
        r.add(v.id, ReconcileAction::Revived);
      } else if (s->state == OrderState::Unknown || s->state == OrderState::PendingNew) {
        if (s->ack_ns == 0) s->ack_ns = now;
        s->cancel_sent_ns = 0;  // a cancel that should have worked by now did not; it may be repeated
        s->last_ns = now;
        set_state(*s, OrderState::Live);
        r.add(v.id, ReconcileAction::NowLive);
      }
      raise_venue_cum(*s, v.cum_qty);
      if (s->fill_gap()) r.add(v.id, ReconcileAction::FillGap);
    }

    for (std::size_t i = 0; i < n_instr_; ++i) {
      for_each_open(static_cast<InstrId>(i), [&](Order& o) {
        Slot& s = slot(o);
        if (s.seen == epoch_ || t < s.resolve_after) return;
        if (s.state == OrderState::Unknown) {
          finish(s, OrderState::Cancelled, now, t, true);
          r.add(s.req.id, ReconcileAction::Gone);
        } else {
          mark_unknown(s, now);
          s.resolve_after = t + cfg_.snapshot_margin;  // its final report may be in flight: ask again first
          r.add(s.req.id, ReconcileAction::Missing);
        }
      });
      const Lots ours = position_[i] - fills_.net_after(static_cast<InstrId>(i), t);
      const Lots diff = snap.position[i] - ours;
      Mismatch& m = mismatch_[i];
      r.position_diff[i] = diff;
      if (diff == 0) { m = {}; continue; }
      r.position_mismatch = true;
      if (diff != m.diff) m = {diff, t};
      if (t - m.since >= cfg_.mismatch_confirm) r.mismatch_confirmed = true;
    }
    suspect_ = r.position_mismatch;
    return r;
  }

  // Starts tracking an order that exists at the venue but not here. Its past fills are assumed to be
  // part of the position baseline already.
  Order* adopt(const OpenOrderInfo& v, Nanos now) {
    if (v.id == 0 || v.qty <= 0 || v.cum_qty < 0 || v.cum_qty > v.qty || v.instr >= n_instr_ || index_.find(v.id) != FlatIndex::kNone) return nullptr;
    Slot* s = allocate(v.id, v.instr, now);
    if (!s) return nullptr;
    s->req = {v.id, v.instr, v.side, Tif::Gtc, kUnattributed, false, v.px, v.qty, now};
    s->adopted = true;
    s->cum_qty = s->venue_cum = v.cum_qty;
    s->sent_ns = s->ack_ns = s->last_ns = now;
    set_state(*s, OrderState::Live);
    return s;
  }
  // Replays a `Gone` decision taken by an earlier reconcile (journal recovery).
  void mark_gone(Order& o, Nanos snapshot_exch_ns, Nanos now) {
    Slot& s = slot(o);
    if (s.open()) finish(s, OrderState::Cancelled, now, snapshot_exch_ns, true);
  }

  // Baseline at start-up, or an operator-approved correction after a confirmed mismatch.
  void set_position(InstrId instr, Lots lots) { position_.at(instr) = lots; mismatch_[instr] = {}; }

  // Recycles finished orders whose grace period is over.
  void housekeeping(Nanos now) { while (recycle_oldest(now)) {} }

  // --- Queries --------------------------------------------------------------------------------------

  // Sum of unique fills plus the baseline.
  Lots position(InstrId instr) const { return position_[instr]; }
  std::size_t open_count() const { return open_total_; }
  std::size_t open_count(InstrId instr) const { return open_[instr].size; }
  std::size_t unknown_count() const { return unknown_; }
  std::size_t gap_count() const { return gaps_; }
  // Something is unresolved that only a fresh account snapshot can settle.
  bool needs_account() const { return unknown_ > 0 || gaps_ > 0 || suspect_; }
  Nanos last_reconciled_ns() const { return last_reconciled_ns_; }
  std::size_t instruments() const { return n_instr_; }
  const Stats& stats() const { return stats_; }
  const OmsConfig& config() const { return cfg_; }

  // Visits open orders of one instrument, oldest first. The callback may finish the visited order.
  template <class Fn>
  void for_each_open(InstrId instr, Fn&& fn) {
    for (std::uint32_t i = open_[instr].head; i != kNil;) {
      Slot& s = slots_[i];
      i = s.next;
      fn(static_cast<Order&>(s));
    }
  }
  template <class Fn>
  void for_each_open(InstrId instr, Fn&& fn) const {
    for (std::uint32_t i = open_[instr].head; i != kNil; i = slots_[i].next) fn(static_cast<const Order&>(slots_[i]));
  }

 private:
  using FlatIndex = detail::FlatIndex;
  static constexpr std::uint32_t kNil = FlatIndex::kNone;

  struct Slot : Order {
    std::uint32_t prev = kNil;
    std::uint32_t next = kNil;
    std::uint32_t seen = 0;  // reconcile epoch in which the venue last listed this order
    bool gap_counted = false;
  };
  struct List { std::uint32_t head = kNil, tail = kNil; std::size_t size = 0; };
  struct Mismatch { Lots diff = 0; Nanos since = 0; };

  static const OmsConfig& validated(const OmsConfig& c) { c.validate(); return c; }
  static Slot& slot(Order& o) { return static_cast<Slot&>(o); }
  std::uint32_t index_of(const Slot& s) const { return static_cast<std::uint32_t>(&s - slots_.get()); }
  Slot* lookup(OrderId id) {
    if (id == 0) return nullptr;
    const std::uint32_t i = index_.find(id);
    return i == kNil ? nullptr : &slots_[i];
  }

  void push_front(List& l, std::uint32_t i) {
    Slot& s = slots_[i];
    s.prev = kNil;
    s.next = l.head;
    (l.head == kNil ? l.tail : slots_[l.head].prev) = i;
    l.head = i;
    ++l.size;
  }
  void push_back(List& l, std::uint32_t i) {
    Slot& s = slots_[i];
    s.next = kNil;
    s.prev = l.tail;
    (l.tail == kNil ? l.head : slots_[l.tail].next) = i;
    l.tail = i;
    ++l.size;
  }
  void unlink(List& l, std::uint32_t i) {
    Slot& s = slots_[i];
    (s.prev == kNil ? l.head : slots_[s.prev].next) = s.next;
    (s.next == kNil ? l.tail : slots_[s.next].prev) = s.prev;
    --l.size;
  }

  Slot* allocate(OrderId id, InstrId instr, Nanos now) {
    recycle_oldest(now);  // amortised: at most one slot is needed per order
    const std::uint32_t i = free_.head;
    if (i == kNil) { ++stats_.pool_exhausted; return nullptr; }
    unlink(free_, i);
    Slot& s = slots_[i];
    s = Slot{};
    s.req.id = id;
    s.req.instr = instr;
    s.state = OrderState::PendingNew;
    push_back(open_[instr], i);
    ++open_total_;
    index_.insert(id, i);
    next_id_ = std::max(next_id_, id + 1);
    return &s;
  }
  bool recycle_oldest(Nanos now) {
    const std::uint32_t i = done_.head;
    if (i == kNil || now - slots_[i].done_ns < cfg_.terminal_grace) return false;
    Slot& s = slots_[i];
    index_.erase(s.req.id);
    if (s.gap_counted) --gaps_;
    unlink(done_, i);
    s.state = OrderState::Free;
    push_front(free_, i);
    return true;
  }

  // The only place where an order changes state: keeps the lists and counters consistent.
  void set_state(Slot& s, OrderState to) {
    const OrderState from = s.state;
    if (from == to) return;
    unknown_ += static_cast<std::size_t>(to == OrderState::Unknown);
    unknown_ -= static_cast<std::size_t>(from == OrderState::Unknown);
    s.state = to;
    if (is_open(from) == is_open(to)) return;
    const std::uint32_t i = index_of(s);
    List& working = open_[s.req.instr];
    if (is_open(to)) { unlink(done_, i); push_back(working, i); ++open_total_; }
    else { unlink(working, i); push_back(done_, i); --open_total_; }
  }
  void finish(Slot& s, OrderState to, Nanos now, Nanos exch_ns, bool inferred) {
    set_state(s, to);
    s.cancel_sent_ns = 0;
    s.last_ns = s.done_ns = now;
    s.done_exch_ns = exch_ns;
    s.inferred = inferred;
  }
  void revive(Slot& s, Nanos now) {
    set_state(s, OrderState::Live);
    if (s.ack_ns == 0) s.ack_ns = now;
    s.last_ns = now;
    s.done_ns = s.done_exch_ns = 0;
    s.inferred = false;
    ++stats_.revived;
  }
  void raise_venue_cum(Slot& s, Lots venue_cum) {
    s.venue_cum = std::clamp(venue_cum, std::max(s.venue_cum, s.cum_qty), s.req.qty);
    if (s.fill_gap() == s.gap_counted) return;
    s.gap_counted = !s.gap_counted;
    if (s.gap_counted) ++gaps_; else --gaps_;
  }
  ApplyResult duplicate(Slot& s) { ++stats_.duplicates; return {ApplyStatus::Duplicate, 0, &s}; }

  // The order is live as far as this report can tell; an unanswered cancel keeps the doubt alive.
  void confirm_live(Slot& s, Nanos now) {
    if (s.ack_ns == 0) s.ack_ns = now;
    if (s.state == OrderState::PendingNew || (s.state == OrderState::Unknown && s.cancel_sent_ns == 0)) set_state(s, OrderState::Live);
  }

  ApplyResult apply_ack(Slot& s, const ExecReport& r) {
    if (s.ack_ns != 0) return duplicate(s);
    if (s.open()) {
      confirm_live(s, r.recv_ns);
    } else if (s.inferred && r.exch_ns > s.done_exch_ns) {
      revive(s, r.recv_ns);  // it reached the book only after the snapshot that did not list it
    } else {
      return duplicate(s);
    }
    s.last_ns = r.recv_ns;
    return {ApplyStatus::Applied, 0, &s};
  }

  ApplyResult apply_reject(Slot& s, const ExecReport& r) {
    if (!s.open()) { s.inferred = false; return duplicate(s); }
    s.reason = r.reason;
    finish(s, s.cum_qty > 0 ? OrderState::Cancelled : OrderState::Rejected, r.recv_ns, r.exch_ns, false);
    return {ApplyStatus::Applied, 0, &s};
  }

  ApplyResult apply_fill(Slot& s, const ExecReport& r) {
    const bool malformed = r.exec_id == 0 || r.last_qty <= 0 || r.instr != s.req.instr || r.side != s.req.side || r.cum_qty > s.req.qty;
    if (!malformed) {
      if (fills_.contains(r.exec_id)) return duplicate(s);
      // The id memory is bounded. While no fill is outstanding, every genuinely new fill must raise
      // the venue's cumulative count, so one that does not is an old fill whose id was forgotten.
      if (r.cum_qty > 0 && r.cum_qty <= s.venue_cum && !s.fill_gap()) return duplicate(s);
    }
    const bool overfill = !malformed && s.cum_qty + r.last_qty > s.req.qty;
    if (malformed || overfill) {
      ++stats_.invalid;
      stats_.overfills += overfill;
      suspect_ = true;
      return {ApplyStatus::Invalid, 0, &s};
    }

    const Lots signed_qty = sign(s.req.side) * r.last_qty;
    fills_.add({r.exec_id, r.exch_ns, signed_qty, s.req.instr});
    position_[s.req.instr] += signed_qty;
    s.cum_qty += r.last_qty;
    s.fill_value += std::int64_t{r.last_px} * r.last_qty;
    s.fees += r.fee;
    raise_venue_cum(s, r.cum_qty);
    stats_.fills_before_ack += s.ack_ns == 0;
    stats_.late_fills += s.terminal();

    const bool complete = s.venue_cum == s.req.qty;
    if (complete || r.leaves_qty == 0) {
      const OrderState to = complete ? OrderState::Filled : OrderState::Cancelled;  // second case: IOC remainder
      if (s.ack_ns == 0) s.ack_ns = r.recv_ns;
      if (s.open()) finish(s, to, r.recv_ns, r.exch_ns, false);
      else if (complete) { set_state(s, OrderState::Filled); s.inferred = false; }
    } else if (s.open()) {
      confirm_live(s, r.recv_ns);
    } else if (s.state == OrderState::Rejected || (s.inferred && r.exch_ns > s.done_exch_ns)) {
      revive(s, r.recv_ns);  // it traded after we wrote it off, and some of it is still working
    }
    s.last_ns = r.recv_ns;
    return {ApplyStatus::Applied, r.last_qty, &s};
  }

  ApplyResult apply_cancelled(Slot& s, const ExecReport& r) {
    raise_venue_cum(s, r.cum_qty);  // reveals fills whose reports are still missing
    if (!s.open()) { s.inferred = false; return duplicate(s); }
    s.reason = r.reason;
    finish(s, OrderState::Cancelled, r.recv_ns, r.exch_ns, false);
    return {ApplyStatus::Applied, 0, &s};
  }

  ApplyResult apply_cancel_reject(Slot& s, const ExecReport& r) {
    if (!s.open() || s.cancel_sent_ns == 0) return duplicate(s);
    s.cancel_sent_ns = 0;
    s.last_ns = r.recv_ns;
    s.reason = r.reason;
    if (s.cancel_rejects < 255) ++s.cancel_rejects;
    // "No such order" means it already finished (that report is on its way or lost) or never arrived.
    if (r.reason == VenueReason::UnknownOrder) mark_unknown(s, r.recv_ns);
    else set_state(s, s.ack_ns ? OrderState::Live : OrderState::PendingNew);
    return {ApplyStatus::Applied, 0, &s};
  }

  OmsConfig cfg_;
  std::size_t n_instr_;
  OrderId next_id_;
  std::unique_ptr<Slot[]> slots_;
  FlatIndex index_;
  detail::FillMemory fills_;
  std::array<List, kMaxInstruments> open_{};
  List done_{};  // finished orders, oldest first
  List free_{};
  std::array<Lots, kMaxInstruments> position_{};
  std::array<Mismatch, kMaxInstruments> mismatch_{};
  std::size_t open_total_ = 0, unknown_ = 0, gaps_ = 0;
  std::uint32_t epoch_ = 0;
  Nanos last_snapshot_exch_ = 0, last_reconciled_ns_ = 0;
  bool suspect_ = false;  // a fill we could not book, or an unexplained position difference
  Stats stats_{};
};

}  // namespace hft

// Order manager and ledger: lifecycle, duplicates, reordering, reconciliation, PnL accounting.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <map>
#include <random>
#include <unordered_map>
#include <vector>

#include "hft/exec/ledger.hpp"
#include "hft/exec/order_manager.hpp"

using namespace hft;

namespace {

const std::vector<InstrumentSpec> kSpecs = {InstrumentSpec::make("ADAUSDT", 0.0001, 1), InstrumentSpec::make("BTCUSDT", 0.1, 0.001)};
constexpr Nanos kT0 = 1'000 * kSecond;

OrderRequest request(OrderId id, Side side = Side::Buy, Lots qty = 100, Ticks px = 1200, InstrId instr = 0, StrategyId strategy = 0) {
  return {id, instr, side, Tif::PostOnly, strategy, false, px, qty, 0};
}
ExecReport report(const OrderRequest& o, ExecType type, Nanos at, VenueReason why = VenueReason::None) {
  ExecReport r;
  r.id = o.id;
  r.instr = o.instr;
  r.side = o.side;
  r.type = type;
  r.reason = why;
  r.exch_ns = at - 10 * kMilli;
  r.recv_ns = at;
  return r;
}
ExecReport fill(const OrderRequest& o, std::uint64_t exec_id, Lots last, Lots cum, Nanos at, double fee = 0) {
  ExecReport r = report(o, ExecType::Fill, at);
  r.exec_id = exec_id;
  r.last_px = o.px;
  r.last_qty = last;
  r.cum_qty = cum;
  r.leaves_qty = o.qty - cum;
  r.maker = true;
  r.fee = fee;
  return r;
}
AccountSnapshot snapshot(Nanos t) {
  AccountSnapshot s;
  s.exch_ns = t;
  s.recv_ns = t + 50 * kMilli;
  s.complete = true;
  return s;
}
void list_open(AccountSnapshot& s, const OrderRequest& o, Lots cum = 0) { s.open[s.n_open++] = {o.id, o.instr, o.side, o.px, o.qty, cum}; }

struct Fixture {
  OrderManager oms{kSpecs, 1};
  Order* place(Side side = Side::Buy, Lots qty = 100, Nanos at = kT0) { return oms.create(request(oms.next_id(), side, qty), at); }
  // Drives a fresh order into the given state by the shortest legal path.
  Order* in_state(OrderState s, Lots filled = 0) {
    Order* o = place();
    if (s == OrderState::PendingNew) return o;
    if (s == OrderState::Rejected) { oms.on_exec(report(o->req, ExecType::Reject, kT0 + 1)); return o; }
    if (s != OrderState::Unknown) oms.on_exec(report(o->req, ExecType::Ack, kT0 + 1));
    if (filled) oms.on_exec(fill(o->req, 900'000 + o->req.id, filled, filled, kT0 + 2));
    if (s == OrderState::PendingCancel) oms.mark_cancel_sent(*o, kT0 + 3);
    if (s == OrderState::Unknown) oms.mark_unknown(*o, kT0 + 3);
    if (s == OrderState::Cancelled) oms.on_exec(report(o->req, ExecType::Cancelled, kT0 + 3));
    if (s == OrderState::Filled) oms.on_exec(fill(o->req, 800'000 + o->req.id, 100 - filled, 100, kT0 + 3));
    REQUIRE(o->state == s);
    return o;
  }
};

}  // namespace

TEST_CASE("lifecycle table: every report in every state") {
  using S = OrderState;
  using T = ExecType;
  using A = ApplyStatus;
  struct Row { S from; T type; S to; A status; };
  const Row table[] = {
      {S::PendingNew, T::Ack, S::Live, A::Applied},
      {S::PendingNew, T::Reject, S::Rejected, A::Applied},
      {S::PendingNew, T::Cancelled, S::Cancelled, A::Applied},
      {S::PendingNew, T::CancelReject, S::PendingNew, A::Duplicate},
      {S::Live, T::Ack, S::Live, A::Duplicate},
      {S::Live, T::Reject, S::Rejected, A::Applied},  // venues that acknowledge first and validate later
      {S::Live, T::Cancelled, S::Cancelled, A::Applied},
      {S::Live, T::CancelReject, S::Live, A::Duplicate},
      {S::PendingCancel, T::Ack, S::PendingCancel, A::Duplicate},
      {S::PendingCancel, T::Cancelled, S::Cancelled, A::Applied},
      {S::PendingCancel, T::CancelReject, S::Live, A::Applied},
      {S::Unknown, T::Ack, S::Live, A::Applied},
      {S::Unknown, T::Reject, S::Rejected, A::Applied},
      {S::Unknown, T::Cancelled, S::Cancelled, A::Applied},
      {S::Filled, T::Ack, S::Filled, A::Duplicate},
      {S::Filled, T::Cancelled, S::Filled, A::Duplicate},
      {S::Filled, T::CancelReject, S::Filled, A::Duplicate},
      {S::Cancelled, T::Ack, S::Cancelled, A::Duplicate},
      {S::Cancelled, T::Reject, S::Cancelled, A::Duplicate},
      {S::Cancelled, T::Cancelled, S::Cancelled, A::Duplicate},
      {S::Rejected, T::Ack, S::Rejected, A::Duplicate},
      {S::Rejected, T::Cancelled, S::Rejected, A::Duplicate},
  };
  for (const Row& row : table) {
    CAPTURE(to_string(row.from));
    CAPTURE(static_cast<int>(row.type));
    Fixture f;
    Order* o = f.in_state(row.from);
    const ApplyResult r = f.oms.on_exec(report(o->req, row.type, kT0 + 10));
    CHECK(to_string(o->state) == to_string(row.to));
    CHECK(r.status == row.status);
    CHECK(r.fill_qty == 0);
    CHECK(f.oms.open_count() == (is_open(row.to) ? 1 : 0));
    CHECK(f.oms.unknown_count() == (row.to == S::Unknown ? 1 : 0));
  }
}

TEST_CASE("partial fill counts in every state, completing fill always ends in Filled") {
  using S = OrderState;
  struct Row { S from; S after_partial; };
  for (const Row& row : {Row{S::PendingNew, S::Live}, Row{S::Live, S::Live}, Row{S::PendingCancel, S::PendingCancel}, Row{S::Unknown, S::Live},
                         Row{S::Cancelled, S::Cancelled}, Row{S::Rejected, S::Live}}) {
    CAPTURE(to_string(row.from));
    Fixture f;
    Order* o = f.in_state(row.from);
    ApplyResult r = f.oms.on_exec(fill(o->req, 1, 40, 40, kT0 + 10));
    CHECK(r.status == ApplyStatus::Applied);
    CHECK(r.fill_qty == 40);
    CHECK(to_string(o->state) == to_string(row.after_partial));
    r = f.oms.on_exec(fill(o->req, 2, 60, 100, kT0 + 11));
    CHECK(r.fill_qty == 60);
    CHECK(o->state == S::Filled);
    CHECK(f.oms.position(0) == 100);
    CHECK(f.oms.open_count() == 0);
  }
}

TEST_CASE("duplicate fill is counted once") {
  Fixture f;
  Order* o = f.in_state(OrderState::Live);
  CHECK(f.oms.on_exec(fill(o->req, 7, 30, 30, kT0 + 5)).fill_qty == 30);
  for (int i = 0; i < 3; ++i) {
    const ApplyResult r = f.oms.on_exec(fill(o->req, 7, 30, 30, kT0 + 6));
    CHECK(r.status == ApplyStatus::Duplicate);
    CHECK(r.fill_qty == 0);
  }
  CHECK(f.oms.position(0) == 30);
  CHECK(o->cum_qty == 30);
  CHECK(f.oms.stats().duplicates == 3);
}

TEST_CASE("fills arriving in reverse order, before the ack") {
  Fixture f;
  Order* o = f.place(Side::Sell);
  CHECK(f.oms.on_exec(fill(o->req, 3, 50, 100, kT0 + 5)).fill_qty == 50);
  CHECK(o->state == OrderState::Filled);  // the venue says nothing is left
  CHECK(o->fill_gap());                   // but 50 lots of reports are missing
  CHECK(f.oms.needs_account());
  CHECK(f.oms.on_exec(fill(o->req, 1, 20, 20, kT0 + 6)).fill_qty == 20);
  CHECK(f.oms.on_exec(fill(o->req, 2, 30, 50, kT0 + 7)).fill_qty == 30);
  CHECK_FALSE(o->fill_gap());
  CHECK_FALSE(f.oms.needs_account());
  CHECK(f.oms.on_exec(report(o->req, ExecType::Ack, kT0 + 8)).status == ApplyStatus::Duplicate);
  CHECK(f.oms.position(0) == -100);
  CHECK(o->avg_fill_px() == doctest::Approx(1200));
}

TEST_CASE("cancel/fill race: a fill reported after the cancel still counts") {
  Fixture f;
  Order* o = f.in_state(OrderState::PendingCancel);
  ExecReport c = report(o->req, ExecType::Cancelled, kT0 + 5);
  c.cum_qty = 25;  // reveals a fill we have not heard of yet
  f.oms.on_exec(c);
  CHECK(o->state == OrderState::Cancelled);
  CHECK(o->fill_gap());
  const ApplyResult r = f.oms.on_exec(fill(o->req, 1, 25, 25, kT0 + 6));
  CHECK(r.fill_qty == 25);
  CHECK(o->state == OrderState::Cancelled);
  CHECK_FALSE(o->fill_gap());
  CHECK(f.oms.position(0) == 25);
  CHECK(f.oms.stats().late_fills == 1);
}

TEST_CASE("IOC remainder: a fill with nothing left ends the order as Cancelled") {
  Fixture f;
  Order* o = f.in_state(OrderState::Live);
  ExecReport r = fill(o->req, 1, 40, 40, kT0 + 5);
  r.leaves_qty = 0;
  f.oms.on_exec(r);
  CHECK(o->state == OrderState::Cancelled);
  CHECK(f.oms.on_exec(report(o->req, ExecType::Cancelled, kT0 + 6)).status == ApplyStatus::Duplicate);
}

TEST_CASE("cancel answers: refused, and refused because the order is not known") {
  Fixture f;
  Order* o = f.in_state(OrderState::PendingCancel);
  f.oms.on_exec(report(o->req, ExecType::CancelReject, kT0 + 5, VenueReason::Other));
  CHECK(o->state == OrderState::Live);
  CHECK(o->cancel_rejects == 1);
  f.oms.mark_cancel_sent(*o, kT0 + 6);
  f.oms.on_exec(report(o->req, ExecType::CancelReject, kT0 + 7, VenueReason::UnknownOrder));
  CHECK(o->state == OrderState::Unknown);
  CHECK(f.oms.needs_account());

  Order* p = f.place();  // cancelled before it was acknowledged
  f.oms.mark_cancel_sent(*p, kT0 + 1);
  CHECK(p->state == OrderState::PendingCancel);
  f.oms.on_exec(report(p->req, ExecType::CancelReject, kT0 + 2, VenueReason::Other));
  CHECK(p->state == OrderState::PendingNew);
}

TEST_CASE("an unanswered cancel keeps an Unknown order Unknown") {
  Fixture f;
  Order* o = f.place();
  f.oms.mark_cancel_sent(*o, kT0 + 1);
  f.oms.mark_unknown(*o, kT0 + 2 * kSecond);
  f.oms.on_exec(report(o->req, ExecType::Ack, kT0 + 2 * kSecond + 1));
  CHECK(o->state == OrderState::Unknown);
  f.oms.on_exec(fill(o->req, 1, 10, 10, kT0 + 2 * kSecond + 2));
  CHECK(o->state == OrderState::Unknown);
  CHECK(f.oms.position(0) == 10);
}

TEST_CASE("contradictory fills are refused and force a reconciliation") {
  const auto broken = [](auto&& mutate) {
    Fixture f;
    Order* o = f.in_state(OrderState::Live);
    ExecReport r = fill(o->req, 1, 10, 10, kT0 + 5);
    mutate(r);
    const ApplyResult res = f.oms.on_exec(r);
    CHECK(res.status == ApplyStatus::Invalid);
    CHECK(res.fill_qty == 0);
    CHECK(f.oms.position(0) == 0);
    CHECK(f.oms.needs_account());
    AccountSnapshot s = snapshot(kT0 + 10);  // the venue agrees with us after all
    list_open(s, o->req);
    CHECK(f.oms.reconcile(s, kT0 + 20).applied);
    CHECK_FALSE(f.oms.needs_account());
  };
  SUBCASE("no exec id") { broken([](ExecReport& r) { r.exec_id = 0; }); }
  SUBCASE("zero quantity") { broken([](ExecReport& r) { r.last_qty = 0; }); }
  SUBCASE("wrong side") { broken([](ExecReport& r) { r.side = Side::Sell; }); }
  SUBCASE("wrong instrument") { broken([](ExecReport& r) { r.instr = 1; }); }
  SUBCASE("overfill") { broken([](ExecReport& r) { r.last_qty = 101; r.cum_qty = 100; }); }
}

TEST_CASE("unknown order ids are reported, not fatal") {
  Fixture f;
  const OrderRequest ghost = request(777);
  CHECK(f.oms.on_exec(report(ghost, ExecType::Ack, kT0)).status == ApplyStatus::UnknownOrder);
  CHECK_FALSE(f.oms.needs_account());
  CHECK(f.oms.on_exec(fill(ghost, 1, 10, 10, kT0)).status == ApplyStatus::UnknownOrder);
  CHECK(f.oms.needs_account());  // somebody traded on our account
  CHECK(f.oms.on_exec(report(request(0), ExecType::Ack, kT0)).status == ApplyStatus::UnknownOrder);
  CHECK(f.oms.stats().unknown_order == 3);
}

TEST_CASE("bounded exec-id memory: forgotten ids are still recognised by the cumulative count") {
  OmsConfig cfg;
  cfg.fill_memory = 4;
  OrderManager oms(kSpecs, 1, cfg);
  Order* o = oms.create(request(oms.next_id()), kT0);
  for (int i = 1; i <= 50; ++i) REQUIRE(oms.on_exec(fill(o->req, static_cast<std::uint64_t>(i), 2, 2 * i, kT0 + i)).fill_qty == 2);
  for (int i = 1; i <= 50; ++i) CHECK(oms.on_exec(fill(o->req, static_cast<std::uint64_t>(i), 2, 2 * i, kT0 + 100)).status == ApplyStatus::Duplicate);
  CHECK(oms.position(0) == 100);
}

TEST_CASE("slots: finished orders stay resolvable for the grace period, then are reused") {
  OmsConfig cfg;
  cfg.capacity = 3;
  cfg.terminal_grace = 10 * kSecond;
  OrderManager oms(kSpecs, 1, cfg);
  std::vector<OrderRequest> r;
  for (int i = 0; i < 3; ++i) {
    r.push_back(request(oms.next_id()));
    Order* o = oms.create(r.back(), kT0);
    REQUIRE(o);
    oms.on_exec(fill(r.back(), 1 + static_cast<std::uint64_t>(i), 100, 100, kT0 + i * kSecond));
  }
  CHECK(oms.create(request(oms.next_id()), kT0 + 9 * kSecond) == nullptr);  // do not send
  CHECK(oms.stats().pool_exhausted == 1);
  CHECK(oms.on_exec(fill(r[0], 1, 100, 100, kT0 + 9 * kSecond)).status == ApplyStatus::Duplicate);

  Order* fresh = oms.create(request(oms.next_id()), kT0 + 10 * kSecond);
  REQUIRE(fresh);
  CHECK(oms.find(r[0].id) == nullptr);
  CHECK(oms.find(r[1].id) != nullptr);
  CHECK(oms.on_exec(fill(r[0], 1, 100, 100, kT0 + 10 * kSecond)).status == ApplyStatus::Duplicate);  // id memory outlives the slot
  CHECK(oms.position(0) == 300);
  oms.housekeeping(kT0 + 60 * kSecond);
  CHECK(oms.find(r[1].id) == nullptr);
  CHECK(oms.find(r[2].id) == nullptr);
  CHECK(oms.find(fresh->req.id) == fresh);  // open orders are never recycled
}

TEST_CASE("create refuses malformed and duplicate requests; ids stay above everything seen") {
  Fixture f;
  CHECK(f.oms.create(request(0), kT0) == nullptr);
  CHECK(f.oms.create(request(5, Side::Buy, 0), kT0) == nullptr);
  CHECK(f.oms.create(request(5, Side::Buy, 1, 1, 2), kT0) == nullptr);  // no such instrument
  CHECK(f.oms.create(request(50), kT0) != nullptr);
  CHECK(f.oms.create(request(50), kT0) == nullptr);
  CHECK(f.oms.next_id() == 51);
  CHECK_THROWS_AS(OrderManager(kSpecs, 0), std::invalid_argument);
}

TEST_CASE("open orders are listed per instrument, oldest first") {
  OrderManager oms(kSpecs, 1);
  for (int i = 0; i < 6; ++i) oms.create(request(oms.next_id(), Side::Buy, 10, 100, static_cast<InstrId>(i % 2)), kT0 + i);
  std::vector<OrderId> seen;
  oms.for_each_open(0, [&](Order& o) { seen.push_back(o.req.id); if (o.req.id == 3) oms.mark_not_sent(o, kT0 + 10); });
  CHECK(seen == std::vector<OrderId>{1, 3, 5});
  seen.clear();
  oms.for_each_open(0, [&](Order& o) { seen.push_back(o.req.id); });
  CHECK(seen == std::vector<OrderId>{1, 5});
  CHECK(oms.open_count() == 5);
  CHECK(oms.open_count(1) == 3);
}

// --- Reconciliation ---------------------------------------------------------------------------------

TEST_CASE("unusable snapshots change nothing") {
  Fixture f;
  Order* o = f.in_state(OrderState::Unknown);
  AccountSnapshot s = snapshot(kT0 + 10 * kSecond);
  s.position[0] = 999;
  SUBCASE("incomplete") { s.complete = false; }
  SUBCASE("undated") { s.exch_ns = 0; }
  SUBCASE("older than one already used") {
    AccountSnapshot newer = snapshot(kT0 + 20 * kSecond);
    list_open(newer, o->req);
    CHECK(f.oms.reconcile(newer, kT0 + 21 * kSecond).applied);
    f.oms.mark_unknown(*o, kT0 + 22 * kSecond);
  }
  const ReconcileResult r = f.oms.reconcile(s, kT0 + 23 * kSecond);
  CHECK_FALSE(r.applied);
  CHECK_FALSE(r.position_mismatch);
  CHECK(r.n_items == 0);
  CHECK(o->state == OrderState::Unknown);
}

TEST_CASE("snapshot resolves Unknown orders: listed means live, absent means gone") {
  Fixture f;
  Order* listed = f.in_state(OrderState::Unknown);
  Order* absent = f.in_state(OrderState::Unknown);
  AccountSnapshot s = snapshot(kT0 + 5 * kSecond);
  list_open(s, listed->req);
  const ReconcileResult r = f.oms.reconcile(s, kT0 + 6 * kSecond);
  CHECK(r.applied);
  CHECK(listed->state == OrderState::Live);
  CHECK(absent->state == OrderState::Cancelled);
  CHECK(absent->inferred);
  CHECK(r.count(ReconcileAction::NowLive) == 1);
  CHECK(r.count(ReconcileAction::Gone) == 1);
  CHECK_FALSE(f.oms.needs_account());

  // "Gone" was a deduction. If it did trade, the late report still counts.
  CHECK(f.oms.on_exec(fill(absent->req, 1, 100, 100, kT0 + 4 * kSecond)).fill_qty == 100);
  CHECK(absent->state == OrderState::Filled);
}

TEST_CASE("an order that reaches the book only after the snapshot comes back to life") {
  Fixture f;
  Order* o = f.in_state(OrderState::Unknown);
  f.oms.reconcile(snapshot(kT0 + 5 * kSecond), kT0 + 6 * kSecond);
  REQUIRE(o->state == OrderState::Cancelled);
  SUBCASE("late ack") { f.oms.on_exec(report(o->req, ExecType::Ack, kT0 + 8 * kSecond)); }
  SUBCASE("partial fill") { f.oms.on_exec(fill(o->req, 1, 10, 10, kT0 + 8 * kSecond)); }
  CHECK(o->state == OrderState::Live);
  CHECK(f.oms.open_count() == 1);
  CHECK(f.oms.stats().revived == 1);
}

TEST_CASE("an order sent around or after the snapshot time is not missing") {
  Fixture f;
  const Nanos t = kT0 + 100 * kSecond;
  Order* old_order = f.place(Side::Buy, 100, t - 5 * kSecond);
  Order* just_before = f.place(Side::Buy, 100, t - 200 * kMilli);  // may still have been in flight
  Order* after = f.place(Side::Buy, 100, t + 50 * kMilli);
  for (Order* o : {old_order, just_before, after}) f.oms.on_exec(report(o->req, ExecType::Ack, t + 100 * kMilli));
  const ReconcileResult r = f.oms.reconcile(snapshot(t), t + 150 * kMilli);
  CHECK(r.count(ReconcileAction::Missing) == 1);
  CHECK(old_order->state == OrderState::Unknown);
  CHECK(just_before->state == OrderState::Live);
  CHECK(after->state == OrderState::Live);
}

TEST_CASE("a live order missing from one snapshot is doubted, from two it is gone") {
  Fixture f;
  Order* o = f.in_state(OrderState::Live);
  const Nanos t = kT0 + 10 * kSecond;
  CHECK(f.oms.reconcile(snapshot(t), t).count(ReconcileAction::Missing) == 1);
  CHECK(o->state == OrderState::Unknown);
  CHECK(f.oms.needs_account());
  CHECK(f.oms.reconcile(snapshot(t + 100 * kMilli), t).n_items == 0);  // too soon to tell more
  CHECK(o->state == OrderState::Unknown);
  SUBCASE("second snapshot") {
    CHECK(f.oms.reconcile(snapshot(t + 2 * kSecond), t).count(ReconcileAction::Gone) == 1);
    CHECK(o->state == OrderState::Cancelled);
  }
  SUBCASE("the final report was merely late") {
    f.oms.on_exec(fill(o->req, 1, 100, 100, t + 50 * kMilli));
    CHECK(o->state == OrderState::Filled);
    CHECK_FALSE(f.oms.needs_account());
  }
}

TEST_CASE("venue orders we do not know are adopted, or flagged when they cannot be") {
  OmsConfig cfg;
  cfg.capacity = 1;
  OrderManager oms(kSpecs, 100, cfg);
  AccountSnapshot s = snapshot(kT0);
  list_open(s, request(42, Side::Sell, 500, 1300), 200);
  list_open(s, request(43, Side::Sell, 500, 1301));
  const ReconcileResult r = oms.reconcile(s, kT0);
  CHECK(r.count(ReconcileAction::Adopted) == 1);
  CHECK(r.count(ReconcileAction::NotAdopted) == 1);
  Order* o = oms.find(42);
  REQUIRE(o);
  CHECK(o->adopted);
  CHECK(o->state == OrderState::Live);
  CHECK(o->leaves() == 300);
  CHECK(o->req.strategy == kUnattributed);
  // A replayed fill from before the adoption is in the baseline; a new one is not.
  CHECK(oms.on_exec(fill(o->req, 1, 200, 200, kT0 + 1)).status == ApplyStatus::Duplicate);
  CHECK(oms.on_exec(fill(o->req, 2, 300, 500, kT0 + 2)).fill_qty == 300);
  CHECK(oms.position(0) == -300);
}

TEST_CASE("an order we wrote off is revived only if the venue lists it clearly afterwards") {
  Fixture f;
  Order* o = f.in_state(OrderState::Cancelled);  // at about kT0
  AccountSnapshot stale = snapshot(kT0 + 1);      // taken around the cancel
  list_open(stale, o->req);
  CHECK(f.oms.reconcile(stale, kT0 + 2).n_items == 0);
  CHECK(o->state == OrderState::Cancelled);
  AccountSnapshot later = snapshot(kT0 + 5 * kSecond);
  list_open(later, o->req);
  CHECK(f.oms.reconcile(later, kT0 + 6 * kSecond).count(ReconcileAction::Revived) == 1);
  CHECK(o->state == OrderState::Live);
}

TEST_CASE("position difference: later fills are excluded, reports in flight are not an alarm, losses are") {
  Fixture f;
  Order* o = f.in_state(OrderState::Live);
  const Nanos t = kT0 + 10 * kSecond;
  f.oms.on_exec(fill(o->req, 1, 10, 10, t - kSecond));
  f.oms.on_exec(fill(o->req, 2, 20, 30, t + kSecond));  // executed after the snapshot
  AccountSnapshot s = snapshot(t);
  list_open(s, o->req, 10);
  s.position[0] = 10;
  ReconcileResult r = f.oms.reconcile(s, t + kSecond);
  CHECK_FALSE(r.position_mismatch);
  CHECK(r.count(ReconcileAction::FillGap) == 0);

  // Now the venue has seen 5 more than we have.
  s = snapshot(t + 5 * kSecond);
  list_open(s, o->req, 35);
  s.position[0] = 35;
  r = f.oms.reconcile(s, t + 5 * kSecond);
  CHECK(r.position_mismatch);
  CHECK(r.position_diff[0] == 5);
  CHECK_FALSE(r.mismatch_confirmed);
  CHECK(r.count(ReconcileAction::FillGap) == 1);
  CHECK(f.oms.needs_account());
  CHECK(f.oms.position(0) == 30);  // never edited to make the difference vanish

  SUBCASE("the report arrives") {
    CHECK(f.oms.on_exec(fill(o->req, 3, 5, 35, t + 4 * kSecond)).fill_qty == 5);
    s.exch_ns += 2 * kSecond;
    r = f.oms.reconcile(s, t + 7 * kSecond);
    CHECK_FALSE(r.position_mismatch);
    CHECK_FALSE(f.oms.needs_account());
  }
  SUBCASE("it does not") {
    s.exch_ns += 2 * kSecond;
    r = f.oms.reconcile(s, t + 7 * kSecond);
    CHECK(r.mismatch_confirmed);
    f.oms.set_position(0, 35);  // operator decision
    s.exch_ns += kSecond;
    CHECK_FALSE(f.oms.reconcile(s, t + 8 * kSecond).position_mismatch);
  }
}

// --- Randomised tests -------------------------------------------------------------------------------

TEST_CASE("FlatIndex behaves like a hash map at full load") {
  std::mt19937_64 rng(1);
  detail::FlatIndex idx(64);
  std::unordered_map<std::uint64_t, std::uint32_t> ref;
  std::vector<std::uint64_t> universe;
  for (int i = 0; i < 200; ++i) universe.push_back(i < 100 ? static_cast<std::uint64_t>(i + 1) : (rng() | 1));
  for (int step = 0; step < 200'000; ++step) {
    const std::uint64_t k = universe[rng() % universe.size()];
    const auto it = ref.find(k);
    REQUIRE(idx.find(k) == (it == ref.end() ? detail::FlatIndex::kNone : it->second));
    if (it != ref.end()) { if (rng() % 2) { idx.erase(k); ref.erase(it); } }
    else if (ref.size() < 64) { const auto v = static_cast<std::uint32_t>(rng() % 1000); idx.insert(k, v); ref[k] = v; }
    else idx.erase(k);  // absent: must be harmless
  }
}

TEST_CASE("fuzz: shuffled and duplicated reports always give the sum of unique fills") {
  for (std::uint64_t seed = 1; seed <= 60; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 rng(seed);
    const auto uniform = [&](std::int64_t lo, std::int64_t hi) { return std::uniform_int_distribution<std::int64_t>(lo, hi)(rng); };
    OrderManager oms(kSpecs, 1);
    Ledger ledger(kSpecs);
    struct Truth { Lots filled = 0; bool complete = false; bool rejected = false; };
    std::map<OrderId, Truth> truth;
    std::array<Lots, 2> position{};
    std::vector<std::pair<double, ExecReport>> stream;  // sort key, report
    std::uint64_t exec_id = 1;

    for (int n = 0; n < 200; ++n) {
      const OrderRequest r = request(oms.next_id(), uniform(0, 1) ? Side::Buy : Side::Sell, uniform(1, 1000), static_cast<Ticks>(uniform(1000, 1400)),
                                     static_cast<InstrId>(uniform(0, 1)), static_cast<StrategyId>(uniform(0, 3)));
      REQUIRE(oms.create(r, kT0 + n));
      Truth t;
      std::vector<ExecReport> seq;
      Nanos at = kT0 + n * kMilli;
      if (uniform(0, 9) == 0) {
        t.rejected = true;
        seq.push_back(report(r, ExecType::Reject, at));
      } else {
        seq.push_back(report(r, ExecType::Ack, at));
        const bool to_the_end = uniform(0, 1);
        while (t.filled < r.qty && (to_the_end || uniform(0, 3))) {
          const Lots q = uniform(1, r.qty - t.filled);
          t.filled += q;
          seq.push_back(fill(r, exec_id++, q, t.filled, ++at, 0.001 * static_cast<double>(q)));
        }
        t.complete = t.filled == r.qty;
        if (!t.complete) {
          seq.push_back(report(r, ExecType::Cancelled, ++at));
          seq.back().cum_qty = t.filled;
        }
      }
      position[r.instr] += sign(r.side) * t.filled;
      truth[r.id] = t;
      for (std::size_t i = 0; i < seq.size(); ++i) {
        // Displacement of several orders' worth of reports; every third report is delivered 2-3 times.
        const double key = static_cast<double>(n) + 0.01 * static_cast<double>(i);
        for (std::int64_t copies = uniform(0, 2) ? 1 : uniform(2, 3); copies > 0; --copies)
          stream.emplace_back(key + std::uniform_real_distribution<>(0, 8)(rng), seq[i]);
      }
    }
    std::sort(stream.begin(), stream.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    Lots applied = 0;
    for (const auto& [key, r] : stream) {
      const ApplyResult res = oms.on_exec(r);
      REQUIRE((res.status == ApplyStatus::Applied || res.status == ApplyStatus::Duplicate));
      ledger.on_exec(r, res);
      applied += res.fill_qty;
    }
    Lots expected = 0;
    for (const auto& [id, t] : truth) {
      const Order* o = oms.find(id);
      REQUIRE(o);
      CHECK(o->cum_qty == t.filled);
      CHECK_FALSE(o->fill_gap());
      CHECK(to_string(o->state) == to_string(t.rejected ? OrderState::Rejected : t.complete ? OrderState::Filled : OrderState::Cancelled));
      expected += t.filled;
    }
    CHECK(applied == expected);
    for (InstrId i = 0; i < 2; ++i) {
      CHECK(oms.position(i) == position[i]);
      CHECK(ledger.position(i) == position[i]);
    }
    CHECK(oms.open_count() == 0);
    CHECK_FALSE(oms.needs_account());
    CHECK(ledger.attribution_is_exact());
  }
}

// --- Ledger -----------------------------------------------------------------------------------------

namespace {
struct Book {
  OrderManager oms{kSpecs, 1};
  Ledger ledger{kSpecs};
  std::uint64_t exec = 1;
  void trade(Side side, Lots qty, Ticks px, double fee = 0, StrategyId strategy = 0, InstrId instr = 0) {
    const OrderRequest r = request(oms.next_id(), side, qty, px, instr, strategy);
    oms.create(r, kT0);
    const ExecReport e = fill(r, exec++, qty, qty, kT0, fee);
    ledger.on_exec(e, oms.on_exec(e));
  }
  Pnl net(double mark) const { return ledger.net(0).pnl(mark); }
};
constexpr double kUnit = 0.0001;  // ADA tick * lot
}  // namespace

TEST_CASE("ledger: average cost, partial close, flip") {
  Book b;
  b.trade(Side::Buy, 100, 1000);
  b.trade(Side::Buy, 300, 1200);
  CHECK(b.ledger.net(0).avg_px() == doctest::Approx(1150));
  CHECK(b.net(1150).net() == doctest::Approx(0));
  b.trade(Side::Sell, 200, 1250);  // realises 200 * 100 ticks, average unchanged
  CHECK(b.ledger.net(0).avg_px() == doctest::Approx(1150));
  CHECK(b.net(1250).realized == doctest::Approx(20'000 * kUnit));
  CHECK(b.net(1250).unrealized == doctest::Approx(20'000 * kUnit));
  b.trade(Side::Sell, 500, 1100);  // closes 200 at -50, opens short 300 at 1100
  CHECK(b.ledger.position(0) == -300);
  CHECK(b.ledger.net(0).avg_px() == doctest::Approx(1100));
  CHECK(b.net(1100).realized == doctest::Approx(10'000 * kUnit));
  CHECK(b.net(1000).unrealized == doctest::Approx(30'000 * kUnit));  // shorts gain when it falls
  b.trade(Side::Buy, 300, 1000);
  CHECK(b.net(12345).realized == doctest::Approx(40'000 * kUnit));
  CHECK(b.net(12345).unrealized == 0);
  CHECK(b.ledger.net(0).avg_px() == 0);
}

TEST_CASE("ledger: round trips are net of costs and independent of slicing") {
  Book b;
  CHECK_FALSE(b.ledger.portfolio_trips().win_rate().has_value());
  b.trade(Side::Buy, 1000, 1000, 0.01);
  b.trade(Side::Sell, 400, 1001, 0.01);
  b.trade(Side::Sell, 600, 1001, 0.01);  // +1000 tick-lots = 0.1, costs 0.03: win of 0.07
  b.trade(Side::Sell, 1000, 1000, 0.06);
  b.trade(Side::Buy, 2000, 999, 0.12);   // +0.1 - 0.06 - half of 0.12 = loss of 0.02; the rest opens a long
  TripStats t = b.ledger.portfolio_trips();
  CHECK(t.trips == 2);
  CHECK(t.wins == 1);
  CHECK(t.losses == 1);
  CHECK(t.gross_profit == doctest::Approx(0.07));
  CHECK(t.gross_loss == doctest::Approx(0.02));
  CHECK(*t.win_rate() == doctest::Approx(0.5));
  CHECK(*t.profit_factor() == doctest::Approx(3.5));
  b.ledger.on_funding(0, 0.01, 1000);    // 1000 lots * 0.1 * 1% = 1.0 paid by the long
  b.trade(Side::Sell, 1000, 1005, 0.0);  // +0.6 - 0.06 - 1.0
  t = b.ledger.portfolio_trips();
  CHECK(t.losses == 2);
  CHECK(t.gross_loss == doctest::Approx(0.02 + 0.46));
  CHECK(b.net(0).fees == doctest::Approx(0.21));
  CHECK(b.net(0).funding == doctest::Approx(1.0));
}

TEST_CASE("ledger: opposing strategies split differently but add up") {
  Book b;
  b.trade(Side::Buy, 500, 1000, 0, 1);
  b.trade(Side::Sell, 500, 1010, 0, 2);
  const std::vector<double> marks = {1020, 1};
  CHECK(b.ledger.position(0) == 0);
  CHECK(b.ledger.portfolio_pnl(marks).realized == doctest::Approx(5'000 * kUnit));
  CHECK(b.ledger.strategy_pnl(1, marks).unrealized == doctest::Approx(10'000 * kUnit));
  CHECK(b.ledger.strategy_pnl(2, marks).unrealized == doctest::Approx(-5'000 * kUnit));
  CHECK(b.ledger.strategy_pnl(1, marks).net() + b.ledger.strategy_pnl(2, marks).net() == doctest::Approx(b.ledger.portfolio_pnl(marks).net()));
  b.ledger.on_funding(0, 0.001, 1000);  // one pays, the other receives, the account pays nothing
  CHECK(b.ledger.strategy_pnl(1, marks).funding == doctest::Approx(0.05));
  CHECK(b.ledger.strategy_pnl(2, marks).funding == doctest::Approx(-0.05));
  CHECK(b.ledger.portfolio_pnl(marks).funding == 0);
  CHECK(b.ledger.attribution_is_exact());
}

TEST_CASE("ledger: adjustments carry no PnL at their price, missing marks do not pass as numbers") {
  Book b;
  const double nan = std::numeric_limits<double>::quiet_NaN();
  CHECK(b.net(nan).net() == 0);  // flat: no mark needed
  b.ledger.adjust(0, kUnattributed, -700, 1234);
  CHECK(b.net(1234).net() == doctest::Approx(0));
  CHECK(b.ledger.net(0).fills() == 0);
  CHECK(b.ledger.owned(kUnattributed, 0).position() == -700);
  CHECK(std::isnan(b.net(nan).net()));
  CHECK(b.ledger.gross_exposure(std::vector<double>{1000, nan}) == doctest::Approx(70));
  CHECK(b.ledger.net_exposure(std::vector<double>{1000, nan}) == doctest::Approx(-70));
  CHECK_FALSE(b.ledger.on_funding(0, 0.001, nan));  // cannot be booked, must not poison the integers
  CHECK(b.ledger.on_funding(1, 0.001, nan));        // flat: nothing to book
  CHECK(b.net(1234).funding == 0);
}

TEST_CASE("property: ledger equals plain cash accounting, strategies add up exactly") {
  for (std::uint64_t seed = 1; seed <= 40; ++seed) {
    CAPTURE(seed);
    std::mt19937_64 rng(seed);
    const auto uniform = [&](std::int64_t lo, std::int64_t hi) { return std::uniform_int_distribution<std::int64_t>(lo, hi)(rng); };
    Book b;
    struct Cash { double money = 0; double units = 0; };  // reference: what a bank statement would show
    std::array<std::array<Cash, 2>, 4> owned{};
    std::array<double, 2> px = {1200, 900'000};
    for (int step = 0; step < 3000; ++step) {
      const auto i = static_cast<InstrId>(uniform(0, 1));
      const auto s = static_cast<StrategyId>(uniform(0, 3));
      px[i] = std::max(100.0, px[i] + static_cast<double>(uniform(-3, 3)));
      const double price = px[i] * kSpecs[i].tick_size;
      if (uniform(0, 99) == 0) {
        const double rate = static_cast<double>(uniform(-50, 50)) * 1e-6;
        b.ledger.on_funding(i, rate, px[i]);
        for (auto& o : owned) o[i].money -= o[i].units * price * rate;
        continue;
      }
      const Side side = uniform(0, 1) ? Side::Buy : Side::Sell;
      // Often exactly flatten or flip this strategy, where average-cost bookkeeping tends to break.
      const Lots held = b.ledger.owned(s, i).position();
      Lots qty = uniform(1, 5000);
      if (held != 0 && sign(side) != (held > 0 ? 1 : -1) && uniform(0, 2) == 0) qty = std::llabs(held) * uniform(1, 2);
      const double fee = static_cast<double>(uniform(-2, 6)) * 1e-4 * static_cast<double>(qty) * kSpecs[i].lot_size * price;
      b.trade(side, qty, static_cast<Ticks>(px[i]), fee, s, i);
      owned[s][i].units += sign(side) * static_cast<double>(qty) * kSpecs[i].lot_size;
      owned[s][i].money -= sign(side) * static_cast<double>(qty) * kSpecs[i].lot_size * price + fee;

      REQUIRE(b.ledger.attribution_is_exact());
      if (step % 50) continue;
      const std::vector<double> marks = {px[0] + 0.5, px[1] - 0.5};
      double total = 0, turnover = 1;
      for (std::size_t k = 0; k < 2; ++k) turnover += b.ledger.net(static_cast<InstrId>(k)).turnover();
      for (StrategyId k = 0; k < 4; ++k) {
        double ref = 0;
        for (std::size_t j = 0; j < 2; ++j) ref += owned[k][j].money + owned[k][j].units * marks[j] * kSpecs[j].tick_size;
        total += ref;
        CHECK(std::abs(b.ledger.strategy_pnl(k, marks).net() - ref) < 1e-9 * turnover);
      }
      CHECK(std::abs(b.ledger.portfolio_pnl(marks).net() - total) < 1e-9 * turnover);
    }
    CHECK(b.ledger.portfolio_fills() == b.ledger.strategy_fills(0) + b.ledger.strategy_fills(1) + b.ledger.strategy_fills(2) + b.ledger.strategy_fills(3));
  }
}

TEST_CASE("configuration is read and validated") {
  const Config c = Config::parse("[oms]\ncapacity = 16\nfill_memory = 32\nterminal_grace_ms = 500\nsnapshot_margin_ms = 250\nmismatch_confirm_ms = 0\n");
  const OmsConfig o = OmsConfig::from_config(c);
  c.check_all_used();
  CHECK(o.capacity == 16);
  CHECK(o.fill_memory == 32);
  CHECK(o.terminal_grace == 500 * kMilli);
  CHECK(o.snapshot_margin == 250 * kMilli);
  CHECK(o.mismatch_confirm == 0);
  CHECK_THROWS(OmsConfig::from_config(Config::parse("[oms]\ncapacity = 0\n")));
  CHECK_THROWS(OmsConfig::from_config(Config::parse("[oms]\nsnapshot_margin_ms = -1\n")));
}

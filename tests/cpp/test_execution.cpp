// Execution engine: order placement rules, throttles, faults, and a randomised run against an
// unreliable simulated venue that checks the safety invariants after every event.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <unistd.h>

#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <new>
#include <random>
#include <set>
#include <vector>

#include "hft/exec/execution_engine.hpp"
#include "hft/exec/ledger.hpp"

// Counts heap allocations so that a test can prove that the reconcile path makes none.
static std::size_t g_allocations = 0;
// noinline: otherwise GCC pairs the inlined malloc/free with the "other" operator and warns.
[[gnu::noinline]] void* operator new(std::size_t n) {
  ++g_allocations;
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace hft;

namespace {

const std::vector<InstrumentSpec> kSpecs = {InstrumentSpec::make("ADAUSDT", 0.0001, 1), InstrumentSpec::make("DOGEUSDT", 0.00001, 1)};
constexpr Nanos kT0 = 1'000 * kSecond;
constexpr Ticks kBid = 1200, kAsk = 1201;

L2Book make_book(Ticks bid = kBid, Ticks ask = kAsk, std::uint32_t qty = 10'000, int depth = 5) {
  static std::uint64_t seq = 0;
  MdMsg m{};
  m.h.type = MsgType::Snapshot;
  m.h.seq = ++seq;
  m.h.n_bids = m.h.n_asks = static_cast<std::uint16_t>(depth);
  for (int i = 0; i < depth; ++i) { m.levels[i] = {bid - i, qty}; m.levels[depth + i] = {ask + i, qty}; }
  L2Book b;
  REQUIRE(b.apply(m) == BookStatus::Ok);
  return b;
}
Intent want(Ticks bid, Lots bid_qty, Ticks ask = 0, Lots ask_qty = 0, Tif tif = Tif::PostOnly) {
  Intent i;
  i[Side::Buy] = {bid, bid_qty, tif, 1, 1.0, 1.0};
  i[Side::Sell] = {ask, ask_qty, tif, 2, 1.0, 1.0};
  return i;
}

struct FakeRisk final : IRiskGate {
  RiskReject answer = RiskReject::None;
  std::set<OrderId> reserved;
  int checks = 0, releases = 0;
  RiskReject check_and_reserve(const OrderRequest& o, Nanos) override {
    ++checks;
    if (answer == RiskReject::None) reserved.insert(o.id);
    return answer;
  }
  void release(OrderId id) override { ++releases; CHECK(reserved.erase(id) == 1); }
};
struct FakeGateway final : IOrderGateway {
  FakeRisk* risk = nullptr;
  bool up = true, accept = true, accept_cancel_all = true;
  std::vector<OrderRequest> sent;
  std::vector<OrderId> cancelled;
  int cancel_alls = 0, account_requests = 0;
  bool send(const OrderRequest& o, Nanos) override {
    CHECK(risk->reserved.count(o.id) == 1);  // no order without an approval in force
    if (accept) sent.push_back(o);
    return accept;
  }
  bool cancel(OrderId id, InstrId, Nanos) override { if (accept) cancelled.push_back(id); return accept; }
  bool cancel_all(Nanos) override { cancel_alls += accept_cancel_all; return accept_cancel_all; }
  bool request_account(Nanos) override { ++account_requests; return true; }
  bool connected() const override { return up; }
};

struct Fixture {
  ExecConfig cfg;
  OrderManager oms{kSpecs, 1};
  FakeRisk risk;
  FakeGateway gw;
  std::unique_ptr<ExecutionEngine> exec;
  Nanos now = kT0;
  std::uint64_t exec_id = 1;
  L2Book book = make_book();

  explicit Fixture(const ExecConfig& c = {}) : cfg(c) {
    gw.risk = &risk;
    exec = std::make_unique<ExecutionEngine>(cfg, kSpecs, oms, risk, gw);
  }
  const ExecCounters& n() const { return exec->counters(); }
  void step(const Intent& i, Nanos dt = kMilli) { now += dt; exec->reconcile(0, i, book, now, now - 5); }
  void timer(Nanos dt = 10 * kMilli) { now += dt; exec->on_timer(now); }
  ExecReport report(OrderId id, ExecType t, VenueReason why = VenueReason::None) {
    const Order* o = oms.find(id);
    REQUIRE(o);
    ExecReport r;
    r.id = id; r.instr = o->req.instr; r.side = o->req.side; r.type = t; r.reason = why;
    r.exch_ns = r.recv_ns = now;
    return r;
  }
  void venue(OrderId id, ExecType t, VenueReason why = VenueReason::None) { oms.on_exec(report(id, t, why)); }
  void fill(OrderId id, Lots qty) {
    ExecReport r = report(id, ExecType::Fill);
    const Order* o = oms.find(id);
    r.exec_id = exec_id++; r.last_px = o->req.px; r.last_qty = qty; r.cum_qty = o->cum_qty + qty; r.leaves_qty = o->req.qty - r.cum_qty;
    REQUIRE(oms.on_exec(r).fill_qty == qty);
  }
  AccountSnapshot snapshot() const { AccountSnapshot s; s.exch_ns = s.recv_ns = now; s.complete = true; s.position[0] = oms.position(0); return s; }
  OrderId last() const { return gw.sent.back().id; }
};

}  // namespace

TEST_CASE("places both sides with the intent's parameters, after risk approval") {
  Fixture f;
  f.step(want(kBid, 1000, kAsk, 2000));
  REQUIRE(f.gw.sent.size() == 2);
  const OrderRequest& b = f.gw.sent[0];
  CHECK(b.side == Side::Buy);
  CHECK(b.px == kBid);
  CHECK(b.qty == 1000);
  CHECK(b.tif == Tif::PostOnly);
  CHECK(b.strategy == 1);
  CHECK(b.decision_ns == f.now - 5);
  CHECK(f.gw.sent[1].side == Side::Sell);
  CHECK(f.gw.sent[1].strategy == 2);
  CHECK(f.gw.sent[1].id > b.id);
  CHECK(f.oms.find(b.id)->state == OrderState::PendingNew);
  CHECK(f.n().orders_sent == 2);
}

TEST_CASE("a resting order at the wanted price is left alone") {
  Fixture f;
  f.step(want(kBid, 1000));
  for (int i = 0; i < 5; ++i) f.step(want(kBid, 1000));  // also while unacknowledged
  f.venue(f.last(), ExecType::Ack);
  for (int i = 0; i < 100; ++i) f.step(want(kBid, 1000 + i), 100 * kMilli);
  CHECK(f.gw.sent.size() == 1);
  CHECK(f.gw.cancelled.empty());
  CHECK(f.n().kept == 105);
}

TEST_CASE("price change: cancel, wait for the confirmation, then place") {
  Fixture f;
  f.step(want(kBid, 1000));
  const OrderId first = f.last();
  f.step(want(kBid - 1, 1000));
  CHECK(f.gw.cancelled.empty());  // not acknowledged yet, the cancel could overtake the order
  f.venue(first, ExecType::Ack);
  f.step(want(kBid - 1, 1000), kSecond);
  CHECK(f.gw.cancelled == std::vector<OrderId>{first});
  for (int i = 0; i < 10; ++i) f.step(want(kBid - 1, 1000), 50 * kMilli);
  CHECK(f.gw.sent.size() == 1);
  CHECK(f.gw.cancelled.size() == 1);  // no repeated cancels either
  f.venue(first, ExecType::Cancelled);
  f.step(want(kBid - 1, 1000));
  REQUIRE(f.gw.sent.size() == 2);
  CHECK(f.gw.sent[1].px == kBid - 1);
}

TEST_CASE("without cancel_before_replace: overlapping orders, but never more than two") {
  ExecConfig c;
  c.cancel_before_replace = false;
  c.cancel_unacked = true;
  Fixture f(c);
  f.step(want(kBid, 1000));
  f.step(want(kBid - 1, 1000), 100 * kMilli);
  CHECK(f.gw.cancelled.size() == 1);
  CHECK(f.gw.sent.size() == 2);
  for (int i = 2; i < 10; ++i) f.step(want(kBid - i, 1000), 100 * kMilli);
  CHECK(f.gw.sent.size() == 2);
  CHECK(f.oms.open_count() == 2);
}

TEST_CASE("size: replaced only when too little remains or too much is exposed") {
  Fixture f;
  f.step(want(kBid, 1000));
  f.venue(f.last(), ExecType::Ack);
  f.fill(f.last(), 500);
  f.step(want(kBid, 1000));
  CHECK(f.gw.cancelled.empty());  // exactly half remains
  f.fill(f.last(), 1);
  f.step(want(kBid, 1000));
  CHECK(f.gw.cancelled.size() == 1);

  Fixture g;
  g.step(want(kBid, 1000));
  g.venue(g.last(), ExecType::Ack);
  g.step(want(kBid, 667));
  CHECK(g.gw.cancelled.empty());
  g.step(want(kBid, 600));  // 1000 > 1.5 * 600
  CHECK(g.gw.cancelled.size() == 1);
}

TEST_CASE("never trades with itself") {
  SUBCASE("an aggressive order waits for the own resting order in its way") {
    Fixture f;
    f.step(want(0, 0, kAsk, 1000));
    const OrderId ask = f.last();
    f.venue(ask, ExecType::Ack);
    const Intent buy = want(kAsk, 1000, 0, 0, Tif::Ioc);
    f.step(buy, kSecond);
    CHECK(f.gw.sent.size() == 1);
    CHECK(f.gw.cancelled == std::vector<OrderId>{ask});
    CHECK(f.n().self_cross == 1);
    f.venue(ask, ExecType::Cancelled);
    f.step(buy);
    CHECK(f.gw.sent.size() == 2);
  }
  SUBCASE("an Unknown opposite order still blocks") {
    Fixture f;
    f.step(want(0, 0, kAsk, 1000));
    f.oms.mark_unknown(*f.oms.find(f.last()), f.now);
    f.step(want(kAsk, 1000, 0, 0, Tif::Ioc), kSecond);
    CHECK(f.gw.sent.size() == 1);
  }
  SUBCASE("contradictory intent: the better side wins, a tie trades nothing") {
    Fixture f;
    f.book = make_book(1190, 1210);
    Intent i = want(1205, 1000, 1200, 1000);
    f.step(i);
    CHECK(f.gw.sent.empty());
    i[Side::Sell].edge_bps = 2.0;
    f.step(i);
    REQUIRE(f.gw.sent.size() == 1);
    CHECK(f.gw.sent[0].side == Side::Sell);
    CHECK(f.n().bad_intent == 2);
  }
}

TEST_CASE("re-quote interval delays new orders, never cancels") {
  ExecConfig c;
  c.min_requote = 500 * kMilli;
  Fixture f(c);
  f.step(want(kBid, 1000));
  f.venue(f.last(), ExecType::Ack);
  f.step(want(kBid - 1, 1000));
  CHECK(f.gw.cancelled.size() == 1);
  f.venue(f.last(), ExecType::Cancelled);
  f.step(want(kBid - 1, 1000), 100 * kMilli);
  CHECK(f.gw.sent.size() == 1);
  CHECK(f.n().interval == 1);
  f.step(want(kBid - 1, 1000), 400 * kMilli);
  CHECK(f.gw.sent.size() == 2);
}

TEST_CASE("IOC: one outstanding per side, then a cool-down") {
  Fixture f;
  const Intent buy = want(kAsk, 1000, 0, 0, Tif::Ioc);
  f.step(buy);
  for (int i = 0; i < 5; ++i) f.step(buy, 100 * kMilli);
  CHECK(f.gw.sent.size() == 1);
  CHECK(f.gw.cancelled.empty());
  f.fill(f.last(), 1000);
  f.step(buy);
  CHECK(f.gw.sent.size() == 2);  // the cool-down (250 ms) has passed meanwhile
  f.fill(f.last(), 1000);
  f.step(buy, 100 * kMilli);
  CHECK(f.gw.sent.size() == 2);
  f.step(buy, 150 * kMilli);
  CHECK(f.gw.sent.size() == 3);
  CHECK(f.n().aggressive_sent == 3);
}

TEST_CASE("an IOC that does not end is questioned, then cancelled if the venue confirms it") {
  Fixture f;
  f.step(want(kAsk, 1000, 0, 0, Tif::Ioc));
  const OrderId id = f.last();
  f.venue(id, ExecType::Ack);
  f.timer(3 * kSecond);
  CHECK(f.oms.find(id)->state == OrderState::Unknown);
  CHECK(f.gw.account_requests == 1);
  AccountSnapshot s = f.snapshot();
  s.open[s.n_open++] = {id, 0, Side::Buy, kAsk, 1000, 0};
  f.oms.reconcile(s, f.now);
  f.timer();
  CHECK(f.oms.find(id)->state == OrderState::Live);
  f.step(Intent{});
  CHECK(f.gw.cancelled == std::vector<OrderId>{id});
}

TEST_CASE("orders that cannot work are not sent") {
  Fixture f;
  f.step(want(kAsk, 1000, kBid, 1000));  // both post-only through the touch
  CHECK(f.n().would_cross == 2);
  f.step(want(kAsk - 1, 1000, 0, 0, Tif::Ioc));
  CHECK(f.n().not_marketable == 1);
  f.step(want(kBid, 41));  // 41 * 0.12 = 4.92 USDT
  CHECK(f.n().below_min_notional == 1);
  f.step(want(0, 1000, -5, 1000, Tif::Gtc));
  CHECK(f.n().bad_intent == 2);
  CHECK(f.gw.sent.empty());
  CHECK(f.risk.checks == 0);
  f.step(want(kBid, 42));
  CHECK(f.gw.sent.size() == 1);
}

TEST_CASE("invalid book or empty intent withdraws resting orders") {
  for (const bool invalid : {true, false}) {
    Fixture f;
    f.step(want(kBid, 1000, kAsk, 1000));
    for (const auto& o : f.gw.sent) f.venue(o.id, ExecType::Ack);
    if (invalid) f.book.invalidate();
    f.step(invalid ? want(kBid, 1000, kAsk, 1000) : Intent{});
    CHECK(f.gw.cancelled.size() == 2);
  }
}

TEST_CASE("rate limit: cancels may use the budget that new orders may not") {
  ExecConfig c;
  c.max_msgs_per_sec = 1;
  c.burst = 5;
  c.cancel_reserve = 2;
  c.min_requote = 0;
  Fixture f(c);
  for (int i = 0; i < 6; ++i) {  // 3 orders fit, then the reserve starts
    f.step(want(kBid, 1000), 1);
    if (f.oms.open_count()) f.fill(f.last(), 1000);
  }
  CHECK(f.gw.sent.size() == 3);
  CHECK(f.n().rate_limited == 3);
  f.step(want(kBid, 1000), kSecond);  // one token flows back
  CHECK(f.gw.sent.size() == 4);
  f.venue(f.last(), ExecType::Ack);
  f.step(Intent{}, 1);
  CHECK(f.gw.cancelled.size() == 1);  // from the reserve
  f.step(want(kBid, 1000), 1);
  CHECK(f.gw.sent.size() == 4);
}

TEST_CASE("token bucket: no window of any length exceeds burst + rate * t") {
  std::mt19937_64 rng(3);
  TokenBucket b(20, 7);
  std::vector<Nanos> taken;
  Nanos now = kT0;
  for (int i = 0; i < 20'000; ++i) {
    now += static_cast<Nanos>(rng() % (rng() % 20 ? 10 * kMilli : 2 * kSecond));
    if (b.available(now, 0)) { b.take(); taken.push_back(now); }
  }
  REQUIRE(taken.size() > 1000);
  for (std::size_t i = 0; i < taken.size(); ++i)
    for (std::size_t j = i + 1; j < std::min(taken.size(), i + 60); ++j)
      REQUIRE(static_cast<double>(j - i + 1) <= 7.0 + 20.0 * static_cast<double>(taken[j] - taken[i]) * 1e-9 + 1e-6);
}

TEST_CASE("back-off grows with consecutive venue rejects and clears on success") {
  ExecConfig c;
  c.max_msgs_per_sec = 1000;
  c.burst = 1000;
  c.min_requote = 0;
  c.reject_backoff = 100 * kMilli;
  c.backoff_max = 500 * kMilli;
  Fixture f(c);
  const auto pause_after_reject = [&](VenueReason why) {
    const std::size_t before = f.gw.sent.size();
    f.venue(f.last(), ExecType::Reject, why);
    const Nanos start = f.now;
    while (f.gw.sent.size() == before) f.step(want(kBid, 1000));
    return (f.now - start) / kMilli;
  };
  f.step(want(kBid, 1000));
  CHECK(pause_after_reject(VenueReason::Other) == 100);
  CHECK(pause_after_reject(VenueReason::Other) == 200);
  CHECK(pause_after_reject(VenueReason::Other) == 400);
  CHECK(pause_after_reject(VenueReason::Other) == 500);  // capped
  f.fill(f.last(), 1000);
  f.step(want(kBid, 1000));  // a good ending
  CHECK(pause_after_reject(VenueReason::PostOnlyWouldCross) == 50);
  CHECK(f.n().venue_refusals == 5);

  SUBCASE("a venue-initiated cancel counts as a refusal") {
    f.venue(f.last(), ExecType::Ack);
    f.venue(f.last(), ExecType::Cancelled, VenueReason::PostOnlyWouldCross);
    const std::size_t before = f.gw.sent.size();
    f.step(want(kBid, 1000));
    CHECK(f.gw.sent.size() == before);
    f.step(want(kBid, 1000), 100 * kMilli);
    CHECK(f.gw.sent.size() == before + 1);
  }
  SUBCASE("a rate-limit reject pauses every side") {
    f.venue(f.last(), ExecType::Reject, VenueReason::RateLimited);
    const std::size_t before = f.gw.sent.size();
    f.step(want(kBid, 1000, kAsk, 1000));  // the buy side learns of it first, the sell side obeys
    CHECK(f.gw.sent.size() == before);
  }
}

TEST_CASE("no ack in time: Unknown, ask the venue at a limited rate, place nothing meanwhile") {
  Fixture f;
  f.step(want(kBid, 1000));
  const OrderId id = f.last();
  f.timer(kSecond);
  CHECK(f.oms.find(id)->state == OrderState::PendingNew);
  CHECK(f.gw.account_requests == 0);
  f.timer(kSecond);
  CHECK(f.oms.find(id)->state == OrderState::Unknown);
  CHECK(f.gw.account_requests == 1);
  for (int i = 0; i < 100; ++i) { f.timer(25 * kMilli); f.step(want(kBid - 1, 1000), 0); }
  CHECK(f.gw.account_requests == 3);
  CHECK(f.gw.sent.size() == 1);
  f.oms.reconcile(f.snapshot(), f.now);  // the venue has never heard of it
  CHECK(f.oms.find(id)->state == OrderState::Cancelled);
  f.step(want(kBid - 1, 1000));
  CHECK(f.gw.sent.size() == 2);
  f.venue(f.last(), ExecType::Ack);
  f.timer(5 * kSecond);
  CHECK(f.gw.account_requests == 3);  // nothing open to question any more
  CHECK(f.n().timeouts == 1);
}

TEST_CASE("no answer to a cancel: Unknown; if the order survived, it is cancelled again") {
  Fixture f;
  f.step(want(kBid, 1000));
  const OrderId id = f.last();
  f.venue(id, ExecType::Ack);
  f.step(Intent{});
  f.timer(2 * kSecond);
  CHECK(f.oms.find(id)->state == OrderState::Unknown);
  AccountSnapshot s = f.snapshot();
  s.open[s.n_open++] = {id, 0, Side::Buy, kBid, 1000, 0};
  f.oms.reconcile(s, f.now);
  f.step(Intent{});
  CHECK(f.gw.cancelled == std::vector<OrderId>{id, id});
}

TEST_CASE("a refused cancel is repeated with growing pauses, not on every tick") {
  ExecConfig c;
  c.reject_backoff = 100 * kMilli;
  Fixture f(c);
  f.step(want(kBid, 1000));
  f.venue(f.last(), ExecType::Ack);
  for (int i = 0; i < 1000; ++i) {
    f.step(Intent{});
    if (f.oms.find(f.last())->state == OrderState::PendingCancel) f.venue(f.last(), ExecType::CancelReject, VenueReason::Other);
  }
  CHECK(f.gw.cancelled.size() == 4);  // at about 0, 100, 300 and 700 ms
}

TEST_CASE("approved but not transmitted: the reservation is released") {
  Fixture f;
  SUBCASE("gateway refuses") {
    f.gw.accept = false;
    f.step(want(kBid, 1000));
    CHECK(f.n().not_sent == 1);
  }
  SUBCASE("order pool exhausted") {
    OmsConfig oc;
    oc.capacity = 1;
    OrderManager tiny(kSpecs, 1, oc);
    ExecutionEngine e({}, kSpecs, tiny, f.risk, f.gw);
    e.reconcile(0, want(kBid, 1000, kAsk, 1000), f.book, f.now, f.now);
    CHECK(e.counters().pool_exhausted == 1);
    CHECK(f.gw.sent.size() == 1);
    CHECK(f.risk.reserved.size() == 1);
    CHECK(f.risk.releases == 1);
    return;
  }
  CHECK(f.gw.sent.empty());
  CHECK(f.risk.reserved.empty());
  CHECK(f.oms.open_count() == 0);
  f.gw.accept = true;
  f.step(want(kBid, 1000));
  CHECK(f.gw.sent.empty());  // still backing off
  f.step(want(kBid, 1000), kSecond);
  CHECK(f.gw.sent.size() == 1);
}

TEST_CASE("a cancel the gateway refuses leaves the order as it was and is retried") {
  Fixture f;
  f.step(want(kBid, 1000));
  f.venue(f.last(), ExecType::Ack);
  f.gw.accept = false;
  f.step(Intent{});
  CHECK(f.oms.find(f.last())->state == OrderState::Live);
  f.gw.accept = true;
  f.step(Intent{});
  CHECK(f.gw.cancelled.size() == 1);
}

TEST_CASE("risk rejection: counted by reason, nothing sent, not repeated on every tick") {
  Fixture f;
  f.risk.answer = RiskReject::MaxPosition;
  for (int i = 0; i < 200; ++i) f.step(want(kBid, 1000));
  CHECK(f.gw.sent.empty());
  CHECK(f.oms.open_count() == 0);
  CHECK(f.n().risk_rejects[static_cast<std::size_t>(RiskReject::MaxPosition)] == 4);  // every 50 ms
}

TEST_CASE("cancel_all: one sweep, stragglers individually, no new orders until everything is gone") {
  Fixture f;
  f.step(want(kBid, 1000, kAsk, 1000));
  const OrderId resting = f.gw.sent[0].id, in_flight = f.gw.sent[1].id;
  f.venue(resting, ExecType::Ack);
  f.exec->cancel_all(f.now);
  CHECK(f.gw.cancel_alls == 1);
  CHECK(f.oms.find(resting)->state == OrderState::PendingCancel);
  f.venue(resting, ExecType::Cancelled);
  f.venue(in_flight, ExecType::Ack);  // reached the book after the sweep
  f.step(want(kBid, 1000, kAsk, 1000), kSecond);
  CHECK(f.gw.sent.size() == 2);
  CHECK(f.gw.cancelled == std::vector<OrderId>{in_flight});
  CHECK(f.exec->draining());
  f.venue(in_flight, ExecType::Cancelled);
  f.timer();
  CHECK_FALSE(f.exec->draining());
  f.step(want(kBid, 1000), kSecond);
  CHECK(f.gw.sent.size() == 3);
}

TEST_CASE("cancel_all that cannot be sent: single cancels at once, sweep retried until accepted") {
  Fixture f;
  f.step(want(kBid, 1000));
  f.venue(f.last(), ExecType::Ack);
  f.gw.accept_cancel_all = false;
  f.exec->cancel_all(f.now);
  CHECK(f.gw.cancelled.size() == 1);
  f.venue(f.last(), ExecType::Cancelled);
  f.timer();
  CHECK(f.exec->draining());  // orders we do not know about may exist
  f.gw.accept_cancel_all = true;
  f.timer();
  CHECK_FALSE(f.exec->draining());
}

TEST_CASE("disconnect: every order becomes Unknown; reconnect: ask until answered") {
  Fixture f;
  f.step(want(kBid, 1000));
  f.venue(f.last(), ExecType::Ack);
  f.gw.up = false;
  f.exec->on_gateway_state(false, f.now);
  CHECK(f.oms.unknown_count() == 1);
  f.step(want(kBid - 1, 1000), 5 * kSecond);
  f.timer();
  CHECK(f.gw.sent.size() == 1);
  CHECK(f.gw.account_requests == 0);
  f.gw.up = true;
  f.exec->on_gateway_state(true, f.now);
  CHECK(f.gw.account_requests == 1);
  f.timer(kSecond);
  CHECK(f.gw.account_requests == 2);
  f.oms.reconcile(f.snapshot(), f.now);
  f.timer(kSecond);
  CHECK(f.gw.account_requests == 2);

  Fixture g;  // without open orders the position may still have changed
  g.exec->on_gateway_state(true, g.now);
  g.timer(kSecond);
  CHECK(g.gw.account_requests == 2);
}

TEST_CASE("adopted orders are cancelled even at a wanted price") {
  Fixture f;
  f.oms.adopt({77, 0, Side::Buy, kBid, 1000, 0}, f.now);
  f.step(want(kBid, 1000));
  CHECK(f.gw.cancelled == std::vector<OrderId>{77});
  CHECK(f.gw.sent.empty());
}

TEST_CASE("journal: written before sending; when it is full nothing is sent but cancels still go out") {
  const auto path = std::filesystem::temp_directory_path() / ("hft_exec_" + std::to_string(::getpid()) + ".jrnl");
  std::filesystem::remove(path);
  {
    JournalOptions jo;
    jo.capacity_records = 1;
    jo.sync = SyncMode::None;
    JournalWriter j(path, jo);
    Fixture f;
    f.exec->attach_journal(&j);
    f.step(want(kBid, 1000, kAsk, 1000));
    CHECK(f.gw.sent.size() == 1);
    CHECK(f.n().journal_failures == 1);
    CHECK(f.risk.reserved.size() == 1);
    f.venue(f.last(), ExecType::Ack);
    f.step(Intent{});
    CHECK(f.gw.cancelled.size() == 1);
  }
  std::filesystem::remove(path);
}

TEST_CASE("reconcile and report handling do not allocate") {
  Fixture f;
  f.gw.sent.reserve(100'000);
  f.gw.cancelled.reserve(100'000);
  struct QuietRisk final : IRiskGate {
    RiskReject check_and_reserve(const OrderRequest&, Nanos) override { return RiskReject::None; }
    void release(OrderId) override {}
  } quiet;
  struct QuietGateway final : IOrderGateway {
    OrderId sent = 0;
    OrderId cancelled = 0;
    bool send(const OrderRequest& o, Nanos) override { sent = o.id; return true; }
    bool cancel(OrderId id, InstrId, Nanos) override { cancelled = id; return true; }
    bool cancel_all(Nanos) override { return true; }
    bool request_account(Nanos) override { return true; }
    bool connected() const override { return true; }
  } gw;
  ExecConfig c;
  c.max_msgs_per_sec = 1e6;
  c.burst = 1000;
  ExecutionEngine e(c, kSpecs, f.oms, quiet, gw);
  Ledger ledger(kSpecs);
  const auto before = g_allocations;
  std::uint64_t id = 1;
  for (int i = 0; i < 20'000; ++i) {
    f.now += 60 * kMilli;
    e.reconcile(0, want(kBid - i % 3, 1000), f.book, f.now, f.now);
    e.on_timer(f.now);
    for (const ExecType t : {ExecType::Ack, ExecType::Fill}) {
      const Order* o = f.oms.find(gw.sent);
      if (!o || !o->open()) continue;
      ExecReport r;
      r.id = gw.sent; r.side = Side::Buy; r.type = t; r.recv_ns = r.exch_ns = f.now;
      if (t == ExecType::Fill) { r.exec_id = id++; r.last_px = o->req.px; r.last_qty = 100; r.cum_qty = o->cum_qty + 100; r.leaves_qty = o->req.qty - r.cum_qty; }
      ledger.on_exec(r, f.oms.on_exec(r));
    }
    if (gw.cancelled) {
      ExecReport r;
      r.id = gw.cancelled; r.type = ExecType::Cancelled; r.recv_ns = r.exch_ns = f.now;
      f.oms.on_exec(r);
      gw.cancelled = 0;
    }
  }
  CHECK(g_allocations == before);
  CHECK(e.counters().orders_sent > 1000);
  CHECK(e.counters().cancels_sent > 1000);
}

// --- choose_execution -------------------------------------------------------------------------------

TEST_CASE("choose_execution: values, monotonicity, degenerate input") {
  using Route = ExecutionChoice::Route;
  ExecutionEstimate e;
  e.half_spread_bps = 4; e.impact_bps = 0.5; e.fees = {2.0, 5.5}; e.fill_prob = 0.6; e.adverse_bps = 3; e.miss_bps = 8;
  const ExecutionChoice base = choose_execution(e);
  CHECK(base.cross_bps == doctest::Approx(10.0));
  CHECK(base.post_bps == doctest::Approx(0.6 * (2 - 4 + 3) + 0.4 * 8));
  CHECK(base.route == Route::Post);
  CHECK(base.cost_bps == base.post_bps);

  std::mt19937_64 rng(5);
  const auto u = [&](double a, double b) { return std::uniform_real_distribution<>(a, b)(rng); };
  for (int i = 0; i < 20'000; ++i) {
    ExecutionEstimate x;
    x.half_spread_bps = u(0, 10); x.impact_bps = u(0, 10); x.fees = {u(-1, 3), u(0, 8)}; x.fill_prob = u(0, 1); x.adverse_bps = u(-2, 10); x.miss_bps = u(-5, 30);
    const ExecutionChoice c = choose_execution(x);
    CHECK(c.cost_bps == std::min(c.post_bps, c.cross_bps));
    const double d = u(0, 5);
    const auto with = [&](auto&& change) { ExecutionEstimate y = x; change(y); return choose_execution(y); };
    // Whatever makes crossing dearer never makes us start crossing, and vice versa.
    const auto stays_post = [&](const ExecutionChoice& y) { return c.route != Route::Post || y.route == Route::Post; };
    const auto stays_cross = [&](const ExecutionChoice& y) { return c.route != Route::Cross || y.route == Route::Cross; };
    ExecutionChoice y = with([&](auto& z) { z.impact_bps += d; });
    CHECK((y.cross_bps >= c.cross_bps && y.post_bps == c.post_bps && y.cost_bps >= c.cost_bps && stays_post(y)));
    y = with([&](auto& z) { z.fees.taker_bps += d; });
    CHECK((y.cross_bps >= c.cross_bps && y.cost_bps >= c.cost_bps && stays_post(y)));
    y = with([&](auto& z) { z.half_spread_bps += d; });
    CHECK((y.cross_bps >= c.cross_bps && y.post_bps <= c.post_bps && stays_post(y)));
    y = with([&](auto& z) { z.adverse_bps += d; });
    CHECK((y.post_bps >= c.post_bps && y.cost_bps >= c.cost_bps && stays_cross(y)));
    y = with([&](auto& z) { z.fees.maker_bps += d; });
    CHECK((y.post_bps >= c.post_bps && stays_cross(y)));
    y = with([&](auto& z) { z.miss_bps += d; });
    CHECK((y.post_bps >= c.post_bps && stays_cross(y)));
    y = with([&](auto& z) { z.fill_prob = std::min(1.0, z.fill_prob + d / 5); });
    if (x.fees.maker_bps - x.half_spread_bps + x.adverse_bps <= x.miss_bps) CHECK((y.post_bps <= c.post_bps + 1e-12 && (c.route != Route::Post || y.route == Route::Post)));
  }

  const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
  ExecutionEstimate bad = e;
  bad.impact_bps = inf;  // the book cannot absorb the order
  bad.miss_bps = 1e6;
  CHECK(choose_execution(bad).route == Route::Post);
  bad.adverse_bps = nan;
  CHECK(choose_execution(bad).route == Route::None);
  bad.impact_bps = 0;
  CHECK(choose_execution(bad).route == Route::Cross);
}

TEST_CASE("walk_impact_bps: average price beyond the touch") {
  const L2Book b = make_book(1000, 1002, 100, 3);  // mid 1001, asks 1002..1004 with 100 each
  CHECK(walk_impact_bps(b, Side::Buy, 100) == 0);
  CHECK(walk_impact_bps(b, Side::Buy, 200) == doctest::Approx(0.5 / 1001 * 1e4));
  CHECK(walk_impact_bps(b, Side::Sell, 300) == doctest::Approx(1.0 / 1001 * 1e4));
  CHECK(std::isinf(walk_impact_bps(b, Side::Buy, 301)));
  double last = 0;
  for (Lots q = 1; q <= 300; ++q) { const double x = walk_impact_bps(b, Side::Buy, q); CHECK(x >= last); last = x; }
}

TEST_CASE("configuration is read and validated") {
  const Config c = Config::parse(
      "[exec]\nkeep_qty_fraction = 0.4\nmax_oversize = 2\ncancel_before_replace = false\ncancel_unacked = true\nmin_requote_ms = 1\nioc_cooldown_ms = 2\n"
      "max_msgs_per_sec = 3\nburst = 9\ncancel_reserve = 5\nreject_backoff_ms = 6\npost_only_backoff_ms = 7\nbackoff_max_ms = 800\nack_timeout_ms = 900\n"
      "cancel_timeout_ms = 1000\naccount_interval_ms = 1100\n");
  const ExecConfig e = ExecConfig::from_config(c);
  c.check_all_used();
  CHECK(e.keep_qty_fraction == 0.4);
  CHECK_FALSE(e.cancel_before_replace);
  CHECK(e.cancel_unacked);
  CHECK(e.ioc_cooldown == 2 * kMilli);
  CHECK(e.burst == 9);
  CHECK(e.account_interval == 1100 * kMilli);
  CHECK_NOTHROW(ExecConfig::from_config(Config::parse("")));
  CHECK_THROWS(ExecConfig::from_config(Config::parse("[exec]\nburst = 4\ncancel_reserve = 4\n")));
  CHECK_THROWS(ExecConfig::from_config(Config::parse("[exec]\nkeep_qty_fraction = 1.5\n")));
  CHECK_THROWS(ExecConfig::from_config(Config::parse("[exec]\nmax_msgs_per_sec = 0\n")));
}

// --- Randomised run against an unreliable venue -----------------------------------------------------

namespace {

// Holds the true order book position of our orders. Messages take time, reports may be lost, delayed
// and duplicated, orders may be refused, filled or cancelled by the venue at any moment.
class ChaoticVenue final : public IOrderGateway {
 public:
  struct Live { OrderRequest req; Lots cum = 0; };
  ChaoticVenue(std::uint64_t seed, double loss) : rng_(seed), loss_(loss) {}

  bool send(const OrderRequest& o, Nanos now) override {
    if (chance(0.01)) return false;
    ++messages;
    inbox_.push_back({now + delay(), 0, o});
    return true;
  }
  bool cancel(OrderId id, InstrId, Nanos now) override {
    if (chance(0.01)) return false;
    ++messages;
    OrderRequest o;
    o.id = id;
    inbox_.push_back({now + delay(), 1, o});
    return true;
  }
  bool cancel_all(Nanos now) override {
    if (chance(0.2)) return false;
    inbox_.push_back({now + delay(), 2, {}});
    return true;
  }
  bool request_account(Nanos now) override {
    if (!chance(loss_)) inbox_.push_back({now + delay(), 3, {}});
    return true;
  }
  bool connected() const override { return true; }

  void advance(Nanos now) {
    for (std::size_t i = 0; i < inbox_.size();) {
      if (inbox_[i].at > now) { ++i; continue; }
      const Request q = inbox_[i];
      inbox_.erase(inbox_.begin() + static_cast<std::ptrdiff_t>(i));
      handle(q, now);
    }
    for (auto it = live.begin(); it != live.end();) {
      Live& l = it->second;
      const bool ioc = is_aggressive(l.req.tif);
      if (ioc || chance(0.02)) {  // fills
        const Lots q = std::uniform_int_distribution<Lots>(1, l.req.qty - l.cum)(rng_);
        l.cum += q;
        position[l.req.instr] += sign(l.req.side) * q;
        ExecReport r = make(l.req, ExecType::Fill, now);
        r.exec_id = ++exec_id_;
        r.last_px = l.req.px; r.last_qty = q; r.cum_qty = l.cum; r.leaves_qty = l.req.qty - l.cum;
        emit(r);
      }
      const bool gone = l.cum == l.req.qty || ioc || chance(0.002);
      if (gone && l.cum < l.req.qty) { ExecReport r = make(l.req, ExecType::Cancelled, now); r.cum_qty = l.cum; emit(r); }
      it = gone ? live.erase(it) : std::next(it);
    }
  }
  // Everything the client has received by `now`, in arrival order.
  template <class OnExec, class OnAccount>
  void deliver(Nanos now, OnExec&& on_exec, OnAccount&& on_account) {
    for (auto it = reports_.begin(); it != reports_.end() && it->first <= now; it = reports_.erase(it)) { ExecReport r = it->second; r.recv_ns = now; on_exec(r); }
    for (auto it = accounts_.begin(); it != accounts_.end() && it->first <= now; it = accounts_.erase(it)) on_account(it->second);
  }
  // Executions whose reports were lost, as a reconnecting adapter would fetch them.
  std::vector<ExecReport> missed() { return std::exchange(lost_fills_, {}); }
  void become_reliable() { loss_ = 0; }
  bool idle() const { return inbox_.empty() && reports_.empty() && accounts_.empty(); }

  std::map<OrderId, Live> live;
  std::array<Lots, kMaxInstruments> position{};
  std::uint64_t messages = 0;

 private:
  struct Request { Nanos at; int kind; OrderRequest o; };
  bool chance(double p) { return std::uniform_real_distribution<>(0, 1)(rng_) < p; }
  Nanos delay() { return static_cast<Nanos>(std::uniform_real_distribution<>(5, chance(0.02) ? 900 : 80)(rng_) * kMilli); }
  ExecReport make(const OrderRequest& o, ExecType t, Nanos now) {
    ExecReport r;
    r.id = o.id; r.instr = o.instr; r.side = o.side; r.type = t; r.exch_ns = now;
    return r;
  }
  void emit(const ExecReport& r) {
    if (chance(loss_)) { if (r.type == ExecType::Fill) lost_fills_.push_back(r); return; }
    for (int copies = chance(0.1) ? 2 : 1; copies > 0; --copies) reports_.emplace(r.exch_ns + delay(), r);
  }
  void handle(const Request& q, Nanos now) {
    if (q.kind == 0) {
      if (chance(0.05)) { ExecReport r = make(q.o, ExecType::Reject, now); r.reason = chance(0.5) ? VenueReason::PostOnlyWouldCross : VenueReason::Other; emit(r); return; }
      live[q.o.id] = {q.o, 0};
      emit(make(q.o, ExecType::Ack, now));
    } else if (q.kind == 1) {
      const auto it = live.find(q.o.id);
      if (it == live.end()) { ExecReport r; r.id = q.o.id; r.type = ExecType::CancelReject; r.reason = VenueReason::UnknownOrder; r.exch_ns = now; emit(r); return; }
      ExecReport r = make(it->second.req, ExecType::Cancelled, now);
      r.cum_qty = it->second.cum;
      emit(r);
      live.erase(it);
    } else if (q.kind == 2) {
      for (const auto& [id, l] : live) { ExecReport r = make(l.req, ExecType::Cancelled, now); r.cum_qty = l.cum; emit(r); }
      live.clear();
    } else {
      AccountSnapshot s;
      s.exch_ns = now;
      s.complete = true;
      s.position = position;
      for (const auto& [id, l] : live) s.open[s.n_open++] = {id, l.req.instr, l.req.side, l.req.px, l.req.qty, l.cum};
      accounts_.emplace(now + delay(), s);
    }
  }

  std::mt19937_64 rng_;
  double loss_;
  std::vector<Request> inbox_;
  std::multimap<Nanos, ExecReport> reports_;
  std::multimap<Nanos, AccountSnapshot> accounts_;
  std::vector<ExecReport> lost_fills_;
  std::uint64_t exec_id_ = 0;
};

// Releases reservations only on evidence, as the real risk engine does.
struct TrackingRisk final : IRiskGate {
  std::map<OrderId, OrderRequest> reserved;
  RiskReject check_and_reserve(const OrderRequest& o, Nanos) override { reserved[o.id] = o; return RiskReject::None; }
  void release(OrderId id) override { CHECK(reserved.erase(id) == 1); }
};

}  // namespace

TEST_CASE("chaos: safety invariants hold at every step and the books close at the end") {
  for (const double loss : {0.0, 0.03}) {
    for (const bool strict : {true, false}) {
      for (std::uint64_t seed = 1; seed <= 6; ++seed) {
        CAPTURE(loss);
        CAPTURE(strict);
        CAPTURE(seed);
        const auto path = std::filesystem::temp_directory_path() / ("hft_chaos_" + std::to_string(::getpid()) + ".jrnl");
        std::filesystem::remove(path);
        std::mt19937_64 rng(seed * 977);
        const auto uniform = [&](int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng); };
        ExecConfig c;
        c.cancel_before_replace = strict;
        c.max_msgs_per_sec = 20;
        c.burst = 20;
        OrderManager oms(kSpecs, 1);
        Ledger ledger(kSpecs);
        TrackingRisk risk;
        ChaoticVenue venue(seed, loss);
        JournalOptions jo;
        jo.capacity_records = 200'000;
        jo.sync = SyncMode::None;
        auto journal = std::make_unique<JournalWriter>(path, jo);
        ExecutionEngine exec(c, kSpecs, oms, risk, venue);
        exec.attach_journal(journal.get());
        Nanos now = kT0;
        Ticks mid = 1200;
        int confirmed = 0;

        const auto on_exec = [&](const ExecReport& r) {
          REQUIRE(journal->append_exec(r));
          ledger.on_exec(r, oms.on_exec(r));
        };
        const auto on_account = [&](const AccountSnapshot& s) {
          for (const ExecReport& r : venue.missed()) { ExecReport x = r; x.recv_ns = now; on_exec(x); }  // the adapter back-fills first
          const ReconcileResult r = oms.reconcile(s, now);
          REQUIRE(journal->append_reconcile(r, oms, now));
          confirmed += r.mismatch_confirmed;
        };
        const auto check = [&] {
          for (InstrId i = 0; i < 2; ++i) {
            int buys = 0, sells = 0;
            Ticks high_bid = 0, low_ask = 1 << 30;
            for (const auto& [id, l] : venue.live) {
              if (l.req.instr != i) continue;
              if (l.req.side == Side::Buy) { ++buys; high_bid = std::max(high_bid, l.req.px); } else { ++sells; low_ask = std::min(low_ask, l.req.px); }
            }
            REQUIRE(high_bid < low_ask);           // no self-trade is possible at the venue
            REQUIRE(buys <= (strict ? 1 : 2));     // the venue never holds more than we allow
            REQUIRE(sells <= (strict ? 1 : 2));
          }
          REQUIRE(static_cast<double>(venue.messages) <= 20 + 20 * static_cast<double>(now - kT0) * 1e-9 + 1);
          REQUIRE(ledger.attribution_is_exact());
        };

        for (int step = 0; step < 6000; ++step) {
          now += uniform(1, 25) * kMilli;
          venue.advance(now);
          check();
          venue.deliver(now, on_exec, on_account);
          if (uniform(0, 3) == 0) mid += uniform(-1, 1);
          for (InstrId i = 0; i < 2; ++i) {
            const int k = uniform(0, 19);
            const L2Book book = make_book(mid - 1, mid + 1);
            Intent w = want(mid - 1 - uniform(0, 1), uniform(50, 3000), mid + 1 + uniform(0, 1), uniform(50, 3000));
            if (k == 0) w = want(mid + 1, 500, 0, 0, Tif::Ioc);
            if (k == 1) w = want(0, 0, mid - 1, 500, Tif::Ioc);
            if (k == 2) w = {};
            exec.reconcile(i, w, book, now, now);
          }
          if (step % 4 == 0) exec.on_timer(now);
          if (uniform(0, 1500) == 0) exec.cancel_all(now);
          for (InstrId i = 0; i < 2; ++i) REQUIRE(ledger.position(i) == oms.position(i));
        }

        // Shut down: cancel everything, let the venue settle, compare with its truth.
        venue.become_reliable();
        exec.cancel_all(now);
        for (int k = 0; k < 6000 && (exec.draining() || !venue.idle() || oms.needs_account()); ++k) {
          now += 10 * kMilli;
          venue.advance(now);
          venue.deliver(now, on_exec, on_account);
          exec.on_timer(now);
        }
        CHECK_FALSE(exec.draining());
        CHECK(venue.live.empty());
        CHECK(oms.open_count() == 0);
        CHECK(confirmed == 0);  // delays and back-filled losses must not look like a real mismatch
        for (InstrId i = 0; i < 2; ++i) CHECK(oms.position(i) == venue.position[i]);
        CHECK(exec.counters().orders_sent > 300);
        CHECK(exec.counters().cancels_sent > 100);
        CHECK(oms.stats().duplicates > 10);
        CHECK(oms.stats().fills_before_ack + oms.stats().late_fills > 0);
        if (loss > 0) CHECK(exec.counters().timeouts > 0);

        // A crash now would lose nothing: recovery from the journal gives the same books.
        journal.reset();
        OrderManager oms2(kSpecs, 1);
        Ledger ledger2(kSpecs);
        const RecoveryReport rep = recover(path, oms2, ledger2);
        CHECK_FALSE(rep.torn_tail);
        CHECK(rep.unresolved == 0);
        const std::vector<double> marks = {1234.5, 4321};
        for (InstrId i = 0; i < 2; ++i) CHECK(oms2.position(i) == oms.position(i));
        CHECK(ledger2.portfolio_pnl(marks).net() == ledger.portfolio_pnl(marks).net());
        CHECK(ledger2.portfolio_trips().trips == ledger.portfolio_trips().trips);
        CHECK(oms2.next_id() > 1);
        std::filesystem::remove(path);
      }
    }
  }
}

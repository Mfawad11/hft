// Simulated venue: matching, queue model, latency and fault semantics of docs/contracts.md.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <map>
#include <set>
#include <vector>

#include "hft/sim/sim_exchange.hpp"

using namespace hft;

namespace {

constexpr Nanos kMs = kMilli;
constexpr Lots kUnknown = SimExchange::kUnknownQueue;
using Levels = std::vector<Level>;

SimConfig config(Nanos order_latency = 0, Nanos ack_latency = 0) {
  SimConfig c;
  c.order_latency.base = order_latency;
  c.ack_latency.base = ack_latency;
  c.fees = {2.0, 5.5};
  return c;
}

// One instrument driven by hand. Scenarios are written from a buyer's point of view; `mirrored` flips
// sides and prices on the way in and out, so every rule is checked for sells with the same numbers.
struct Market {
  InstrumentSpec spec = InstrumentSpec::make("TESTUSDT", 0.01, 1, 0);
  bool mirrored;
  SimExchange ex;
  std::uint64_t seq = 0;
  OrderId last_id = 0;

  explicit Market(bool mirror = false, const SimConfig& c = config()) : mirrored(mirror), ex(c, std::span(&spec, 1)) {}

  Ticks px(Ticks p) const { return mirrored ? 1001 - p : p; }
  Side side(Side s) const { return mirrored ? opposite(s) : s; }

  void book(Nanos t, MsgType type, const Levels& bids, const Levels& asks) {
    auto m = std::make_unique<MdMsg>();
    m->h = {t, t, ++seq, static_cast<std::uint16_t>((mirrored ? asks : bids).size()),
            static_cast<std::uint16_t>((mirrored ? bids : asks).size()), type, 0, 0, 0};
    std::size_t n = 0;
    for (const auto* list : {mirrored ? &asks : &bids, mirrored ? &bids : &asks})
      for (const Level& l : *list) m->levels[n++] = {px(l.px), l.qty};
    ex.on_market(*m);
  }
  void snapshot(Nanos t, const Levels& bids, const Levels& asks) { book(t, MsgType::Snapshot, bids, asks); }
  void delta(Nanos t, const Levels& bids, const Levels& asks) { book(t, MsgType::Delta, bids, asks); }
  void bbo(Nanos t, Level bid, Level ask) { book(t, MsgType::Bbo, {bid}, {ask}); }
  void print(Nanos t, Side aggressor, Ticks p, std::uint32_t qty, bool rpi = false) {
    auto m = std::make_unique<MdMsg>();
    const std::uint8_t flags = (side(aggressor) == Side::Sell ? kFlagAggressorSell : 0) | (rpi ? kFlagRpi : 0);
    m->h = {t, t, 0, 1, 0, MsgType::Trade, 0, flags, 0};
    m->levels[0] = {px(p), qty};
    ex.on_market(*m);
  }
  void disconnect(Nanos t) { book(t, MsgType::Disconnect, {}, {}); }

  // Sends without letting the venue see it yet.
  OrderId send(Nanos now, Side s, Ticks p, Lots qty, Tif tif = Tif::PostOnly, bool reduce_only = false) {
    OrderRequest o;
    o.id = ++last_id;
    o.side = side(s);
    o.tif = tif;
    o.px = px(p);
    o.qty = qty;
    o.reduce_only = reduce_only;
    o.decision_ns = now;
    REQUIRE(ex.send(o, now));
    return o.id;
  }
  // Zero-latency convenience: send and admit.
  OrderId place(Nanos now, Side s, Ticks p, Lots qty, Tif tif = Tif::PostOnly, bool reduce_only = false) {
    const OrderId id = send(now, s, p, qty, tif, reduce_only);
    ex.advance(now);
    return id;
  }
  std::vector<ExecReport> reports(Nanos upto = sim::kNever) {
    std::vector<ExecReport> out;
    while (const ExecReport* r = ex.peek_report()) {
      if (r->recv_ns > upto) break;
      out.push_back(*r);
      out.back().side = side(r->side);
      if (r->type == ExecType::Fill) out.back().last_px = px(r->last_px);
      ex.pop_report();
    }
    return out;
  }
  Lots position() const { return mirrored ? -ex.venue_position(0) : ex.venue_position(0); }
};

std::string describe(const std::vector<ExecReport>& rs) {
  std::string s;
  for (const ExecReport& r : rs) {
    if (!s.empty()) s += " ";
    const std::string id = std::to_string(r.id);
    switch (r.type) {
      case ExecType::Ack: s += "ack" + id; break;
      case ExecType::Reject: s += "rej" + id; break;
      case ExecType::Fill:
        s += "fill" + id + ":" + std::to_string(r.last_qty) + "@" + std::to_string(r.last_px) + (r.maker ? "m" : "t") +
             "/" + std::to_string(r.leaves_qty);
        break;
      case ExecType::Cancelled: s += "cxl" + id + ":" + std::to_string(r.cum_qty); break;
      case ExecType::CancelReject: s += "cxlrej" + id; break;
    }
  }
  return s;
}

}  // namespace

#define BOTH_SIDES for (const bool mirrored : {false, true}) INFO_LOOP(mirrored)
#define INFO_LOOP(m) if (bool once = true; once) for (INFO("mirrored = " << m); once; once = false)

TEST_CASE("prints consume the queue ahead first and then fill us, possibly in parts") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}, {99, 80}}, {{101, 60}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 100, 10);
    CHECK(m.ex.queue_ahead(id) == 50);
    m.print(3 * kMs, Side::Sell, 100, 30);
    m.print(3 * kMs, Side::Buy, 101, 500);  // other side: irrelevant to a bid
    CHECK(m.ex.queue_ahead(id) == 20);
    CHECK(describe(m.reports()) == "ack1");
    m.print(4 * kMs, Side::Sell, 100, 25);
    m.print(5 * kMs, Side::Sell, 100, 3);
    m.print(6 * kMs, Side::Sell, 100, 10);
    const auto r = m.reports();
    CHECK(describe(r) == "fill1:5@100m/5 fill1:3@100m/2 fill1:2@100m/0");
    CHECK(r[0].cum_qty == 5);
    CHECK(r[2].cum_qty == 10);
    CHECK(r[0].exec_id != r[1].exec_id);
    CHECK(r[0].exch_ns == 4 * kMs);
    CHECK(r[0].fee == doctest::Approx(m.spec.notional(m.px(100), 5) * 2.0e-4));
    CHECK(m.position() == 10);
    CHECK(m.ex.venue_open_orders() == 0);
  }
}

TEST_CASE("displayed size below the estimate caps the queue, growth behind us does not extend it") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 100, 10);
    m.delta(3 * kMs, {{100, 90}}, {});
    CHECK(m.ex.queue_ahead(id) == 50);
    m.delta(4 * kMs, {{100, 5}}, {});
    CHECK(m.ex.queue_ahead(id) == 5);
    m.print(5 * kMs, Side::Sell, 100, 6);
    CHECK(describe(m.reports()) == "ack1 fill1:1@100m/9");
  }
}

TEST_CASE("cancel_ahead_frac applies only to size decreases that prints do not explain") {
  for (const auto& [frac, expected] : std::map<double, Lots>{{0.0, 50}, {0.5, 40}, {1.0, 30}}) {
    BOTH_SIDES {
      SimConfig c = config();
      c.cancel_ahead_frac = frac;
      Market m(mirrored, c);
      m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
      const OrderId id = m.place(2 * kMs, Side::Buy, 100, 10);
      m.delta(3 * kMs, {{100, 80}}, {});  // 30 join behind us
      m.delta(4 * kMs, {{100, 60}}, {});  // 20 vanish without a print
      CHECK(m.ex.queue_ahead(id) == expected);
      m.print(5 * kMs, Side::Sell, 100, 20);
      CHECK(m.ex.queue_ahead(id) == expected - 20);
      m.delta(6 * kMs, {{100, 40}}, {});  // fully explained by the print: no further change
      CHECK(m.ex.queue_ahead(id) == expected - 20);
    }
  }
}

TEST_CASE("prints from before we joined still explain a later size decrease") {
  SimConfig c = config();
  c.cancel_ahead_frac = 1.0;
  Market m(false, c);
  m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
  m.print(2 * kMs, Side::Sell, 100, 20);
  const OrderId id = m.place(3 * kMs, Side::Buy, 100, 10);
  CHECK(m.ex.queue_ahead(id) == 50);  // whole displayed size of the last known book
  m.delta(4 * kMs, {{100, 45}}, {});  // 50 - 20 traded + 15 new: nothing was cancelled
  CHECK(m.ex.queue_ahead(id) == 45);
}

TEST_CASE("a print through our price fills the remainder at our price") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}, {99, 80}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(3 * kMs, Side::Sell, 99, 4);
    CHECK(describe(m.reports()) == "ack1 fill1:10@100m/0");
  }
  BOTH_SIDES {  // sensitivity switch: never more than was printed
    SimConfig c = config();
    c.cap_through_fills = true;
    Market m(mirrored, c);
    m.snapshot(1 * kMs, {{100, 50}, {99, 80}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(3 * kMs, Side::Sell, 99, 4);
    CHECK(describe(m.reports()) == "ack1 fill1:4@100m/6");
  }
  BOTH_SIDES {  // someone bought BELOW our bid, so an offer was posted that we would have met
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(3 * kMs, Side::Buy, 100, 5);  // at our price: says nothing about our queue
    m.print(4 * kMs, Side::Buy, 99, 5);
    const auto r = m.reports();
    CHECK(describe(r) == "ack1 fill1:10@100m/0");
    CHECK(r[1].exch_ns == 4 * kMs);
  }
}

TEST_CASE("improving the price starts an empty queue") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{103, 60}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 101, 10);
    CHECK(m.ex.queue_ahead(id) == 0);
    m.delta(3 * kMs, {{101, 70}}, {});  // others join behind us
    CHECK(m.ex.queue_ahead(id) == 0);
    m.print(4 * kMs, Side::Sell, 101, 4);
    CHECK(describe(m.reports()) == "ack1 fill1:4@101m/6");
    m.print(5 * kMs, Side::Sell, 100, 1);  // seller reached the old touch: through our better bid
    CHECK(describe(m.reports()) == "fill1:6@101m/0");
  }
}

TEST_CASE("an opposite quote at or through our price fills the remainder at our price") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}, {98, 10}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    m.delta(3 * kMs, {{100, 0}}, {{100, 20}});
    const auto r = m.reports();
    CHECK(describe(r) == "ack1 fill1:10@100m/0");
    CHECK(r[1].exch_ns == 3 * kMs);
  }
}

TEST_CASE("post-only orders that would cross are refused, never executed") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 101, 10);
    const auto r = m.reports();
    CHECK(describe(r) == "rej1");
    CHECK((r[0].reason == VenueReason::PostOnlyWouldCross));
    m.delta(3 * kMs, {}, {{101, 1}});
    CHECK(m.position() == 0);
    CHECK(m.ex.venue_open_orders() == 0);
  }
}

TEST_CASE("aggressive orders meet the first book update after arrival, never the stale one") {
  BOTH_SIDES {  // the quote we aimed at is gone: the stale book would have filled us at 101
    Market m(mirrored, config(5 * kMs, 0));
    m.snapshot(100 * kMs, {{100, 50}}, {{101, 60}});
    m.send(101 * kMs, Side::Buy, 101, 10, Tif::Ioc);
    m.ex.advance(199 * kMs);
    CHECK(describe(m.reports()) == "ack1");  // accepted, but not settled against what we saw
    CHECK(m.position() == 0);
    m.delta(200 * kMs, {}, {{101, 0}, {102, 60}});
    const auto r = m.reports();
    CHECK(describe(r) == "cxl1:0");
    CHECK(r[0].exch_ns == 200 * kMs);
  }
  BOTH_SIDES {  // the market moved in our favour: filled at the displayed price, not at the limit
    Market m(mirrored, config(5 * kMs, 0));
    m.snapshot(100 * kMs, {{98, 50}}, {{101, 60}});
    m.send(101 * kMs, Side::Buy, 101, 10, Tif::Ioc);
    m.delta(200 * kMs, {}, {{100, 4}});
    CHECK(describe(m.reports()) == "ack1 fill1:4@100t/6 fill1:6@101t/0");
  }
  BOTH_SIDES {  // an update in flight before arrival does not count either
    Market m(mirrored, config(50 * kMs, 0));
    m.snapshot(100 * kMs, {{100, 50}}, {{101, 60}});
    m.send(101 * kMs, Side::Buy, 101, 10, Tif::Ioc);  // arrives at 151 ms
    m.delta(150 * kMs, {}, {{101, 7}});
    CHECK(describe(m.reports()) == "");
    m.delta(200 * kMs, {}, {{101, 3}});
    CHECK(describe(m.reports()) == "ack1 fill1:3@101t/7 cxl1:3");
  }
  BOTH_SIDES {  // tie: an update stamped exactly at the arrival time is the first one "at or after"
    Market m(mirrored, config(50 * kMs, 0));
    m.snapshot(100 * kMs, {{100, 50}}, {{101, 60}});
    m.send(100 * kMs, Side::Buy, 101, 10, Tif::Ioc);
    m.delta(150 * kMs, {}, {{101, 8}});
    CHECK(describe(m.reports()) == "");
    m.ex.advance(150 * kMs);
    CHECK(describe(m.reports()) == "ack1 fill1:8@101t/2 cxl1:8");
  }
}

TEST_CASE("IOC walks displayed depth up to its limit and pays the taker fee") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 5}, {102, 7}, {103, 100}});
    m.place(2 * kMs, Side::Buy, 102, 20, Tif::Ioc);
    m.delta(3 * kMs, {{99, 1}}, {});
    const auto r = m.reports();
    CHECK(describe(r) == "ack1 fill1:5@101t/15 fill1:7@102t/8 cxl1:12");
    CHECK(r[2].fee == doctest::Approx(m.spec.notional(m.px(102), 7) * 5.5e-4));
    CHECK(m.position() == 12);
  }
}

TEST_CASE("FOK is all or nothing") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 5}, {102, 7}, {103, 100}});
    m.place(2 * kMs, Side::Buy, 102, 13, Tif::Fok);
    m.place(2 * kMs, Side::Buy, 102, 12, Tif::Fok);
    m.delta(3 * kMs, {{99, 1}}, {});
    CHECK(describe(m.reports()) == "ack1 ack2 cxl1:0 fill2:5@101t/7 fill2:7@102t/0");
  }
}

TEST_CASE("orders settling on the same update share its displayed depth") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 10}});
    m.place(2 * kMs, Side::Buy, 101, 8, Tif::Ioc);
    m.place(2 * kMs, Side::Buy, 101, 8, Tif::Ioc);
    m.delta(3 * kMs, {{99, 1}}, {});
    CHECK(describe(m.reports()) == "ack1 ack2 fill1:8@101t/0 fill2:2@101t/6 cxl2:2");
    CHECK(m.position() == 10);
  }
}

TEST_CASE("own orders at one price share the printed volume in time priority") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 20}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 5);
    m.place(3 * kMs, Side::Buy, 100, 5);
    m.print(4 * kMs, Side::Sell, 100, 23);  // 20 ahead, 3 left: all for the first order
    CHECK(describe(m.reports()) == "ack1 ack2 fill1:3@100m/2");
    m.print(5 * kMs, Side::Sell, 100, 4);
    CHECK(m.position() == 7);  // exactly the volume beyond the 20 that were ahead
    CHECK(describe(m.reports()) == "fill1:2@100m/0 fill2:2@100m/3");
  }
  BOTH_SIDES {  // 10 more market lots queue between the two orders
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 20}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 5);
    m.delta(3 * kMs, {{100, 30}}, {});
    m.place(4 * kMs, Side::Buy, 100, 5);
    m.print(5 * kMs, Side::Sell, 100, 37);  // 20 market, 5 ours, 10 market, 2 ours
    CHECK(describe(m.reports()) == "ack1 ack2 fill1:5@100m/0 fill2:2@100m/3");
  }
}

TEST_CASE("a better own price is served first and its volume is not reused") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{99, 3}}, {{103, 60}});
    m.place(2 * kMs, Side::Buy, 99, 5);
    m.place(3 * kMs, Side::Buy, 101, 5);
    m.print(4 * kMs, Side::Sell, 99, 10);  // 5 for the 101 bid, 3 market, 2 for the 99 bid
    CHECK(describe(m.reports()) == "ack1 ack2 fill2:5@101m/0 fill1:2@99m/3");
  }
}

TEST_CASE("retail (RPI) prints touch nothing") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 5}}, {{101, 60}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(3 * kMs, Side::Sell, 100, 1000, true);
    m.print(4 * kMs, Side::Sell, 99, 1000, true);
    CHECK(m.ex.queue_ahead(id) == 5);
    CHECK(describe(m.reports()) == "ack1");
    CHECK(m.ex.volume(0).printed == 0);
  }
}

TEST_CASE("cancel races are decided by arrival at the venue") {
  BOTH_SIDES {  // cancel arrives first
    Market m(mirrored, config(10 * kMs, 1 * kMs));
    m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
    const OrderId id = m.send(2 * kMs, Side::Buy, 100, 10);
    REQUIRE(m.ex.cancel(id, 0, 20 * kMs));  // arrives at 30 ms
    m.print(31 * kMs, Side::Sell, 99, 5);
    CHECK(describe(m.reports()) == "ack1 cxl1:0");
  }
  BOTH_SIDES {  // the market arrives first, also on an exact tie
    Market m(mirrored, config(10 * kMs, 1 * kMs));
    m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
    const OrderId id = m.send(2 * kMs, Side::Buy, 100, 10);
    REQUIRE(m.ex.cancel(id, 0, 20 * kMs));
    m.print(30 * kMs, Side::Sell, 99, 5);
    m.ex.advance(30 * kMs);
    const auto r = m.reports();
    CHECK(describe(r) == "ack1 fill1:10@100m/0 cxlrej1");
    CHECK((r[2].reason == VenueReason::UnknownOrder));
    CHECK(m.position() == 10);
  }
  BOTH_SIDES {  // partially filled, then cancelled
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(3 * kMs, Side::Sell, 100, 4);
    m.ex.cancel(id, 0, 4 * kMs);
    m.ex.advance(4 * kMs);
    m.print(5 * kMs, Side::Sell, 99, 4);
    CHECK(describe(m.reports()) == "ack1 fill1:3@100m/7 cxl1:3");
  }
}

TEST_CASE("an IOC waiting for its book cannot be cancelled; cancel_all removes every resting order") {
  Market m;
  m.snapshot(1 * kMs, {{100, 5}}, {{101, 60}});
  m.place(2 * kMs, Side::Buy, 100, 1);
  m.place(2 * kMs, Side::Sell, 101, 2);
  const OrderId ioc = m.place(2 * kMs, Side::Buy, 101, 3, Tif::Ioc);
  m.ex.cancel(ioc, 0, 3 * kMs);
  m.ex.cancel_all(3 * kMs);
  m.ex.advance(3 * kMs);
  CHECK(describe(m.reports()) == "ack1 ack2 ack3 cxlrej3 cxl1:0 cxl2:0");
  m.delta(4 * kMs, {{99, 1}}, {});
  CHECK(describe(m.reports()) == "fill3:3@101t/0");
}

TEST_CASE("a crossing Gtc takes liquidity and rests the remainder") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 5}, {102, 5}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 101, 8, Tif::Gtc);
    m.delta(3 * kMs, {{99, 1}}, {});
    CHECK(describe(m.reports()) == "ack1 fill1:5@101t/3");
    CHECK(m.ex.queue_ahead(id) == 0);
    m.delta(4 * kMs, {}, {{101, 0}});
    m.print(5 * kMs, Side::Sell, 101, 2);
    CHECK(describe(m.reports()) == "fill1:2@101m/1");
  }
  BOTH_SIDES {  // not crossing: plain passive order
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 5}});
    const OrderId id = m.place(2 * kMs, Side::Buy, 100, 8, Tif::Gtc);
    CHECK(m.ex.queue_ahead(id) == 50);
  }
}

TEST_CASE("nothing fills in a data hole; resting orders survive it and the next snapshot settles them") {
  for (const bool went_through : {false, true}) {
    BOTH_SIDES {
      Market m(mirrored);
      m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
      const OrderId a = m.place(2 * kMs, Side::Buy, 100, 10);
      m.disconnect(3 * kMs);
      m.print(4 * kMs, Side::Sell, 98, 500);
      m.delta(5 * kMs, {}, {{100, 3}});
      const OrderId b = m.place(6 * kMs, Side::Buy, 100, 4);
      CHECK(describe(m.reports()) == "ack1 ack2");
      CHECK(m.ex.queue_ahead(b) == kUnknown);
      CHECK(m.ex.venue_open_orders() == 2);
      if (went_through) {  // filled at our price
        m.snapshot(7 * kMs, {{97, 30}}, {{98, 60}});
        CHECK(describe(m.reports()) == "fill1:10@100m/0 fill2:4@100m/0");
      } else {  // positions are capped by the displayed size
        m.snapshot(7 * kMs, {{100, 30}}, {{101, 60}});
        CHECK(m.ex.queue_ahead(a) == 30);
        CHECK(m.ex.queue_ahead(b) == 30);
        CHECK(m.reports().empty());
      }
    }
  }
  Market gap;  // a sequence gap invalidates the book in the same way
  gap.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
  gap.place(2 * kMs, Side::Buy, 100, 10);
  gap.seq += 5;
  gap.delta(3 * kMs, {}, {{100, 3}});
  gap.print(4 * kMs, Side::Sell, 99, 10);
  CHECK(describe(gap.reports()) == "ack1");
  CHECK(gap.ex.stats().book_faults == 1);
}

TEST_CASE("a price the feed does not display has an unknown queue, not an empty one") {
  BOTH_SIDES {
    Market m(mirrored);
    m.bbo(1 * kMs, {100, 5}, {101, 60});
    const OrderId at_touch = m.place(2 * kMs, Side::Buy, 100, 1);
    const OrderId behind = m.place(2 * kMs, Side::Buy, 99, 1);
    CHECK(m.ex.queue_ahead(at_touch) == 5);
    CHECK(m.ex.queue_ahead(behind) == kUnknown);
    m.bbo(3 * kMs, {99, 40}, {101, 60});
    CHECK(m.ex.queue_ahead(behind) == 40);
    m.bbo(4 * kMs, {100, 7}, {101, 60});  // our level is hidden again: the estimate must survive
    CHECK(m.ex.queue_ahead(behind) == 40);
    CHECK(m.ex.queue_ahead(at_touch) == 0);  // 100 was empty in the previous update
  }
  Market m;
  m.snapshot(1 * kMs, {{100, 5}, {99, 5}}, {{101, 60}});
  const OrderId deep = m.place(2 * kMs, Side::Buy, 90, 1);
  m.print(3 * kMs, Side::Sell, 90, 1000);
  CHECK(m.ex.queue_ahead(deep) == kUnknown);
  CHECK(describe(m.reports()) == "ack1");
  m.print(4 * kMs, Side::Sell, 89, 1);
  CHECK(describe(m.reports()) == "fill1:1@90m/0");
}

TEST_CASE("reduce-only orders are cut to the position and never flip it") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(1 * kMs, {{100, 50}}, {{101, 60}});
    m.place(2 * kMs, Side::Sell, 101, 5, Tif::PostOnly, true);  // flat: nothing to reduce
    m.place(3 * kMs, Side::Buy, 101, 10, Tif::Ioc);
    m.delta(4 * kMs, {{99, 1}}, {});
    CHECK(describe(m.reports()) == "rej1 ack2 fill2:10@101t/0");
    m.place(5 * kMs, Side::Sell, 100, 7, Tif::Ioc, true);
    m.place(5 * kMs, Side::Sell, 100, 7, Tif::Ioc, true);
    m.delta(6 * kMs, {{99, 2}}, {});
    CHECK(describe(m.reports()) == "ack3 ack4 fill3:7@100t/0 fill4:3@100t/4 cxl4:3");
    CHECK(m.position() == 0);
  }
}

TEST_CASE("invalid orders are refused") {
  InstrumentSpec spec = InstrumentSpec::make("TESTUSDT", 0.01, 1, 5.0);
  SimExchange ex(config(), std::span(&spec, 1));
  OrderRequest o;
  auto reason = [&](Nanos now) {
    REQUIRE(ex.send(o, now));
    ex.advance(now);
    const ExecReport r = *ex.peek_report();
    ex.pop_report();
    return r.type == ExecType::Reject ? r.reason : VenueReason::None;
  };
  o.id = 1, o.px = 100, o.qty = 4;  // 4.00 < 5.00 minimum notional
  CHECK((reason(1) == VenueReason::InvalidParams));
  o.id = 2, o.qty = 5;
  CHECK((reason(2) == VenueReason::None));
  CHECK((reason(3) == VenueReason::InvalidParams));  // id 2 is still open
  o.id = 3, o.qty = 0;
  CHECK((reason(4) == VenueReason::InvalidParams));
  o.id = 4, o.qty = 100, o.px = 0;
  CHECK((reason(5) == VenueReason::InvalidParams));
  o.id = 5, o.px = 100, o.instr = 3;
  CHECK((reason(6) == VenueReason::InvalidParams));
  CHECK(ex.stats().rejects == 5);
}

TEST_CASE("live feeds can deliver a print after the book update that contains it") {
  BOTH_SIDES {
    Market m(mirrored);
    m.snapshot(10 * kMs, {{100, 50}}, {{101, 60}});
    const OrderId id = m.place(11 * kMs, Side::Buy, 100, 10);
    m.delta(20 * kMs, {{100, 45}}, {});      // 50 - 30 traded + 25 new behind us
    CHECK(m.ex.queue_ahead(id) == 45);
    m.print(15 * kMs, Side::Sell, 100, 30);  // the late print: 20 of the original 50 remain ahead
    CHECK(m.ex.queue_ahead(id) == 20);
    m.print(16 * kMs, Side::Sell, 100, 10);
    CHECK(m.ex.queue_ahead(id) == 10);
    m.print(17 * kMs, Side::Sell, 100, 14);
    CHECK(describe(m.reports()) == "ack1 fill1:4@100m/6");
  }
  BOTH_SIDES {  // a print from before our arrival is none of our business
    Market m(mirrored);
    m.snapshot(10 * kMs, {{100, 50}}, {{101, 60}});
    m.place(20 * kMs, Side::Buy, 100, 10);
    m.print(20 * kMs, Side::Sell, 99, 30);
    CHECK(describe(m.reports()) == "ack1");
  }
}

TEST_CASE("jitter is seeded, has the configured median and never reorders a direction") {
  SimConfig c = config(1 * kMs, 2 * kMs);
  c.order_latency.jitter_median = 5 * kMs;
  c.order_latency.jitter_sigma = 1.0;
  c.ack_latency = c.order_latency;
  Market m(false, c);
  m.snapshot(1, {{100, 50}}, {{101, 60}});
  for (int i = 0; i < 500; ++i) m.send(1000 + i * kMs, Side::Buy, 100, 1);
  m.ex.advance(sim::kNever - 1);
  const auto r = m.reports();
  REQUIRE(r.size() == 500);
  for (std::size_t i = 0; i < r.size(); ++i) {
    CHECK(r[i].id == i + 1);
    CHECK(r[i].exch_ns >= 1000 + static_cast<Nanos>(i) * kMs + 1 * kMs);
    CHECK(r[i].recv_ns >= r[i].exch_ns + 1 * kMs);
    if (i > 0) CHECK(r[i].recv_ns >= r[i - 1].recv_ns);
  }
  sim::Rng rng(7, 1);
  std::vector<Nanos> draws;
  for (int i = 0; i < 20001; ++i) draws.push_back(c.order_latency.draw(rng));
  std::nth_element(draws.begin(), draws.begin() + 10000, draws.end());
  CHECK(static_cast<double>(draws[10000]) == doctest::Approx(6.0 * kMs).epsilon(0.03));
}

TEST_CASE("fault injection: drops, duplicates and rejects") {
  SimConfig c = config(0, 1 * kMs);
  SUBCASE("a dropped report leaves the venue state intact") {
    c.faults.drop_report_prob = 1;
    Market m(false, c);
    m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(3 * kMs, Side::Sell, 100, 5);
    CHECK(m.reports().empty());
    CHECK(m.position() == 4);
    CHECK(m.ex.stats().reports_lost == 2);
    m.ex.request_account(4 * kMs);  // the client can still find out
    m.ex.advance(4 * kMs);
    REQUIRE(m.ex.peek_account() != nullptr);
    const AccountSnapshot& s = *m.ex.peek_account();
    CHECK(s.complete);
    CHECK(s.position[0] == 4);
    REQUIRE(s.n_open == 1);
    CHECK(s.open[0].id == 1);
    CHECK(s.open[0].qty == 10);
    CHECK(s.open[0].cum_qty == 4);
    CHECK(s.recv_ns == 5 * kMs);
  }
  SUBCASE("a duplicate repeats the exec id and can arrive after newer reports") {
    c.faults.duplicate_report_prob = 1;
    Market m(false, c);
    m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    m.print(2 * kMs + 1000, Side::Sell, 99, 5);
    const auto r = m.reports();
    CHECK(describe(r) == "ack1 fill1:10@100m/0 ack1 fill1:10@100m/0");
    CHECK(r[1].exec_id == r[3].exec_id);
    CHECK(m.position() == 10);
  }
  SUBCASE("an injected reject never becomes an order") {
    c.faults.reject_prob = 1;
    Market m(false, c);
    m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
    m.place(2 * kMs, Side::Buy, 100, 10);
    const auto r = m.reports();
    CHECK(describe(r) == "rej1");
    CHECK((r[0].reason == VenueReason::Other));
    CHECK(m.ex.venue_open_orders() == 0);
  }
}

namespace {
struct Listener : IExecListener {
  std::vector<std::string> log;
  void on_exec(const ExecReport& r) override { log.push_back(describe({r}) + "@" + std::to_string(r.recv_ns / kMs)); }
  void on_account(const AccountSnapshot& s) override {
    log.push_back("account:" + std::to_string(s.position[0]) + "/" + std::to_string(s.n_open) + "@" + std::to_string(s.recv_ns / kMs));
  }
  void on_gateway_state(bool up, Nanos now) override { log.push_back((up ? "up@" : "down@") + std::to_string(now / kMs)); }
};
}  // namespace

TEST_CASE("order-link outage: in-flight traffic is lost, resting orders live on, reconnect reveals them") {
 for (const bool backfill : {false, true}) {
  CAPTURE(backfill);
  SimConfig c = config(5 * kMs, 5 * kMs);
  c.faults.disconnect_windows = {{100 * kMs, 200 * kMs}};
  c.faults.backfill_on_reconnect = backfill;
  Market m(false, c);
  m.snapshot(1 * kMs, {{100, 1}}, {{101, 60}});
  m.send(10 * kMs, Side::Buy, 100, 10);
  m.send(97 * kMs, Side::Buy, 100, 1);  // would arrive at 102 ms: lost, although send() returned true
  m.ex.advance(99 * kMs);
  Listener l;
  while (m.ex.deliver_next(l, 99 * kMs)) {}
  CHECK(m.ex.connected());
  CHECK((l.log == std::vector<std::string>{"ack1@20"}));
  m.print(98 * kMs, Side::Sell, 100, 4);  // report due at 103 ms: lost
  m.ex.advance(150 * kMs);
  while (m.ex.deliver_next(l, 150 * kMs)) {}
  CHECK_FALSE(m.ex.connected());
  CHECK_FALSE(m.ex.cancel_all(150 * kMs));
  CHECK_FALSE(m.ex.request_account(199 * kMs));
  CHECK(m.ex.request_account(200 * kMs));
  m.ex.advance(205 * kMs);
  while (m.ex.deliver_next(l, 300 * kMs)) {}
  CHECK(m.ex.connected());
  REQUIRE(l.log.size() == (backfill ? 5u : 4u));
  if (backfill) {  // told about the fill before being told that the link is back
    CHECK(l.log[2].starts_with("fill1"));
    l.log.erase(l.log.begin() + 2);
  }
  CHECK((l.log == std::vector<std::string>{"ack1@20", "down@100", "up@200", "account:3/1@210"}));
  CHECK(m.ex.stats().requests_lost == 1);
  CHECK(m.ex.stats().reports_lost == (backfill ? 0 : 1));
  CHECK(m.ex.stats().reports_backfilled == (backfill ? 1 : 0));
 }
}

TEST_CASE("random outages are reproducible and have the configured rate and length") {
  sim::FaultConfig f;
  f.disconnects_per_day = 48;
  f.disconnect_mean = 60 * kSecond;
  auto windows = [&](std::uint64_t seed) {
    sim::LinkSchedule s(f, seed);
    s.start(1);
    std::vector<Nanos> t;
    for (int i = 0; i < 4000; ++i) {
      t.push_back(s.next_change());
      CHECK(s.down(t.back()) == (i % 2 == 0));
      CHECK(s.pop_change() == (i % 2 == 1));
    }
    return t;
  };
  const auto a = windows(1);
  CHECK(a == windows(1));
  CHECK(a != windows(2));
  double down = 0;
  for (std::size_t i = 0; i + 1 < a.size(); i += 2) down += static_cast<double>(a[i + 1] - a[i]);
  CHECK(down / 2000 == doctest::Approx(60.0 * kSecond).epsilon(0.08));
  CHECK(static_cast<double>(a.back()) / 2000 == doctest::Approx(kDay / 48.0 + 60.0 * kSecond).epsilon(0.08));
}

TEST_CASE("configuration") {
  const std::string base = "[sim]\norder_latency_us = 1500\nack_latency_us = 2000\norder_jitter_us = 100\norder_jitter_sigma = 0.5\nseed = 9\n"
                           "[fees]\nmaker_bps = 2\ntaker_bps = 5.5\nAAAUSDT.maker_bps = -0.4\n";
  const Config cfg = Config::parse(base + "[sim.fault]\ndrop_report_prob = 0.01\ndisconnect_windows = 5:9, 12:20\n");
  const SimConfig s = SimConfig::from_config(cfg);
  CHECK_NOTHROW(cfg.check_all_used());
  CHECK(s.order_latency.base == 1'500'000);
  CHECK(s.ack_latency.base == 2'000'000);
  CHECK(s.ack_latency.jitter_median == 0);
  CHECK(s.seed == 9);
  CHECK(s.faults.disconnect_windows.size() == 2);
  const std::vector<InstrumentSpec> two = {InstrumentSpec::make("AAAUSDT", 0.1, 1), InstrumentSpec::make("BBBUSDT", 0.1, 1)};
  const SimExchange ex(s, two);
  CHECK(ex.fees(0).maker_bps == -0.4);
  CHECK(ex.fees(0).taker_bps == 5.5);
  CHECK(ex.fees(1).maker_bps == 2);
  CHECK_THROWS(SimExchange(s, std::span(&two[1], 1)));                            // override for a symbol we do not have
  CHECK_THROWS(SimConfig::from_config(Config::parse("[fees]\nmaker_bps = 2\ntaker_bps = 5\n")));  // latency is mandatory
  CHECK_THROWS(SimConfig::from_config(Config::parse(base + "[sim.fault]\nreject_prob = 1.5\n")));
  CHECK_THROWS(SimConfig::from_config(Config::parse(base + "[sim.fault]\ndisconnects_per_day = 3\n")));
  CHECK_THROWS(SimConfig::from_config(Config::parse(base + "[sim.fault]\ndisconnect_windows = 5:9, 7:20\n")));
}

// ---- randomised invariants --------------------------------------------------------------------------

namespace {

struct Tracked {
  OrderRequest req;
  Lots cum = 0;
  bool acked = false, terminal = false;
};

// A noisy but coherent two-instrument market with random orders, cancels and faults.
struct Fuzz {
  std::vector<InstrumentSpec> specs = {InstrumentSpec::make("AAAUSDT", 0.01, 1, 0), InstrumentSpec::make("BBBUSDT", 0.05, 0.1, 0)};
  SimExchange ex;
  sim::Rng rng;
  Nanos now = 1;
  std::array<std::uint64_t, 2> seq{};
  std::array<Ticks, 2> mid{1000, 2000};
  std::map<OrderId, Tracked> orders;
  std::set<std::uint64_t> seen;
  std::array<Lots, 2> position{};
  OrderId next_id = 0;
  std::array<std::map<Ticks, std::uint32_t>, 2> shown[2];  // [instrument][side]: what the feed has published

  Fuzz(const SimConfig& c, std::uint64_t seed) : ex(c, specs), rng(seed, 77) {
    for (InstrId i = 0; i < 2; ++i) publish(i, true);
  }
  std::uint32_t below(std::uint32_t n) { return static_cast<std::uint32_t>(rng.next() % n); }

  void publish(InstrId i, bool snapshot) {
    std::array<std::map<Ticks, std::uint32_t>, 2> fresh;
    const int half = 1 + static_cast<int>(below(2));
    for (int k = 0; k < 8; ++k) {
      if (const auto q = below(40)) fresh[0][mid[i] - half - k] = q;
      if (const auto q = below(40)) fresh[1][mid[i] + half + k] = q;
    }
    fresh[0][mid[i] - half - 8] = 5;  // never an empty side
    fresh[1][mid[i] + half + 8] = 5;
    auto m = std::make_unique<MdMsg>();
    std::size_t n = 0, bids = 0;
    for (int s = 0; s < 2; ++s) {
      if (!snapshot)
        for (const auto& [p, q] : shown[i][s]) if (!fresh[s].count(p)) m->levels[n++] = {p, 0};
      for (const auto& [p, q] : fresh[s]) m->levels[n++] = {p, q};
      if (s == 0) bids = n;
    }
    m->h = {now, now, ++seq[i], static_cast<std::uint16_t>(bids), static_cast<std::uint16_t>(n - bids),
            snapshot ? MsgType::Snapshot : MsgType::Delta, i, 0, 0};
    ex.on_market(*m);
    shown[i] = fresh;
  }
  void print(InstrId i) {
    auto m = std::make_unique<MdMsg>();
    const bool sell = below(2) != 0;
    m->h = {now, now, 0, 1, 0, MsgType::Trade, i, static_cast<std::uint8_t>(sell ? kFlagAggressorSell : 0), 0};
    m->levels[0] = {mid[i] + (sell ? -1 : 1) * static_cast<Ticks>(below(4)), 1 + below(30)};
    const Lots before = ex.volume(i).maker;
    ex.on_market(*m);
    if (ex.config().cap_through_fills) CHECK(ex.volume(i).maker - before <= m->levels[0].qty);
  }
  void act() {
    OrderRequest o;
    o.id = ++next_id;
    o.instr = static_cast<InstrId>(below(2));
    o.side = below(2) ? Side::Buy : Side::Sell;
    o.tif = static_cast<Tif>(below(4));
    o.px = mid[o.instr] + static_cast<Ticks>(below(9)) - 4;
    o.qty = 1 + below(25);
    o.reduce_only = below(8) == 0;
    if (ex.send(o, now)) orders[o.id].req = o;
    if (below(3) == 0) ex.cancel(1 + below(static_cast<std::uint32_t>(next_id)), o.instr, now);
    if (below(200) == 0) ex.cancel_all(now);
  }
  void consume(const ExecReport& r) {
    REQUIRE(orders.count(r.id) + (r.type == ExecType::CancelReject) > 0);
    if (r.type == ExecType::CancelReject) return;
    Tracked& o = orders[r.id];
    CHECK((r.side == o.req.side));
    CHECK(r.instr == o.req.instr);
    if (r.type == ExecType::Ack) { o.acked = true; return; }
    if (r.type == ExecType::Reject) { CHECK_FALSE(o.acked); o.terminal = true; return; }
    if (r.type == ExecType::Cancelled) { CHECK(r.cum_qty == o.cum); o.terminal = true; return; }
    if (!seen.insert(r.exec_id).second) return;  // duplicate fill
    CHECK(o.acked);
    CHECK_FALSE(o.terminal);
    o.cum += r.last_qty;
    position[r.instr] += sign(r.side) * r.last_qty;
    CHECK(r.last_qty > 0);
    CHECK(r.cum_qty == o.cum);
    CHECK(o.cum <= o.req.qty);
    if (!o.req.reduce_only) CHECK(r.leaves_qty == o.req.qty - o.cum);
    if (r.maker) CHECK(r.last_px == o.req.px);
    else CHECK(r.last_px * sign(r.side) <= o.req.px * sign(r.side));
    CHECK(r.fee == doctest::Approx(specs[r.instr].notional(r.last_px, r.last_qty) * (r.maker ? 2.0 : 5.5) * 1e-4).epsilon(1e-12));
    CHECK(r.recv_ns >= r.exch_ns);
    if (r.leaves_qty == 0) o.terminal = true;
  }
  void run(int steps) {
    for (int k = 0; k < steps; ++k) {
      now += 1 + below(10 * kMilli / 1000) * 1000;
      const auto i = static_cast<InstrId>(below(2));
      switch (below(6)) {
        case 0: mid[i] += static_cast<Ticks>(below(3)) - 1; publish(i, false); break;
        case 1: publish(i, below(20) == 0); break;
        case 2: case 3: print(i); break;
        default: act();
      }
      Nanos last = 0;
      while (const ExecReport* r = ex.peek_report()) {
        if (r->recv_ns > now) break;
        CHECK(r->recv_ns >= last);
        last = r->recv_ns;
        const ExecReport copy = *r;
        ex.pop_report();
        consume(copy);
      }
    }
    now += kSecond;  // settle what is in flight
    for (InstrId i = 0; i < 2; ++i) publish(i, false);
    ex.advance(now);
    while (const ExecReport* r = ex.peek_report()) { const ExecReport copy = *r; ex.pop_report(); consume(copy); }
  }
};

}  // namespace

TEST_CASE("fuzz: orders, fills, fees and positions reconcile with the venue") {
  for (std::uint64_t seed = 1; seed <= 12; ++seed) {
    CAPTURE(seed);
    SimConfig c = config(3 * kMs, 2 * kMs);
    c.seed = seed;
    c.order_latency.jitter_median = c.ack_latency.jitter_median = 1 * kMs;
    c.order_latency.jitter_sigma = c.ack_latency.jitter_sigma = 0.8;
    c.cancel_ahead_frac = static_cast<double>(seed % 3) / 2;
    c.cap_through_fills = seed % 2 == 0;
    c.faults.reject_prob = 0.02;
    c.faults.duplicate_report_prob = seed % 4 == 0 ? 0.2 : 0.0;
    Fuzz f(c, seed);
    f.run(6000);
    std::size_t open = 0;
    Lots traded = 0;
    for (const auto& [id, o] : f.orders) {
      CHECK((o.acked || o.terminal));
      open += o.terminal ? 0 : 1;
      traded += o.cum;
    }
    CHECK(f.ex.venue_open_orders() == open);
    for (InstrId i = 0; i < 2; ++i) CHECK(f.ex.venue_position(i) == f.position[i]);
    CHECK(traded == f.ex.volume(0).maker + f.ex.volume(0).taker + f.ex.volume(1).maker + f.ex.volume(1).taker);
    CHECK(f.ex.stats().maker_fills > 100);  // the scenario exercises what it claims to
    CHECK(f.ex.stats().taker_fills > 100);
    CHECK(f.ex.stats().cancels > 100);
  }
}

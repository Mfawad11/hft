// Feature engine and feature_dump. Expected values are computed by hand or by brute-force reference
// implementations that share no code with the engine.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <new>
#include <random>

#define HFT_FEATURE_DUMP_AS_LIBRARY
#include "../../apps/feature_dump.cpp"

// Counts heap allocations so a test can show that the per-message path makes none.
static std::atomic<std::uint64_t> g_allocations{0};
[[gnu::noinline]] void* operator new(std::size_t n) {
  ++g_allocations;
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void* p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using namespace hft;
using doctest::Approx;

namespace {

constexpr Nanos kT0 = 1'800'000'000LL * kSecond;  // on a whole second

MdMsg book_msg(MsgType type, std::uint64_t seq, Nanos t, const std::vector<Level>& bids, const std::vector<Level>& asks) {
  MdMsg m{};
  m.h = {t, t, seq, static_cast<std::uint16_t>(bids.size()), static_cast<std::uint16_t>(asks.size()), type, 0, 0, 0};
  std::copy(bids.begin(), bids.end(), m.levels);
  std::copy(asks.begin(), asks.end(), m.levels + bids.size());
  return m;
}
MdMsg trade_msg(Nanos t, Ticks px, std::uint32_t qty, Side aggressor, bool rpi = false) {
  MdMsg m{};
  const auto flags = static_cast<std::uint8_t>((aggressor == Side::Sell ? kFlagAggressorSell : 0) | (rpi ? kFlagRpi : 0));
  m.h = {t, t, 0, 1, 0, MsgType::Trade, 0, flags, 0};
  m.levels[0] = {px, qty};
  return m;
}

const InstrumentSpec kOwn = InstrumentSpec::make("OWN", 0.0001, 1);
const InstrumentSpec kLead = InstrumentSpec::make("LEAD", 0.1, 0.001);

// Engine plus the books that feed it. Every book is sent as a full snapshot: the engine compares
// states, so how the book got there is irrelevant to it.
struct Rig {
  explicit Rig(FeatureConfig cfg = {}, bool leader = false) : fe(cfg, kOwn, leader ? &kLead : nullptr) {}
  void book(Nanos t, const std::vector<Level>& bids, const std::vector<Level>& asks) {
    own.apply(book_msg(MsgType::Snapshot, ++seq, t, bids, asks));
    fe.on_book(own, t);
  }
  void quote(Nanos t, Ticks bid, Ticks ask, std::uint32_t qb = 10, std::uint32_t qa = 10) { book(t, {{bid, qb}}, {{ask, qa}}); }
  void trade(Nanos t, Ticks px, std::uint32_t qty, Side s, bool rpi = false) { fe.on_trade(trade_msg(t, px, qty, s, rpi)); }
  void lead_quote(Nanos t, Ticks bid, Ticks ask) {
    lead.apply(book_msg(MsgType::Bbo, 0, t, {{bid, 5}}, {{ask, 5}}));
    fe.on_leader_book(lead);
  }
  void lead_trade(Nanos t, Ticks px, std::uint32_t qty, Side s, bool rpi = false) { fe.on_leader_trade(trade_msg(t, px, qty, s, rpi)); }
  double operator()(F f, Nanos t) { return fe.snapshot(t)[f]; }

  FeatureEngine fe;
  L2Book own, lead;
  std::uint64_t seq = 0;
};

}  // namespace

TEST_CASE("book shape features match hand computation") {
  Rig r;
  r.book(kT0, {{100, 30}, {99, 10}}, {{102, 10}, {103, 50}});
  CHECK(r(F::SpreadTicks, kT0) == 2);
  CHECK(r(F::ImbL1, kT0) == Approx(0.5));                            // (30-10)/40
  CHECK(r(F::ImbL5, kT0) == Approx(-0.2));                           // (40-60)/100
  CHECK(r(F::MicroDevBps, kT0) == Approx(0.5 / 101 * 1e4));          // micro (102*30+100*10)/40 = 101.5
  const double cb = (30 * 1 + 10 * 2) / 40.0, ca = (10 * 1 + 50 * 2) / 60.0;
  CHECK(r(F::CentroidSkew, kT0) == Approx((ca - cb) / (ca + cb)));
  CHECK(r(F::DepthRatio, kT0) == Approx(1));
  CHECK(r(F::SpreadRatio, kT0) == Approx(1));
}

TEST_CASE("imbalance uses 5 levels and the centroid 20") {
  Rig r;
  std::vector<Level> bids, asks;
  for (int i = 0; i < 30; ++i) {
    bids.push_back({1000 - i, i < 5 ? 10u : 1000u});
    asks.push_back({1001 + i, i < 5 ? 30u : (i < 20 ? 7u : 100000u)});
  }
  r.book(kT0, bids, asks);
  CHECK(r(F::ImbL5, kT0) == Approx((50.0 - 150.0) / 200.0));
  double qb = 0, mb = 0, qa = 0, ma = 0;
  for (int i = 0; i < 20; ++i) {
    const double b = i < 5 ? 10 : 1000, a = i < 5 ? 30 : 7;
    qb += b; mb += b * (i + 0.5);
    qa += a; ma += a * (i + 0.5);
  }
  CHECK(r(F::CentroidSkew, kT0) == Approx((ma / qa - mb / qb) / (ma / qa + mb / qb)));
}

TEST_CASE("L1 order flow imbalance follows Cont-Kukanov-Stoikov through price changes") {
  Rig r;
  double expected = 0;
  const auto step = [&](Ticks bid, std::uint32_t qb, Ticks ask, std::uint32_t qa, double e) {
    r.quote(kT0, bid, ask, qb, qa);  // same timestamp: no decay, normaliser = current touch depth
    expected += e;
    CHECK(r(F::Ofi1s, kT0) == Approx(expected / (0.5 * (qb + qa))));
    CHECK(r(F::Ofi10s, kT0) == Approx(expected / (0.5 * (qb + qa))));
  };
  step(100, 30, 102, 10, 0);    // first book: nothing to compare with
  step(100, 50, 102, 10, +20);  // bid size added
  step(100, 50, 102, 4, +6);    // ask size removed
  step(101, 7, 102, 4, +7);     // bid improves: its whole size is new demand
  step(100, 50, 102, 4, -7);    // bid falls back: the size that stood there is gone
  step(100, 50, 103, 50, +4);   // ask retreats: its old size is gone
  step(100, 50, 102, 8, -8);    // ask improves: new supply
}

TEST_CASE("multi-level order flow compares level by level") {
  Rig r;
  r.book(kT0, {{100, 30}, {99, 10}}, {{102, 10}, {103, 50}});
  // New best bid at 101. Level 1: 101 > 100 -> +7. Level 2: 100 > 99 -> +30. Level 3: 99 > none -> +10.
  r.book(kT0, {{101, 7}, {100, 30}, {99, 10}}, {{102, 10}, {103, 50}});
  CHECK(r(F::Mlofi5s, kT0) == Approx(47 / (0.5 * (47 + 60))));
  // Second ask level loses 20: supply falls, so +20.
  r.book(kT0, {{101, 7}, {100, 30}, {99, 10}}, {{102, 10}, {103, 30}});
  CHECK(r(F::Mlofi5s, kT0) == Approx(67 / (0.5 * (47 + 40))));
  // Best ask disappears. Level 1: 103 worse than 102 -> -(-10). Level 2: none worse than 103 -> -(-30).
  r.book(kT0, {{101, 7}, {100, 30}, {99, 10}}, {{103, 30}});
  CHECK(r(F::Mlofi5s, kT0) == Approx(107 / (0.5 * (47 + 30))));
}

TEST_CASE("migration counts redistribution behind an unchanged touch and nothing else") {
  Rig r;
  r.book(kT0, {{100, 10}, {99, 10}}, {{102, 10}, {103, 10}});  // mid 101: ca = cb = 1.5
  r.book(kT0, {{100, 10}, {99, 10}}, {{102, 10}, {105, 10}});  // ca = (1+4)/2 = 2.5
  CHECK(r(F::Migration5s, kT0) == Approx(1.0 / (2.5 + 1.5)));  // asks retreat: upward pressure
  r.book(kT0, {{100, 10}, {98, 10}}, {{102, 10}, {105, 10}});  // cb = (1+3)/2 = 2: bids retreat
  CHECK(r(F::Migration5s, kT0) == Approx(1.0 / 4.0 - 0.5 / 4.5));
  const double before = r(F::Migration5s, kT0);
  r.book(kT0, {{101, 10}, {98, 10}}, {{102, 10}, {105, 10}});  // the touch moves: not migration
  CHECK(r(F::Migration5s, kT0) == Approx(before));
  CHECK(r(F::Migration5s, kT0 + 5 * kSecond) == Approx(before * std::exp(-1.0)));
}

TEST_CASE("trade flow: sign, decay, rate and RPI exclusion") {
  Rig r;
  r.quote(kT0, 100, 102, 40, 60);  // touch depth 50 per side, constant
  r.trade(kT0, 102, 100, Side::Buy);
  CHECK(r(F::Tfi1s, kT0) == Approx(2));
  CHECK(r(F::Tfi1s, kT0 + kSecond) == Approx(2 * std::exp(-1.0)));
  CHECK(r(F::Tfi10s, kT0 + kSecond) == Approx(2 * std::exp(-0.1)));
  r.trade(kT0 + kSecond, 100, 25, Side::Sell);
  CHECK(r(F::Tfi1s, kT0 + kSecond) == Approx(2 * std::exp(-1.0) - 0.5));
  r.trade(kT0 + kSecond, 101, 5000, Side::Buy, true);
  CHECK(r(F::Tfi1s, kT0 + kSecond) == Approx(2 * std::exp(-1.0) - 0.5));
  CHECK(r(F::LogTradeRate, kT0 + kSecond) == Approx(std::log1p((std::exp(-0.1) + 1) / 10)));

  Rig steady;
  steady.quote(kT0, 100, 102);
  for (int i = 0; i < 2000; ++i) steady.trade(kT0 + i * 50 * kMilli, 102, 1, i % 2 ? Side::Buy : Side::Sell);
  CHECK(std::expm1(steady(F::LogTradeRate, kT0 + 1999 * 50 * kMilli)) == Approx(20).epsilon(0.01));  // 20 trades/s
}

TEST_CASE("time-weighted means equal the exact integral under irregular sampling") {
  std::mt19937_64 rng(7);
  Rig r;
  struct Segment { double start, touch, depth, spread; };
  std::vector<Segment> path;
  const auto mean = [&](double now, double tau, auto field) {
    double num = 0;
    for (std::size_t i = 0; i < path.size(); ++i) {
      const double end = i + 1 < path.size() ? path[i + 1].start : now;
      num += field(path[i]) * (std::exp(-(now - end) / tau) - std::exp(-(now - path[i].start) / tau));
    }
    return num / (1 - std::exp(-(now - path[0].start) / tau));
  };
  double t = 0, flow = 0;
  for (int i = 0; i < 500; ++i) {
    const auto qb = static_cast<std::uint32_t>(1 + rng() % 100), qa = static_cast<std::uint32_t>(1 + rng() % 100),
               deep = static_cast<std::uint32_t>(1 + rng() % 500);
    const Ticks ask = 101 + static_cast<Ticks>(rng() % 4);
    r.book(kT0 + static_cast<Nanos>(t * 1e9), {{100, qb}, {99, deep}}, {{ask, qa}});
    path.push_back({t, 0.5 * (qb + qa), 0.5 * (qb + deep + qa), static_cast<double>(ask - 100)});
    if (i % 5 == 0) { r.trade(kT0 + static_cast<Nanos>(t * 1e9), 100, 10, Side::Buy); flow = 10; } else flow = 0;
    const double gap = static_cast<double>(rng() % 5'000'000'000ull) * 1e-9;  // up to 5 s
    const double now = t + gap * 0.7;
    if (now > 0 && flow > 0) {
      const Nanos at = kT0 + static_cast<Nanos>(now * 1e9);
      const Segment& s = path.back();
      CHECK(r(F::DepthRatio, at) == Approx(s.depth / mean(now, 600, [](auto& x) { return x.depth; })).epsilon(1e-7));
      CHECK(r(F::SpreadRatio, at) == Approx(s.spread / mean(now, 600, [](auto& x) { return x.spread; })).epsilon(1e-7));
      // ratio of two features with the same numerator isolates the 60 s touch depth normaliser
      const double touch60 = mean(now, 60, [](auto& x) { return x.touch; });
      static double tfi10 = 0, last = 0;
      tfi10 = (i == 0 ? 0 : tfi10 * std::exp(-(t - last) / 10)) + 10;
      last = t;
      CHECK(r(F::Tfi10s, at) == Approx(tfi10 * std::exp(-(now - t) / 10) / touch60).epsilon(1e-7));
    }
    t += gap;
  }
}

TEST_CASE("volatility is the decayed mean of squared returns on whole seconds") {
  Rig r;
  std::mt19937_64 rng(11);
  Ticks bid = 10000;
  std::vector<double> sq;
  double grid_mid = bid + 0.5;
  r.quote(kT0, bid, bid + 1);
  for (int s = 1; s <= 200; ++s) {
    if (s % 7 != 0) {  // some seconds without any update
      bid += static_cast<Ticks>(rng() % 5) - 2;
      r.quote(kT0 + s * kSecond - 300 * kMilli, bid, bid + 1);
    }
    const double mid = bid + 0.5, ret = (mid / grid_mid - 1) * 1e4;
    sq.push_back(ret * ret);
    grid_mid = mid;
  }
  const auto ewm = [&](double tau) {
    double num = 0, den = 0;
    for (const double x : sq) { const double a = std::exp(-1 / tau); num = a * num + (1 - a) * x; den = a * den + (1 - a); }
    return std::sqrt(num / den);
  };
  const Nanos now = kT0 + 200 * kSecond + 100 * kMilli;
  CHECK(r(F::VolFastBps, now) == Approx(ewm(30)));
  CHECK(r(F::VolRatio, now) == Approx(ewm(30) / ewm(600)));
  Rig flat;
  flat.quote(kT0, 100, 101);
  CHECK(flat(F::VolRatio, kT0 + 50 * kSecond) == 1);  // no movement at all: neutral, not NaN
}

TEST_CASE("returns use the price known at the start of the window") {
  Rig r;
  r.quote(kT0, 999, 1001);
  r.quote(kT0 + 500 * kMilli, 1000, 1002);
  CHECK(r(F::Ret1sBps, kT0 + 999 * kMilli) == 0);  // no history that far back
  CHECK(r(F::Ret1sBps, kT0 + 1499 * kMilli) == Approx(10));
  CHECK(r(F::Ret1sBps, kT0 + 1500 * kMilli) == 0);
  CHECK(r(F::Ret10sBps, kT0 + 10'499 * kMilli) == Approx(10));
  CHECK(r(F::Ret10sBps, kT0 + 10'500 * kMilli) == 0);
}

TEST_CASE("price history never returns a price from after the requested time") {
  std::mt19937_64 rng(3);
  detail::PriceHistory h;
  std::vector<std::pair<Nanos, double>> truth;
  std::uint64_t hint = 0;
  Nanos t = kT0;
  for (int i = 0; i < 20000; ++i) {
    t += static_cast<Nanos>(rng() % (rng() % 10 ? 4 * kMilli : 200 * kMilli));
    truth.emplace_back(t, static_cast<double>(1000 + rng() % 1000));
    h.push(t, truth.back().second);
    const Nanos q = t - static_cast<Nanos>(rng() % (10 * kSecond));
    const double got = h.at(q, hint);
    if (q < truth.front().first) { CHECK(got == 0); continue; }
    auto it = std::upper_bound(truth.begin(), truth.end(), q, [](Nanos x, auto& p) { return x < p.first; });
    bool match = false;  // the price prevailing at some moment in [q - 10 ms, q]
    while (it != truth.begin()) {
      --it;
      if (it->second == got) { match = true; break; }
      if (it->first < q - 10 * kMilli) break;
    }
    REQUIRE(match);
  }
}

TEST_CASE("leader price: newest of trade and mid, RPI ignored, stale quotes ignored") {
  Rig r({}, true);
  r.quote(kT0, 1000, 1002);
  r.lead_quote(kT0, 9999, 10001);
  r.lead_trade(kT0 + 2 * kSecond, 10010, 1, Side::Buy);
  CHECK(r(F::LeaderRet1sBps, kT0 + 2 * kSecond) == Approx(10));
  r.lead_quote(kT0 + 1900 * kMilli, 9989, 9991);  // published later but older than the trade
  CHECK(r(F::LeaderRet1sBps, kT0 + 2 * kSecond) == Approx(10));
  r.lead_trade(kT0 + 2100 * kMilli, 20000, 1, Side::Buy, true);
  CHECK(r(F::LeaderRet1sBps, kT0 + 2100 * kMilli) == Approx(10));
  r.lead_quote(kT0 + 2200 * kMilli, 10019, 10021);
  CHECK(r(F::LeaderRet1sBps, kT0 + 2200 * kMilli) == Approx(20));
  CHECK(r(F::LeaderRet10sBps, kT0 + 12'100 * kMilli) == Approx((10020.0 / 10010.0 - 1) * 1e4));
}

TEST_CASE("leader flow is normalised by the exact mean of its absolute value") {
  Rig r({}, true);
  r.quote(kT0, 1000, 1002);
  r.lead_trade(kT0, 10000, 3, Side::Buy);
  r.lead_trade(kT0 + 2 * kSecond, 10000, 5, Side::Sell);
  const double at2 = 3 * std::exp(-2.0) - 5;
  const double now = 5.0;  // seconds
  // integrate |S| numerically with the 600 s kernel
  double num = 0;
  const double dx = 1e-4;
  for (double x = dx / 2; x < now; x += dx) num += std::abs(x < 2 ? 3 * std::exp(-x) : at2 * std::exp(-(x - 2))) * std::exp(-(now - x) / 600) / 600 * dx;
  const double mean_abs = num / (1 - std::exp(-now / 600));
  CHECK(r(F::LeaderTfi1s, kT0 + 5 * kSecond) == Approx(at2 * std::exp(-3.0) / mean_abs).epsilon(1e-5));
}

TEST_CASE("dislocation appears when the leader moves, fades with its time constant, closes when we follow") {
  for (const double beta : {1.0, 0.5}) {
    FeatureConfig cfg;
    cfg.beta = beta;
    Rig r(cfg, true);
    const double run_in = 120;
    for (int i = 0; i <= 1200; ++i) {
      r.quote(kT0 + i * 100 * kMilli, 10000, 10002);
      r.lead_quote(kT0 + i * 100 * kMilli, 99999, 100001);
    }
    const Nanos jump = kT0 + 120 * kSecond;
    CHECK(r(F::Disloc60s, jump) == Approx(0).epsilon(1e-9));
    r.lead_quote(jump, 100099, 100101);  // +10 bps
    const double d = beta * std::log(100100.0 / 100000.0) * 1e4;
    CHECK(r(F::Disloc60s, jump) == Approx(d));
    CHECK(r(F::Disloc600s, jump) == Approx(d));
    for (int i = 1; i <= 300; ++i) {
      r.quote(jump + i * 100 * kMilli, 10000, 10002);
      r.lead_quote(jump + i * 100 * kMilli, 100099, 100101);
    }
    const auto left = [&](double tau) { return d * (std::exp(-30 / tau) - std::exp(-(run_in + 30) / tau)) / (1 - std::exp(-(run_in + 30) / tau)); };
    const Nanos now = jump + 30 * kSecond;
    CHECK(r(F::Disloc60s, now) == Approx(left(60)).epsilon(1e-6));
    CHECK(r(F::Disloc600s, now) == Approx(left(600)).epsilon(1e-6));
    if (beta == 1.0) {
      const double before = r(F::Disloc600s, now);
      r.quote(now, 10010, 10012);  // we follow by the same 10 bps
      CHECK(r(F::Disloc600s, now) == Approx(before - std::log(10011.0 / 10001.0) * 1e4).epsilon(1e-6));
      CHECK(std::abs(r(F::Disloc600s, now)) < 3);
    }
  }
}

TEST_CASE("validity: warm-up, gaps and silence") {
  FeatureConfig cfg;
  cfg.warmup = 60 * kSecond;
  cfg.leader_silence = 5 * kSecond;
  Rig r(cfg, true);
  Nanos t = kT0;
  const auto run = [&](int seconds) {
    for (int i = 0; i < seconds * 10; ++i) {
      t += 100 * kMilli;
      r.quote(t, 1000, 1002, 10 + i % 3, 10);
      r.lead_quote(t, 9999, 10001);
    }
  };
  CHECK_FALSE(r.fe.snapshot(t).valid);
  run(59);
  CHECK_FALSE(r.fe.snapshot(t).valid);
  run(2);
  CHECK(r.fe.snapshot(t).valid);

  SUBCASE("a sequence gap re-warms the short windows only") {
    r.own.invalidate();
    r.fe.on_book(r.own, t);
    CHECK_FALSE(r.fe.snapshot(t).valid);
    t += 400 * kMilli;
    r.quote(t, 1010, 1012, 500, 10);
    CHECK(r(F::Ofi10s, t) == 0);     // the jump across the hole is not order flow
    CHECK(r(F::Ret10sBps, t) == 0);  // nor a return
    CHECK(r(F::SpreadRatio, t) == Approx(1));
    run(29);
    CHECK_FALSE(r.fe.snapshot(t).valid);
    run(2);
    CHECK(r.fe.snapshot(t).valid);
  }
  SUBCASE("a long gap restarts the warm-up") {
    r.fe.on_gap();
    t += 200 * kSecond;
    run(59);
    CHECK_FALSE(r.fe.snapshot(t).valid);
    run(2);
    CHECK(r.fe.snapshot(t).valid);
  }
  SUBCASE("a silent leader invalidates, and the basis is not averaged over the silence") {
    for (int i = 0; i < 60; ++i) { t += 100 * kMilli; r.quote(t, 1000, 1002); }
    CHECK_FALSE(r.fe.snapshot(t).valid);
    for (int i = 0; i < 500; ++i) { t += 100 * kMilli; r.quote(t, 1000, 1002); }
    r.lead_quote(t, 10098, 10102);  // the leader returns 1% higher
    CHECK(r(F::Disloc60s, t) == Approx(std::log(1.01) * 1e4).epsilon(1e-3));
    CHECK_FALSE(r.fe.snapshot(t).valid);
    run(31);
    CHECK(r.fe.snapshot(t).valid);
  }
  SUBCASE("an explicit leader disconnect invalidates at once") {
    r.fe.on_leader_gap();
    CHECK_FALSE(r.fe.snapshot(t).valid);
  }
  SUBCASE("own silence invalidates") {
    CHECK(r.fe.snapshot(t + 4 * kSecond).valid);
    CHECK_FALSE(r.fe.snapshot(t + 11 * kSecond).valid);
  }
  SUBCASE("reset forgets everything") {
    r.fe.reset();
    CHECK_FALSE(r.fe.snapshot(t).valid);
    run(59);
    CHECK_FALSE(r.fe.snapshot(t).valid);
  }
}

TEST_CASE("late messages never run time backwards") {
  Rig r({}, true);
  r.quote(kT0, 1000, 1002);
  r.trade(kT0 + kSecond, 1002, 10, Side::Buy);
  const double now = r(F::Tfi1s, kT0 + kSecond);
  r.quote(kT0 + 900 * kMilli, 1000, 1002);             // older than the trade already seen
  CHECK(r(F::Tfi1s, kT0 + kSecond) == Approx(now));    // neither decayed twice nor inflated
  CHECK(r(F::Tfi1s, kT0 + 500 * kMilli) == Approx(now));  // reading in the past clamps too
  r.trade(kT0 + 800 * kMilli, 1002, 10, Side::Buy);
  CHECK(r(F::Tfi1s, kT0 + kSecond) == Approx(2 * now));
}

namespace {

// A random market for the property tests, optionally seen in a mirror: prices reflected around a
// base that is large compared with the moves, sides and aggressors swapped. Returns and logs are not
// exactly antisymmetric under reflection; with moves of 1e-4 of the price the error is second order.
class RandomMarket {
 public:
  static constexpr Ticks kBase = 1'000'000, kLeadBase = 5'000'000;
  RandomMarket(std::uint64_t seed, bool mirrored) : rng_(seed), mirror_(mirrored) {
    for (int i = 1; i <= 25; ++i) { bids_[kBase - i] = size(); asks_[kBase + i] = size(); }
  }
  // Advances by one event; returns the exchange time.
  Nanos step(Rig& r) {
    t_ += static_cast<Nanos>(rng_() % (80 * kMilli));
    const auto kind = rng_() % 10;
    if (kind < 5) {
      for (int k = static_cast<int>(rng_() % 4); k >= 0; --k) mutate();
      if (rng_() % 12 == 0) shift(static_cast<Ticks>(rng_() % 41) - 20);
      std::vector<Level> b, a;
      for (auto& [p, q] : bids_) b.push_back({p, q});
      for (auto& [p, q] : asks_) a.push_back({p, q});
      if (mirror_) { for (auto* v : {&b, &a}) for (Level& l : *v) l.px = 2 * kBase - l.px; std::swap(a, b); }
      r.book(t_, b, a);
    } else if (kind < 7) {
      const Side s = rng_() % 2 ? Side::Buy : Side::Sell;
      const Ticks px = s == Side::Buy ? asks_.begin()->first : bids_.rbegin()->first;
      const auto q = static_cast<std::uint32_t>(1 + rng_() % 50);
      r.trade(t_, mirror_ ? 2 * kBase - px : px, q, mirror_ ? opposite(s) : s, rng_() % 8 == 0);
    } else {
      lead_ += static_cast<Ticks>(rng_() % 41) - 20;
      const Ticks px = mirror_ ? 2 * kLeadBase - lead_ : lead_;
      const Side s = rng_() % 2 ? Side::Buy : Side::Sell;
      if (kind == 7) r.lead_quote(t_, px - 1, px + 1);
      else r.lead_trade(t_, px, static_cast<std::uint32_t>(1 + rng_() % 9), mirror_ ? opposite(s) : s);
    }
    return t_;
  }

 private:
  std::uint32_t size() { return static_cast<std::uint32_t>(1 + rng_() % 1000); }
  void shift(Ticks by) {  // the whole market jumps; bounded so that the mirror stays accurate
    if (std::abs(bids_.rbegin()->first + by - kBase) > 200) by = -by;
    for (auto* side : {&bids_, &asks_}) {
      std::map<Ticks, std::uint32_t> moved;
      for (auto& [p, q] : *side) moved[p + by] = q;
      side->swap(moved);
    }
  }
  void mutate() {
    const bool bid = rng_() % 2;
    auto& side = bid ? bids_ : asks_;
    const Ticks best_bid = bids_.rbegin()->first, best_ask = asks_.begin()->first;
    const Ticks off = static_cast<Ticks>(rng_() % 22) - 1;  // -1: improve on the touch
    const Ticks px = bid ? best_bid - off : best_ask + off;
    if ((bid && px >= best_ask) || (!bid && px <= best_bid)) return;
    if (rng_() % 3 == 0 && side.size() > 8) side.erase(px);
    else side[px] = size();
  }
  std::mt19937_64 rng_;
  bool mirror_;
  std::map<Ticks, std::uint32_t> bids_, asks_;
  Ticks lead_ = kLeadBase;
  Nanos t_ = kT0;
};

FeatureConfig quick() {
  FeatureConfig c;
  c.warmup = c.rewarm = 10 * kSecond;
  return c;
}

}  // namespace

TEST_CASE("parity: mirroring the market flips odd features and leaves even ones unchanged") {
  std::array<double, kNumFeatures> largest{};
  for (std::uint64_t seed = 1; seed <= 8; ++seed) {
    auto a = std::make_unique<Rig>(quick(), true), b = std::make_unique<Rig>(quick(), true);
    RandomMarket plain(seed, false), mirrored(seed, true);
    for (int i = 0; i < 6000; ++i) {
      const Nanos t = plain.step(*a);
      REQUIRE(mirrored.step(*b) == t);
      if (i % 17) continue;
      const FeatureVector &x = a->fe.snapshot(t + i % 5 * 10 * kMilli), &y = b->fe.snapshot(t + i % 5 * 10 * kMilli);
      REQUIRE(x.valid == y.valid);
      for (std::size_t k = 0; k < kNumFeatures; ++k) {
        const double want = kFeatureParity[k] == Parity::Odd ? -x.v[k] : x.v[k];
        INFO("feature ", std::string(kFeatureNames[k]), " seed ", seed, " step ", i);
        REQUIRE(std::abs(y.v[k] - want) <= 1e-3 * std::abs(want) + 5e-4);
        largest[k] = std::max(largest[k], std::abs(want));
      }
    }
  }
  for (std::size_t k = 0; k < kNumFeatures; ++k) {  // the property must not hold merely because a feature is always 0
    INFO("feature ", std::string(kFeatureNames[k]));
    CHECK(largest[k] > 0.05);
  }
}

TEST_CASE("causality: reading never changes state and later messages never change earlier values") {
  auto often = std::make_unique<Rig>(quick(), true), once = std::make_unique<Rig>(quick(), true);
  RandomMarket m1(42, false), m2(42, false);
  std::mt19937_64 rng(9);
  std::vector<std::pair<Nanos, FeatureVector>> seen;
  for (int i = 0; i < 5000; ++i) {
    const Nanos t = m1.step(*often);
    seen.emplace_back(t, often->fe.snapshot(t));
    for (int k = 0; k < 3; ++k) often->fe.snapshot(t + static_cast<Nanos>(rng() % (20 * kSecond)) - 5 * kSecond);
  }
  for (int i = 0; i < 5000; ++i) {
    const Nanos t = m2.step(*once);
    if (i % 250 != 249) continue;  // read rarely: values must be bit-identical all the same
    const FeatureVector& f = once->fe.snapshot(t);
    REQUIRE(t == seen[static_cast<std::size_t>(i)].first);
    REQUIRE(f.v == seen[static_cast<std::size_t>(i)].second.v);
    REQUIRE(f.valid == seen[static_cast<std::size_t>(i)].second.valid);
  }
}

TEST_CASE("the message path does not allocate") {
  auto r = std::make_unique<Rig>(quick(), true);
  const MdMsg book1 = book_msg(MsgType::Snapshot, 1, kT0, {{100, 5}, {99, 4}}, {{101, 5}, {103, 9}});
  MdMsg trade = trade_msg(kT0, 101, 5, Side::Buy);
  r->own.apply(book1);
  r->lead.apply(book1);
  double sink = 0;
  const std::uint64_t before = g_allocations.load();
  for (int i = 1; i < 5000; ++i) {
    const Nanos t = kT0 + i * 50 * kMilli;
    trade.h.exch_ns = t;
    r->fe.on_book(r->own, t);
    r->fe.on_trade(trade);
    r->fe.on_leader_book(r->lead);
    r->fe.on_leader_trade(trade);
    sink += r->fe.snapshot(t)[F::Tfi1s];
  }
  CHECK(g_allocations.load() == before);
  CHECK(sink > 0);
}

TEST_CASE("configuration") {
  const Config c = Config::parse("[features]\nbeta = 1.2\nbeta_ADAUSDT = 0.9\nwarmup_s = 300\n");
  CHECK(FeatureConfig::from_config(c, "ADAUSDT").beta == 0.9);
  CHECK(FeatureConfig::from_config(c, "DOGEUSDT").beta == 1.2);
  CHECK(FeatureConfig::from_config(c, "DOGEUSDT").warmup == 300 * kSecond);
  CHECK_NOTHROW(c.check_all_used());
  CHECK_THROWS(FeatureConfig::from_config(Config::parse("[features]\nrewarm_s = 5\n"), "X"));
  CHECK_THROWS(FeatureConfig::from_config(Config::parse("[features]\nwarmup_s = 20\n"), "X"));
  CHECK_THROWS(FeatureEngine(FeatureConfig{}, kOwn, &kOwn));
}

// ---- feature_dump ------------------------------------------------------------------------------

namespace {

struct TempDir {
  std::filesystem::path path;
  TempDir() : path(std::filesystem::temp_directory_path() / ("hft_features_" + std::to_string(::getpid()))) { std::filesystem::create_directories(path); }
  ~TempDir() { std::filesystem::remove_all(path); }
  std::string operator/(const std::string& f) const { return (path / f).string(); }
};

// Writes a pair of logs; messages with exchange time after `twist` differ between variants.
void write_logs(const std::string& own_path, const std::string& lead_path, Nanos twist, int variant) {
  std::mt19937_64 rng(5);
  EventLogWriter own(own_path, kOwn), lead(lead_path, kLead);
  std::uint64_t seq = 0;
  Nanos t = kT0;
  for (int i = 0; i < 4000; ++i) {
    t += static_cast<Nanos>(rng() % (40 * kMilli));
    const int shift = t > twist ? variant * 50 : 0;
    const auto q = static_cast<std::uint32_t>(1 + rng() % 90);
    const Ticks px = 5000 + static_cast<Ticks>(rng() % 5) + shift;
    MdMsg m = i % 3 == 2 && i > 3 ? trade_msg(t, px, q, rng() % 2 ? Side::Buy : Side::Sell)
                                  : book_msg(MsgType::Snapshot, ++seq, t, {{px, q}, {px - 1, 50}}, {{px + 1, 40}, {px + 2, 60}});
    if (m.is_book()) m.h.pub_ns = t + 30 * kMilli;  // published after execution, like the archive
    (i % 2 ? own : lead).write(m);
  }
  own.finalise();
  lead.finalise();
}

std::vector<dump::Row> dump_rows(const TempDir& d, const std::string& own, const std::string& lead, Nanos latency, Nanos grid) {
  dump::Options o;
  o.symbol = "OWN";
  o.leader = "LEAD";
  o.out = d / "rows.f64";
  o.files = {lead, own};
  o.grid = grid;
  o.feed_latency = latency;
  o.features = quick();
  const dump::Summary s = dump::run(o);
  std::vector<dump::Row> rows(s.rows);
  std::FILE* f = std::fopen(o.out.c_str(), "rb");
  REQUIRE(f);
  REQUIRE(std::fread(rows.data(), sizeof(dump::Row), rows.size(), f) == rows.size());
  REQUIRE(std::fgetc(f) == EOF);
  std::fclose(f);
  return rows;
}

bool same(const dump::Row& a, const dump::Row& b) {  // bitwise: NaN equals NaN
  return std::memcmp(&a.bid, &b.bid, sizeof(dump::Row) - sizeof a.ts_ns) == 0;
}

}  // namespace

TEST_CASE("feature_dump: rows depend only on messages available at their timestamp") {
  const TempDir d;
  const Nanos twist = kT0 + 40 * kSecond;
  write_logs(d / "a.evt", d / "al.evt", twist, 0);
  write_logs(d / "b.evt", d / "bl.evt", twist, 1);
  const Nanos grid = 100 * kMilli;
  const auto a = dump_rows(d, d / "a.evt", d / "al.evt", 0, grid), b = dump_rows(d, d / "b.evt", d / "bl.evt", 0, grid);
  REQUIRE(a.size() == b.size());
  bool differs_after = false;
  int valid = 0;
  for (std::size_t i = 0; i < a.size(); ++i) {
    REQUIRE(a[i].ts_ns == b[i].ts_ns);
    if (i) REQUIRE(a[i].ts_ns == a[i - 1].ts_ns + grid);
    if (a[i].ts_ns <= twist) REQUIRE(same(a[i], b[i]));
    else differs_after |= !same(a[i], b[i]);
    valid += a[i].valid == 1.0;
  }
  CHECK(differs_after);
  CHECK(valid > 100);

  // Latency of k grid steps is exactly the same table stamped k steps later.
  const auto late = dump_rows(d, d / "a.evt", d / "al.evt", 3 * grid, grid);
  REQUIRE(late.size() == a.size());
  for (std::size_t i = 0; i < a.size(); ++i) {
    REQUIRE(late[i].ts_ns == a[i].ts_ns + 3 * grid);
    REQUIRE(same(late[i], a[i]));
  }
}

TEST_CASE("feature_dump: a message available exactly at the grid time is in the row, one later is not") {
  const TempDir d;
  const auto mid_at = [&](Nanos published) {
    EventLogWriter own(d / "o.evt", kOwn), lead(d / "l.evt", kLead);
    own.write(book_msg(MsgType::Snapshot, 1, kT0, {{100, 1}}, {{102, 1}}));
    MdMsg second = book_msg(MsgType::Snapshot, 2, kT0 + 900 * kMilli, {{110, 1}}, {{112, 1}});
    second.h.pub_ns = published;
    own.write(second);
    own.write(book_msg(MsgType::Snapshot, 3, kT0 + 5 * kSecond, {{110, 1}}, {{112, 1}}));
    lead.write(book_msg(MsgType::Snapshot, 1, kT0, {{100, 1}}, {{102, 1}}));
    own.finalise();
    lead.finalise();
    return dump_rows(d, d / "o.evt", d / "l.evt", 0, kSecond).at(1).mid / kOwn.tick_size;
  };
  CHECK(mid_at(kT0 + kSecond) == Approx(111));
  CHECK(mid_at(kT0 + kSecond + 1) == Approx(101));
}

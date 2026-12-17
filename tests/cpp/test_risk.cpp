// Independent risk engine: every limit at and beyond its boundary, fail-closed behaviour, the kill
// switch, report handling, reconciliation, and a randomised run against an independent venue model.
//
// Units used throughout: mid 10000 ticks of 0.01 = 100 USDT, lot 1. One lot is 100 USDT, one tick 1 bp.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <sstream>

#include "hft/risk/risk_engine.hpp"

using namespace hft;

static std::size_t g_allocations = 0;
void* operator new(std::size_t n) {
  ++g_allocations;
  if (void* p = std::malloc(n ? n : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

constexpr Nanos kNoon = 20'000 * kDay + kDay / 2;
constexpr auto kOk = RiskReject::None;

RiskLimits roomy() {
  RiskLimits l;
  l.max_order_notional = 1e5;
  l.max_position_notional = 2e5;
  l.max_gross_exposure = 5e5;
  l.max_leverage = 1;
  l.max_daily_loss = 1e5;
  l.soft_drawdown = 0.2;
  l.max_drawdown = 0.4;
  l.max_orders_per_s = 1000;
  l.order_burst = 1000;
  l.max_open_orders = 64;
  l.strategy_max_notional = 5e5;
  l.strategy_max_daily_loss = 1e5;
  l.price_band_bps = 500;
  l.max_spread_bps = 50;
  l.max_slippage_bps = 100;
  l.max_data_age = 2 * kSecond;
  l.max_feed_delay = 3 * kSecond;
  l.max_vol_bps = 20;
  l.max_tick_to_order = kMilli;
  l.latency_breaches = 3;
  l.reject_storm_count = 5;
  l.reject_storm_window = 10 * kSecond;
  l.breaker_cooldown = kSecond;
  l.inflight_grace = 2 * kSecond;
  return l;
}

struct Rig {
  std::vector<InstrumentSpec> specs{InstrumentSpec::make("AAA", 0.01, 1), InstrumentSpec::make("BBB", 0.01, 1), InstrumentSpec::make("CCC", 0.01, 1)};
  RiskEngine e;
  Nanos now = kNoon;
  OrderId last = 0;
  std::uint64_t exec = 0;

  explicit Rig(const std::function<void(RiskLimits&)>& tweak = {}, double capital = 1e6, bool ready = true) : e(tuned(tweak), specs, capital) {
    if (!ready) return;
    e.on_connectivity(true, true, now);
    refresh();
    REQUIRE(e.arm(snapshot(), now));
    now += 1;  // a fill stamped at the snapshot's own time would already be part of it
  }
  static RiskLimits tuned(const std::function<void(RiskLimits&)>& tweak) {
    RiskLimits l = roomy();
    if (tweak) tweak(l);
    return l;
  }
  void book(InstrId i, Ticks bid, Ticks ask, Nanos exch = 0) {
    auto m = std::make_unique<MdMsg>();
    m->h = {exch ? exch : now, 0, 1, 1, 1, MsgType::Snapshot, i, 0, 0};
    m->levels[0] = {bid, 1};
    m->levels[1] = {ask, 1};
    L2Book b;
    b.apply(*m);
    e.on_book(i, b, now);
  }
  void refresh() {
    for (InstrId i = 0; i < 3; ++i) {
      book(i, 9999, 10001);
      e.on_volatility(i, 1);
    }
  }
  OrderRequest order(Side s, Lots qty, Ticks px = 10000, Tif tif = Tif::PostOnly, InstrId i = 0, StrategyId strat = 0, bool reduce = false) {
    OrderRequest o;
    o.id = last + 1;
    o.instr = i;
    o.side = s;
    o.tif = tif;
    o.strategy = strat;
    o.reduce_only = reduce;
    o.px = px;
    o.qty = qty;
    o.decision_ns = now;
    return o;
  }
  RiskReject submit(const OrderRequest& o) {
    const RiskReject r = e.check_and_reserve(o, now);
    if (r == kOk) last = o.id;
    return r;
  }
  RiskReject buy(Lots q, InstrId i = 0, StrategyId s = 0) { return submit(order(Side::Buy, q, 10000, Tif::PostOnly, i, s)); }
  RiskReject sell(Lots q, InstrId i = 0, StrategyId s = 0) { return submit(order(Side::Sell, q, 10000, Tif::PostOnly, i, s)); }

  ExecReport report(OrderId id, ExecType t, Side s, InstrId i = 0, Lots cum = 0) {
    ExecReport r;
    r.id = id;
    r.instr = i;
    r.side = s;
    r.type = t;
    r.cum_qty = cum;
    r.exch_ns = r.recv_ns = now;
    return r;
  }
  ExecReport fill_report(OrderId id, Side s, Lots qty, Lots cum, Lots leaves, Ticks px = 10000, double fee = 0, InstrId i = 0) {
    ExecReport r = report(id, ExecType::Fill, s, i, cum);
    r.exec_id = ++exec;
    r.last_px = px;
    r.last_qty = qty;
    r.leaves_qty = leaves;
    r.fee = fee;
    return r;
  }
  // Approves and completely fills an order.
  void trade(Side s, Lots qty, Ticks px = 10000, double fee = 0, InstrId i = 0, StrategyId strat = 0) {
    REQUIRE(submit(order(s, qty, 10000, Tif::PostOnly, i, strat)) == kOk);
    now += kMilli;
    e.on_exec(fill_report(last, s, qty, qty, 0, px, fee, i));
  }
  AccountSnapshot snapshot() {
    AccountSnapshot s;
    s.exch_ns = s.recv_ns = now;
    s.complete = true;
    for (InstrId i = 0; i < 3; ++i) s.position[i] = e.position(i);
    return s;
  }
  void wait(Nanos d) {
    now += d;
    e.on_timer(now);
  }
};

}  // namespace

// ------------------------------------------------------------------ configuration

TEST_CASE("shipped default limits load, and every single key is required") {
  std::ifstream in(std::string(HFT_SOURCE_DIR) + "/configs/risk_default.ini");
  REQUIRE(in);
  std::stringstream ss;
  ss << in.rdbuf();
  const std::string text = ss.str();
  const Config good = Config::parse(text);
  const RiskLimits l = RiskLimits::from_config(good);
  CHECK_NOTHROW(good.check_all_used());  // and nothing in the file is ignored
  CHECK(l.max_leverage <= 1);
  CHECK_FALSE(l.allow_leverage);
  CHECK_FALSE(l.flatten_on_halt);

  std::istringstream lines(good.canonical());
  int keys = 0;
  for (std::string line; std::getline(lines, line); ++keys) {
    const std::string key = line.substr(0, line.find('='));
    Config c;
    std::istringstream again(good.canonical());
    for (std::string other; std::getline(again, other);)
      if (other != line) c.set(other.substr(0, other.find('=')), other.substr(other.find('=') + 1));
    INFO(key);
    CHECK_THROWS(RiskLimits::from_config(c));
    for (const char* bad : {"nan", "inf", "-1", "0", "", "ten"}) {
      Config d = good;
      d.set(key, bad);
      CHECK_THROWS(RiskLimits::from_config(d));
    }
  }
  CHECK(keys == 26);
}

TEST_CASE("incoherent limits are refused, also when built in code") {
  auto refused = [](const std::function<void(RiskLimits&)>& tweak) {
    RiskLimits l = roomy();
    tweak(l);
    const std::vector<InstrumentSpec> s{InstrumentSpec::make("AAA", 0.01, 1)};
    CHECK_THROWS_AS(RiskEngine(l, s, 1e6), std::invalid_argument);
  };
  CHECK_NOTHROW(roomy().validate());
  refused([](auto& l) { l.soft_drawdown = l.max_drawdown; });
  refused([](auto& l) { l.max_drawdown = 1; });
  refused([](auto& l) { l.max_order_notional = l.max_position_notional * 2; });
  refused([](auto& l) { l.max_position_notional = l.max_gross_exposure * 2; });
  refused([](auto& l) { l.strategy_max_notional = l.max_gross_exposure * 2; });
  refused([](auto& l) { l.strategy_max_daily_loss = l.max_daily_loss * 2; });
  refused([](auto& l) { l.max_slippage_bps = l.price_band_bps * 2; });
  refused([](auto& l) { l.max_leverage = 1.5; });  // leverage needs a second, explicit switch
  refused([](auto& l) { l.max_open_orders = AccountSnapshot::kMaxOpen + 1; });
  refused([](auto& l) { l.max_vol_bps = std::nan(""); });
  RiskLimits l = roomy();
  l.max_leverage = 1.5;
  l.allow_leverage = true;
  CHECK_NOTHROW(l.validate());
  const std::vector<InstrumentSpec> s{InstrumentSpec::make("AAA", 0.01, 1)};
  for (const double capital : {0.0, -1.0, std::nan(""), HUGE_VAL}) CHECK_THROWS(RiskEngine(roomy(), s, capital));
  CHECK_THROWS(RiskEngine(roomy(), std::span<const InstrumentSpec>{}, 1e6));
}

// ------------------------------------------------------------------ fail closed

TEST_CASE("nothing passes until every input is known") {
  Rig r({}, 1e6, false);
  CHECK(r.e.state() == RiskState::Disarmed);
  CHECK(r.buy(1) == RiskReject::NotArmed);
  AccountSnapshot incomplete = r.snapshot();
  incomplete.complete = false;
  CHECK_FALSE(r.e.arm(incomplete, r.now));
  REQUIRE(r.e.arm(r.snapshot(), r.now));
  CHECK_FALSE(r.e.arm(r.snapshot(), r.now));  // arming is a transition, not a resync
  CHECK(r.buy(1) == RiskReject::Connectivity);
  r.e.on_connectivity(true, false, r.now);
  CHECK(r.buy(1) == RiskReject::Connectivity);
  r.e.on_connectivity(true, true, r.now);
  CHECK(r.buy(1) == RiskReject::NoMark);
  r.book(0, 9999, 10001);
  CHECK(r.buy(1) == RiskReject::Volatility);
  r.e.on_volatility(0, std::nan(""));
  CHECK(r.buy(1) == RiskReject::Volatility);
  r.wait(0);
  r.e.on_volatility(0, 1);
  r.now += kSecond;
  CHECK(r.buy(1) == kOk);
  CHECK(r.e.approved() == 1);
  CHECK(r.e.rejects(RiskReject::Connectivity) == 2);
}

TEST_CASE("malformed orders") {
  Rig r;
  auto bad = [&](const std::function<void(OrderRequest&)>& f) {
    OrderRequest o = r.order(Side::Buy, 1);
    f(o);
    CHECK(r.e.check_and_reserve(o, r.now) == RiskReject::InvalidOrder);
  };
  bad([](auto& o) { o.qty = 0; });
  bad([](auto& o) { o.qty = -5; });
  bad([](auto& o) { o.px = 0; });
  bad([](auto& o) { o.px = -1; });
  bad([](auto& o) { o.instr = 3; });
  bad([](auto& o) { o.strategy = kMaxStrategies; });
  bad([](auto& o) { o.side = static_cast<Side>(2); });
  bad([](auto& o) { o.tif = static_cast<Tif>(9); });
  bad([](auto& o) { o.id = 0; });
  OrderRequest o = r.order(Side::Buy, 1);
  REQUIRE(r.submit(o) == kOk);
  CHECK(r.e.check_and_reserve(o, r.now) == RiskReject::InvalidOrder);  // the same id twice
  OrderRequest huge = r.order(Side::Buy, std::numeric_limits<Lots>::max());
  CHECK(r.e.check_and_reserve(huge, r.now) == RiskReject::MaxOrderNotional);  // no integer overflow
}

// ------------------------------------------------------------------ size limits

TEST_CASE("order notional") {
  Rig r([](auto& l) { l.max_order_notional = 10'000; });
  CHECK(r.buy(101) == RiskReject::MaxOrderNotional);
  CHECK(r.buy(100) == kOk);
  // A sell below mid may execute at mid or better, so it is valued at mid.
  CHECK(r.submit(r.order(Side::Sell, 101, 9950)) == RiskReject::MaxOrderNotional);
}

TEST_CASE("position notional counts outstanding orders on each side separately") {
  Rig r([](auto& l) { l.max_position_notional = 2e4; l.max_order_notional = 2e4; });
  CHECK(r.buy(150) == kOk);
  CHECK(r.buy(51) == RiskReject::MaxPosition);
  CHECK(r.buy(50) == kOk);
  CHECK(r.sell(200) == kOk);  // the other side has its own worst case
  CHECK(r.sell(1) == RiskReject::MaxPosition);
  r.e.on_exec(r.fill_report(1, Side::Buy, 150, 150, 0));
  CHECK(r.e.position(0) == 150);
  CHECK(r.buy(1) == RiskReject::MaxPosition);  // unchanged by the fill: 150 held + 50 resting
  CHECK(r.sell(151) == RiskReject::MaxPosition);
  CHECK(r.sell(150) == kOk);  // long 150: selling 350 in total reaches exactly -200
}

TEST_CASE("gross exposure across instruments") {
  Rig r([](auto& l) { l.max_position_notional = 2e4; l.max_gross_exposure = 3e4; l.strategy_max_notional = 3e4; l.max_order_notional = 2e4; });
  CHECK(r.buy(200, 0) == kOk);
  CHECK(r.sell(101, 1) == RiskReject::MaxGrossExposure);
  CHECK(r.sell(100, 1) == kOk);
  CHECK(r.e.worst_case_exposure() == doctest::Approx(3e4));
  CHECK(r.sell(1, 2) == RiskReject::MaxGrossExposure);
  CHECK(r.sell(200, 0) == kOk);  // the opposite side does not raise the worst case
}

TEST_CASE("leverage is measured against current equity") {
  Rig r({}, 25'000);
  CHECK(r.buy(251) == RiskReject::MaxLeverage);
  CHECK(r.buy(250) == kOk);
  r.e.on_exec(r.fill_report(1, Side::Buy, 250, 250, 0, 10000, 100));  // fee of 100: equity 24,900
  CHECK(r.e.equity() == doctest::Approx(24'900));
  CHECK(r.sell(499) == kOk);  // to -249 lots = 24,900
  CHECK(r.sell(1) == kOk);  // -250 is no worse than the 250 already held, which stays allowed
  CHECK(r.sell(1) == RiskReject::MaxLeverage);
}

TEST_CASE("a price move past a limit blocks growth, not reduction") {
  Rig r([](auto& l) { l.max_position_notional = 1e4; l.max_gross_exposure = 1e4; l.strategy_max_notional = 1e4; l.max_order_notional = 1e4; });
  r.trade(Side::Buy, 100);
  r.book(0, 10099, 10101);  // position is now worth 10,100
  CHECK(r.submit(r.order(Side::Buy, 1, 10100)) == RiskReject::MaxPosition);
  CHECK(r.submit(r.order(Side::Sell, 90, 10100)) == kOk);
}

TEST_CASE("open orders") {
  Rig r([](auto& l) { l.max_open_orders = 3; });
  for (int i = 0; i < 3; ++i) CHECK(r.buy(1) == kOk);
  CHECK(r.buy(1) == RiskReject::MaxOpenOrders);
  r.e.on_exec(r.report(2, ExecType::Cancelled, Side::Buy));
  CHECK(r.e.open_orders() == 2);
  CHECK(r.buy(1) == kOk);
}

TEST_CASE("order rate: burst, then exactly the sustained rate") {
  Rig r([](auto& l) { l.order_burst = 3; l.max_orders_per_s = 10; });
  for (int i = 0; i < 3; ++i) CHECK(r.buy(1) == kOk);
  CHECK(r.buy(1) == RiskReject::RateLimit);
  r.now += 100 * kMilli - 1;
  CHECK(r.buy(1) == RiskReject::RateLimit);
  r.now += 1;
  CHECK(r.buy(1) == kOk);
  CHECK(r.buy(1) == RiskReject::RateLimit);
  r.now += kSecond;  // refills to the burst size, not beyond
  CHECK(r.sell(1, 5) == RiskReject::InvalidOrder);  // rejected orders cost nothing
  for (int i = 0; i < 3; ++i) CHECK(r.buy(1) == kOk);
  CHECK(r.buy(1) == RiskReject::RateLimit);
}

// ------------------------------------------------------------------ per strategy

TEST_CASE("strategy capital") {
  Rig r([](auto& l) { l.strategy_max_notional = 1e4; });
  CHECK(r.buy(60, 0, 1) == kOk);
  CHECK(r.sell(41, 1, 1) == RiskReject::StrategyCapital);
  CHECK(r.sell(40, 1, 1) == kOk);
  CHECK(r.buy(1, 2, 1) == RiskReject::StrategyCapital);
  CHECK(r.buy(100, 2, 2) == kOk);  // another strategy has its own allowance
}

TEST_CASE("strategies working opposite sides share one inventory") {
  Rig r([](auto& l) { l.strategy_max_notional = 1e4; });
  for (int k = 0; k < 20; ++k) {  // would deadlock after one round if offsetting books accumulated
    r.trade(Side::Buy, 80, 10000, 0, 0, 1);
    CHECK(r.e.strategy_position(1, 0) == 80);
    r.trade(Side::Sell, 80, 10010, 0, 0, 2);
    CHECK(r.e.strategy_position(1, 0) == 0);
    CHECK(r.e.strategy_position(2, 0) == 0);
  }
  CHECK(r.e.position(0) == 0);
  CHECK(r.e.strategy_pnl(1) == doctest::Approx(20 * 80 * 0.10));  // realised when strategy 2 closed it
  CHECK(r.e.strategy_pnl(2) == doctest::Approx(0));
}

TEST_CASE("a losing strategy is suspended alone, until the next UTC day") {
  Rig r([](auto& l) { l.strategy_max_daily_loss = 100; });
  r.trade(Side::Buy, 100, 10000, 0, 0, 1);
  r.trade(Side::Buy, 10, 10000, 0, 0, 2);
  r.book(0, 9899, 9901);  // strategy 1 loses exactly 100
  CHECK_FALSE(r.e.strategy_suspended(1));
  r.book(0, 9898, 9900);
  CHECK(r.e.strategy_suspended(1));
  CHECK_FALSE(r.e.strategy_suspended(2));
  CHECK(r.e.state() == RiskState::Normal);
  CHECK(r.e.cancel_all_required());
  CHECK(r.submit(r.order(Side::Buy, 1, 9899, Tif::PostOnly, 0, 1)) == RiskReject::StrategySuspended);
  CHECK(r.submit(r.order(Side::Sell, 50, 9899, Tif::PostOnly, 0, 1)) == kOk);  // it may still get out
  CHECK(r.submit(r.order(Side::Buy, 1, 9899, Tif::PostOnly, 0, 2)) == kOk);
  r.now = kNoon + kDay;
  r.refresh();
  r.now += kSecond;
  r.refresh();
  CHECK_FALSE(r.e.strategy_suspended(1));
  CHECK(r.buy(1, 0, 1) == kOk);
}

TEST_CASE("an operator can resume a suspended strategy") {
  Rig r([](auto& l) { l.strategy_max_daily_loss = 100; });
  r.trade(Side::Buy, 100, 10000, 101, 0, 1);  // the fee alone breaks the limit
  REQUIRE(r.e.strategy_suspended(1));
  r.e.resume_strategy(1, r.now);
  CHECK_FALSE(r.e.strategy_suspended(1));
  r.wait(kMilli);
  CHECK_FALSE(r.e.strategy_suspended(1));  // measured from the resumption
}

// ------------------------------------------------------------------ losses

TEST_CASE("daily loss halts beyond the limit, counting fees and funding") {
  Rig r([](auto& l) { l.max_daily_loss = 100; l.strategy_max_daily_loss = 100; });
  r.trade(Side::Buy, 50, 10000, 20);
  r.e.on_funding(0, 30);
  r.book(0, 9899, 9901);  // 20 + 30 + 50 = 100
  CHECK(r.e.daily_loss() == doctest::Approx(100));
  CHECK(r.e.state() == RiskState::Normal);
  r.book(0, 9898, 9901);
  CHECK(r.e.state() == RiskState::Halted);
  CHECK(r.e.kill_reason() == KillReason::DailyLoss);
  CHECK(r.e.cancel_all_required());
}

TEST_CASE("the daily baseline moves at UTC midnight") {
  Rig r([](auto& l) { l.max_daily_loss = 100; l.strategy_max_daily_loss = 100; });
  r.trade(Side::Buy, 10, 10000, 90);
  CHECK(r.e.daily_loss() == doctest::Approx(90));
  r.now = kNoon + kDay / 2 - 1;
  r.e.on_timer(r.now);
  CHECK(r.e.daily_loss() == doctest::Approx(90));
  r.wait(1);
  CHECK(r.e.daily_loss() == 0);
  r.e.on_funding(0, 90);
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("soft drawdown: reduce only, then recovery after the cool-down") {
  Rig r([](auto& l) { l.soft_drawdown = 0.01; l.max_drawdown = 0.02; l.max_leverage = 1; }, 10'000);
  r.trade(Side::Buy, 100);
  REQUIRE(r.buy(0) == RiskReject::InvalidOrder);
  r.book(0, 9899, 9901);  // exactly 1 %
  CHECK(r.e.drawdown() == doctest::Approx(0.01));
  CHECK(r.e.state() == RiskState::Normal);
  r.book(0, 9898, 9900);
  CHECK(r.e.state() == RiskState::ReduceOnly);
  CHECK(r.e.cancel_all_required());
  CHECK(r.submit(r.order(Side::Buy, 1, 9899)) == RiskReject::ReduceOnly);
  CHECK(r.submit(r.order(Side::Sell, 101, 9899)) == RiskReject::ReduceOnly);  // would flip
  CHECK(r.submit(r.order(Side::Sell, 60, 9899)) == kOk);
  r.book(0, 9999, 10001);
  CHECK(r.e.state() == RiskState::ReduceOnly);
  r.now += kSecond;
  r.book(0, 9999, 10001);
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("hard drawdown is measured from the equity peak") {
  Rig r([](auto& l) { l.soft_drawdown = 0.01; l.max_drawdown = 0.02; }, 10'000);
  r.trade(Side::Buy, 90);
  r.book(0, 10999, 11001);  // +900: peak 10,900
  CHECK(r.e.peak_equity() == doctest::Approx(10'900));
  r.book(0, 10758, 10760);  // -216.9: 1.99 %
  CHECK(r.e.state() == RiskState::ReduceOnly);
  r.book(0, 10756, 10758);  // -218.7: 2.006 %
  CHECK(r.e.state() == RiskState::Halted);
  CHECK(r.e.kill_reason() == KillReason::Drawdown);
  CHECK(r.e.equity() > 10'000);  // still in profit overall
}

TEST_CASE("loss baselines survive a restart on the same day only") {
  auto fresh = [] { return std::make_unique<Rig>([](auto& l) { l.max_daily_loss = 100; l.strategy_max_daily_loss = 100; }, 9'950, false); };
  auto a = fresh();
  a->e.restore_baselines(10'051, 10'051, a->now);  // lost 101 before the crash
  a->e.arm(a->snapshot(), a->now);
  CHECK(a->e.state() == RiskState::Halted);
  CHECK(a->e.kill_reason() == KillReason::DailyLoss);
  auto b = fresh();
  b->e.restore_baselines(10'051, 10'051, b->now - kDay);
  CHECK(b->e.arm(b->snapshot(), b->now));
  CHECK(b->e.daily_loss() == 0);
  CHECK(b->e.peak_equity() == 10'051);
  CHECK_THROWS(b->e.restore_baselines(1, 1, b->now));  // too late
}

// ------------------------------------------------------------------ price sanity

TEST_CASE("price band around mid, both directions") {
  Rig r([](auto& l) { l.price_band_bps = 100; });
  CHECK(r.submit(r.order(Side::Buy, 1, 9900)) == kOk);
  CHECK(r.submit(r.order(Side::Buy, 1, 9899)) == RiskReject::PriceBand);
  CHECK(r.submit(r.order(Side::Sell, 1, 10100)) == kOk);
  CHECK(r.submit(r.order(Side::Sell, 1, 10101)) == RiskReject::PriceBand);
}

TEST_CASE("slippage beyond the opposite touch") {
  Rig r([](auto& l) { l.max_slippage_bps = 10; });  // touch is 9999 / 10001
  for (const Tif t : {Tif::Ioc, Tif::Fok, Tif::Gtc}) {
    CHECK(r.submit(r.order(Side::Buy, 1, 10011, t)) == kOk);
    CHECK(r.submit(r.order(Side::Buy, 1, 10012, t)) == RiskReject::MaxSlippage);
    CHECK(r.submit(r.order(Side::Sell, 1, 9989, t)) == kOk);
    CHECK(r.submit(r.order(Side::Sell, 1, 9988, t)) == RiskReject::MaxSlippage);
  }
}

TEST_CASE("spread limit stops new risk only") {
  Rig r([](auto& l) { l.max_spread_bps = 50; });
  r.trade(Side::Buy, 10);
  r.book(0, 9975, 10025);
  CHECK(r.buy(1) == kOk);
  r.book(0, 9974, 10026);
  CHECK(r.buy(1) == RiskReject::MaxSpread);
  CHECK(r.sell(10) == kOk);
}

// ------------------------------------------------------------------ data and breakers

TEST_CASE("stale data: boundary, cool-down, cancel request") {
  Rig r;
  r.trade(Side::Buy, 10);
  REQUIRE(r.buy(1) == kOk);
  const Nanos seen = r.now;
  r.book(0, 9999, 10001);
  r.now = seen + 2 * kSecond;
  CHECK(r.buy(1) == kOk);
  CHECK_FALSE(r.e.is_stale(0));
  r.now += 1;
  CHECK(r.buy(1) == RiskReject::StaleData);
  CHECK(r.sell(1) == RiskReject::StaleData);  // reducing needs a price too
  CHECK_FALSE(r.e.cancel_required(0));
  r.e.on_timer(r.now);
  CHECK(r.e.cancel_required(0));
  CHECK_FALSE(r.e.cancel_required(0));  // consumed
  r.e.on_timer(r.now);
  CHECK_FALSE(r.e.cancel_all_required());  // not repeated for the same outage
  r.book(0, 9999, 10001);
  CHECK(r.buy(1) == RiskReject::StaleData);
  r.now += kSecond - 1;
  CHECK(r.buy(1) == RiskReject::StaleData);
  r.now += 1;
  CHECK(r.buy(1) == kOk);
}

TEST_CASE("a delayed feed is stale even when messages keep arriving") {
  Rig r;
  r.book(0, 9999, 10001, r.now - 3 * kSecond);
  CHECK(r.buy(1) == kOk);
  r.book(0, 9999, 10001, r.now - 3 * kSecond - 1);
  CHECK(r.buy(1) == RiskReject::StaleData);
  CHECK(r.e.cancel_required(0));
  r.book(0, 9999, 10001);
  r.now += kSecond;
  CHECK(r.buy(1) == kOk);
}

TEST_CASE("an invalid book removes the mark") {
  Rig r;
  REQUIRE(r.buy(1) == kOk);
  r.e.on_book(0, L2Book{}, r.now);
  CHECK(r.buy(1) == RiskReject::NoMark);
  CHECK(r.e.cancel_all_required());  // picks up the instrument-level request too
  // The order still working there could fill at an unknown value, so nothing may be added anywhere ...
  CHECK(r.buy(1, 1) == RiskReject::StaleData);
  r.e.on_exec(r.report(1, ExecType::Cancelled, Side::Buy));
  CHECK(r.buy(1, 1) == kOk);  // ... until it is gone: flat instruments without a mark do not matter
}

TEST_CASE("new risk anywhere needs fresh marks for everything we hold") {
  Rig r;
  r.trade(Side::Buy, 10, 10000, 0, 1);
  r.now += 2 * kSecond + 1;
  r.book(0, 9999, 10001);
  r.now += kSecond;
  r.book(0, 9999, 10001);
  CHECK(r.buy(1, 0) == RiskReject::StaleData);
  r.book(1, 9999, 10001);
  r.now += kSecond;
  CHECK(r.buy(1, 0) == kOk);
}

TEST_CASE("volatility breaker") {
  Rig r;
  r.trade(Side::Buy, 10);
  REQUIRE(r.buy(1) == kOk);
  r.e.on_volatility(0, 20);
  CHECK(r.buy(1) == kOk);
  r.e.on_volatility(0, 20.1);
  CHECK(r.buy(1) == RiskReject::Volatility);
  CHECK(r.sell(1) == kOk);  // not new risk
  CHECK(r.buy(1, 1) == kOk);
  CHECK(r.e.cancel_required(0));
  r.e.on_volatility(0, 5);
  CHECK(r.buy(1) == RiskReject::Volatility);
  r.now += kSecond;
  CHECK(r.buy(1) == kOk);
  for (const double v : {std::nan(""), -1.0, HUGE_VAL}) {
    r.e.on_volatility(0, v);
    CHECK(r.buy(1) == RiskReject::Volatility);
  }
}

TEST_CASE("latency breaker ignores isolated spikes, trips on sustained ones") {
  Rig r;
  r.trade(Side::Buy, 10);
  for (int k = 0; k < 50; ++k) {
    r.e.on_tick_to_order(5 * kMilli, r.now);
    r.e.on_tick_to_order(kMilli, r.now);
  }
  CHECK(r.buy(1) == kOk);
  r.e.on_tick_to_order(kMilli + 1, r.now);
  r.e.on_tick_to_order(kMilli + 1, r.now);
  CHECK(r.buy(1) == kOk);
  r.e.on_tick_to_order(-1, r.now);  // a negative latency is a broken clock
  CHECK(r.buy(1) == RiskReject::Latency);
  CHECK(r.sell(1) == kOk);
  CHECK(r.e.cancel_all_required());
  r.now += kSecond;
  CHECK(r.buy(1) == kOk);
}

TEST_CASE("connectivity breaker blocks everything and cancels on both edges") {
  Rig r;
  r.trade(Side::Buy, 10);
  CHECK_FALSE(r.e.cancel_all_required());  // the first connection is not an incident
  r.e.on_connectivity(true, false, r.now);
  CHECK(r.sell(1) == RiskReject::Connectivity);
  CHECK(r.e.cancel_all_required());
  r.e.on_connectivity(true, true, r.now);
  CHECK(r.e.cancel_all_required());
  CHECK(r.sell(1) == RiskReject::Connectivity);
  r.now += kSecond;
  CHECK(r.sell(1) == kOk);
}

TEST_CASE("reject storm") {
  Rig r;
  auto reject = [&](VenueReason why) {
    REQUIRE(r.buy(1) == kOk);
    ExecReport x = r.report(r.last, ExecType::Reject, Side::Buy);
    x.reason = why;
    r.e.on_exec(x);
    r.e.on_exec(x);  // a duplicate does not count twice
  };
  for (int k = 0; k < 50; ++k) reject(VenueReason::PostOnlyWouldCross);  // part of normal quoting
  for (int k = 0; k < 4; ++k) reject(VenueReason::InsufficientMargin);
  r.now += 10 * kSecond + 1;
  r.refresh();
  r.now += kSecond;
  r.refresh();
  reject(VenueReason::Other);
  CHECK(r.e.state() == RiskState::Normal);  // the earlier four have left the window
  for (int k = 0; k < 4; ++k) reject(VenueReason::RateLimited);
  CHECK(r.e.state() == RiskState::Halted);
  CHECK(r.e.kill_reason() == KillReason::RejectStorm);
}

// ------------------------------------------------------------------ reduce only

TEST_CASE("reduce-only orders can never flip the position") {
  Rig r;
  auto reduce = [&](Side s, Lots q) { return r.submit(r.order(s, q, 10000, Tif::PostOnly, 0, 0, true)); };
  CHECK(reduce(Side::Sell, 1) == RiskReject::ReduceOnly);  // flat
  r.trade(Side::Buy, 100);
  CHECK(reduce(Side::Buy, 1) == RiskReject::ReduceOnly);
  CHECK(reduce(Side::Sell, 101) == RiskReject::ReduceOnly);
  CHECK(reduce(Side::Sell, 60) == kOk);
  CHECK(reduce(Side::Sell, 41) == RiskReject::ReduceOnly);  // 60 are already working
  CHECK(r.sell(10) == kOk);                                 // an ordinary sell counts as well
  CHECK(reduce(Side::Sell, 31) == RiskReject::ReduceOnly);
  CHECK(reduce(Side::Sell, 30) == kOk);
}

// ------------------------------------------------------------------ kill switch

TEST_CASE("the kill switch latches until an operator re-arms") {
  Rig r;
  r.trade(Side::Buy, 100);
  REQUIRE(r.sell(10) == kOk);
  r.e.kill(KillReason::Manual, r.now);
  r.e.kill(KillReason::DailyLoss, r.now);
  CHECK(r.e.kill_reason() == KillReason::Manual);  // the first cause is kept
  CHECK(r.sell(10) == RiskReject::Halted);
  CHECK(r.submit(r.order(Side::Sell, 10, 10000, Tif::Ioc, 0, 0, true)) == RiskReject::Halted);
  CHECK(r.e.cancel_all_required());
  CHECK_FALSE(r.e.cancel_all_required());
  r.wait(kSecond);
  CHECK(r.e.cancel_all_required());  // repeated while orders are still open
  r.e.on_exec(r.report(2, ExecType::Cancelled, Side::Sell));
  r.wait(kSecond);
  CHECK_FALSE(r.e.cancel_all_required());

  r.now += 100 * kSecond;
  r.refresh();
  r.now += kSecond;
  r.refresh();
  CHECK(r.sell(10) == RiskReject::Halted);
  CHECK_FALSE(r.e.arm(r.snapshot(), r.now));
  CHECK_FALSE(r.e.rearm_after_halt(r.snapshot(), "  ", r.now));
  AccountSnapshot s = r.snapshot();
  s.complete = false;
  CHECK_FALSE(r.e.rearm_after_halt(s, "checked by ops", r.now));
  CHECK(r.e.rearm_after_halt(r.snapshot(), "checked by ops", r.now));
  CHECK(r.e.operator_note() == "checked by ops");
  CHECK(r.e.state() == RiskState::Normal);
  CHECK(r.e.position(0) == 100);
  CHECK(r.e.strategy_position(RiskEngine::kUnattributed, 0) == 100);
  CHECK(r.sell(10) == kOk);
}

TEST_CASE("re-arming after a daily loss waits for the next day") {
  Rig r([](auto& l) { l.max_daily_loss = 100; l.strategy_max_daily_loss = 100; });
  r.trade(Side::Buy, 1, 10000, 101);
  REQUIRE(r.e.state() == RiskState::Halted);
  CHECK_FALSE(r.e.rearm_after_halt(r.snapshot(), "please", r.now));
  r.now = kNoon + kDay;
  r.refresh();
  r.now += kSecond;
  r.refresh();
  CHECK(r.e.rearm_after_halt(r.snapshot(), "new day", r.now));
  CHECK(r.e.equity() == doctest::Approx(1e6 - 101));  // accounting continues
}

TEST_CASE("re-arming after a drawdown measures from the accepted level") {
  Rig r([](auto& l) { l.soft_drawdown = 0.01; l.max_drawdown = 0.02; }, 10'000);
  r.trade(Side::Buy, 1, 10000, 201);
  REQUIRE(r.e.kill_reason() == KillReason::Drawdown);
  REQUIRE(r.e.rearm_after_halt(r.snapshot(), "accepted", r.now));
  CHECK(r.e.drawdown() == 0);
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("flatten on halt: only aggressive, strictly reducing, fully checked orders") {
  Rig r([](auto& l) { l.flatten_on_halt = true; l.max_slippage_bps = 10; l.price_band_bps = 100; l.max_order_notional = 8'000; l.order_burst = 4; l.max_orders_per_s = 1; });
  r.trade(Side::Buy, 80);
  r.trade(Side::Buy, 20);
  CHECK_FALSE(r.e.flatten_allowed());  // not halted
  r.e.kill(KillReason::DailyLoss, r.now);
  REQUIRE(r.e.flatten_allowed());
  auto flatten = [&](Lots q, Tif t = Tif::Ioc, bool reduce = true, Side s = Side::Sell, Ticks px = 9999) { return r.submit(r.order(s, q, px, t, 0, 0, reduce)); };

  CHECK(flatten(10, Tif::PostOnly) == RiskReject::Halted);
  CHECK(flatten(10, Tif::Gtc) == RiskReject::Halted);
  CHECK(flatten(10, Tif::Ioc, false) == RiskReject::Halted);  // reducing, but not declared so to the venue
  CHECK(flatten(10, Tif::Ioc, true, Side::Buy, 10001) == RiskReject::ReduceOnly);
  CHECK(r.sell(10) == RiskReject::Halted);
  CHECK(flatten(10, Tif::Ioc, true, Side::Sell, 9988) == RiskReject::MaxSlippage);
  CHECK(flatten(10, Tif::Fok, true, Side::Sell, 9800) == RiskReject::PriceBand);
  CHECK(flatten(81) == RiskReject::MaxOrderNotional);  // large positions leave in slices
  r.e.on_book(0, L2Book{}, r.now);
  CHECK(flatten(10) == RiskReject::NoMark);
  r.book(0, 9999, 10001);
  CHECK(flatten(10) == RiskReject::StaleData);
  r.now += kSecond;
  r.e.on_connectivity(true, false, r.now);
  CHECK(flatten(10) == RiskReject::Connectivity);
  r.e.on_connectivity(true, true, r.now);
  r.now += kSecond;
  r.book(0, 9999, 10001);

  CHECK(flatten(80, Tif::Fok) == kOk);
  CHECK(flatten(21) == RiskReject::ReduceOnly);  // 80 of 100 are already on their way
  CHECK(flatten(20) == kOk);
  CHECK(r.e.state() == RiskState::Halted);
  r.e.on_exec(r.fill_report(3, Side::Sell, 80, 80, 0, 9999));
  r.e.on_exec(r.fill_report(4, Side::Sell, 20, 20, 0, 9999));
  CHECK(r.e.position(0) == 0);
  CHECK(flatten(1) == RiskReject::ReduceOnly);  // flat: nothing left to do
  CHECK(r.e.state() == RiskState::Halted);      // and still latched
  CHECK(r.e.kill_reason() == KillReason::DailyLoss);
}

TEST_CASE("flatten on halt never runs on an untrusted position") {
  for (const KillReason why : {KillReason::PositionMismatch, KillReason::InternalError, KillReason::None}) {
    for (const bool late : {false, true}) {  // `late`: the doubt arises after an ordinary halt
      Rig r([](auto& l) { l.flatten_on_halt = true; });
      r.trade(Side::Buy, 10);
      if (late) {
        r.e.kill(KillReason::Manual, r.now);
        CHECK(r.e.flatten_allowed());
      }
      r.e.kill(why, r.now);
      CHECK_FALSE(r.e.flatten_allowed());
      CHECK(r.submit(r.order(Side::Sell, 5, 9999, Tif::Ioc, 0, 0, true)) == RiskReject::Halted);
      REQUIRE(r.e.rearm_after_halt(r.snapshot(), "reconciled", r.now));
      r.e.kill(KillReason::Manual, r.now);
      CHECK(r.e.flatten_allowed());  // reconciliation restored the trust
    }
  }
  Rig off;
  off.trade(Side::Buy, 10);
  off.e.kill(KillReason::Manual, off.now);
  CHECK_FALSE(off.e.flatten_allowed());  // the default
}

// ------------------------------------------------------------------ execution reports

TEST_CASE("duplicate fills count once") {
  Rig r;
  REQUIRE(r.buy(100) == kOk);
  const ExecReport f = r.fill_report(1, Side::Buy, 40, 40, 60);
  for (int k = 0; k < 3; ++k) r.e.on_exec(f);
  CHECK(r.e.position(0) == 40);
  CHECK(r.e.reserved(0, Side::Buy) == 60);
  CHECK(r.e.duplicate_fills() == 2);
}

TEST_CASE("reordered reports keep unreported fills reserved") {
  Rig r;
  REQUIRE(r.buy(100) == kOk);
  const ExecReport first = r.fill_report(1, Side::Buy, 30, 30, 70), second = r.fill_report(1, Side::Buy, 70, 100, 0);
  r.e.on_exec(second);
  CHECK(r.e.position(0) == 70);
  CHECK(r.e.reserved(0, Side::Buy) == 30);
  CHECK(r.e.open_orders() == 0);
  r.e.on_exec(first);
  CHECK(r.e.position(0) == 100);
  CHECK(r.e.reserved(0, Side::Buy) == 0);
  r.e.on_exec(r.report(1, ExecType::Ack, Side::Buy));  // the acknowledgement comes last
  CHECK(r.e.open_orders() == 0);
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("a cancel overtaking its fill, and a fill nobody announced") {
  Rig r;
  REQUIRE(r.buy(100) == kOk);
  const ExecReport f = r.fill_report(1, Side::Buy, 30, 30, 70);
  r.e.on_exec(r.report(1, ExecType::Cancelled, Side::Buy, 0, 30));
  CHECK(r.e.reserved(0, Side::Buy) == 30);
  r.e.on_exec(f);
  CHECK(r.e.reserved(0, Side::Buy) == 0);
  CHECK(r.e.position(0) == 30);

  REQUIRE(r.sell(10, 0, 3) == kOk);
  r.e.on_exec(r.report(2, ExecType::Cancelled, Side::Sell));
  CHECK(r.e.reserved(0, Side::Sell) == 0);
  r.e.on_exec(r.fill_report(2, Side::Sell, 10, 10, 0));
  CHECK(r.e.position(0) == 20);  // the position is real whatever the cancel said
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("a refused transmission returns its reservation") {
  Rig r;
  REQUIRE(r.buy(100) == kOk);
  r.e.release(1);
  r.e.release(1);
  r.e.release(77);
  CHECK(r.e.reserved(0, Side::Buy) == 0);
  CHECK(r.e.open_orders() == 0);
  CHECK(r.e.state() == RiskState::Normal);
  r.e.on_exec(r.fill_report(1, Side::Buy, 100, 100, 0));  // it was transmitted after all
  CHECK(r.e.position(0) == 100);
  CHECK(r.e.state() == RiskState::Halted);
}

TEST_CASE("a cancel reject leaves the order as it was") {
  Rig r;
  REQUIRE(r.buy(100) == kOk);
  r.e.on_exec(r.report(1, ExecType::CancelReject, Side::Buy));
  CHECK(r.e.reserved(0, Side::Buy) == 100);
}

TEST_CASE("activity that did not pass this gate halts") {
  SUBCASE("fill of an unknown order") {
    Rig r;
    r.e.on_exec(r.fill_report(99, Side::Buy, 5, 5, 0));
    CHECK(r.e.position(0) == 5);  // booked: it is our account
    CHECK(r.e.kill_reason() == KillReason::PositionMismatch);
  }
  SUBCASE("acknowledgement of an id newer than any we approved") {
    Rig r;
    REQUIRE(r.buy(1) == kOk);
    r.e.on_exec(r.report(50, ExecType::Ack, Side::Buy));
    CHECK(r.e.kill_reason() == KillReason::InternalError);
  }
  SUBCASE("more filled than ordered") {
    Rig r;
    REQUIRE(r.buy(10) == kOk);
    r.e.on_exec(r.fill_report(1, Side::Buy, 11, 11, 0));
    CHECK(r.e.position(0) == 11);
    CHECK(r.e.kill_reason() == KillReason::PositionMismatch);
  }
}

TEST_CASE("leftovers of a previous session do not halt a fresh one") {
  Rig r;
  r.e.on_exec(r.report(50, ExecType::Cancelled, Side::Buy));
  CHECK(r.e.state() == RiskState::Normal);
  CHECK(r.e.unknown_reports() == 1);
}

TEST_CASE("nonsensical fills halt and are not booked") {
  auto check = [](const std::function<void(ExecReport&)>& damage) {
    Rig r;
    REQUIRE(r.buy(10) == kOk);
    ExecReport f = r.fill_report(1, Side::Buy, 5, 5, 5);
    damage(f);
    r.e.on_exec(f);
    CHECK(r.e.position(0) == 0);
    CHECK(r.e.kill_reason() == KillReason::InternalError);
  };
  check([](auto& f) { f.exec_id = 0; });
  check([](auto& f) { f.last_qty = 0; });
  check([](auto& f) { f.last_px = 0; });
  check([](auto& f) { f.fee = std::nan(""); });
  check([](auto& f) { f.instr = 1; });
  check([](auto& f) { f.side = Side::Sell; });
  Rig r;
  r.e.on_funding(0, std::nan(""));
  CHECK(r.e.kill_reason() == KillReason::InternalError);
}

TEST_CASE("memory of fills and orders is bounded but long enough") {
  Rig r([](auto& l) { l.max_orders_per_s = 1e6; l.order_burst = 100'000; });
  REQUIRE(r.buy(7) == kOk);  // rests through everything below
  std::vector<ExecReport> recent;
  for (int k = 0; k < 5000; ++k) {
    const Side s = k % 2 ? Side::Sell : Side::Buy;
    REQUIRE(r.submit(r.order(s, 1)) == kOk);
    const ExecReport f = r.fill_report(r.last, s, 1, 1, 0);
    r.e.on_exec(f);
    recent.push_back(f);
    if (k >= 1000) r.e.on_exec(recent[static_cast<std::size_t>(k - 1000)]);  // a duplicate 1000 fills late
  }
  CHECK(r.e.duplicate_fills() == 4000);
  CHECK(r.e.position(0) == 0);
  CHECK(r.e.reserved(0, Side::Buy) == 7);
  r.e.on_exec(r.fill_report(1, Side::Buy, 7, 7, 0));
  CHECK(r.e.position(0) == 7);
  CHECK(r.e.state() == RiskState::Normal);
}

// ------------------------------------------------------------------ reconciliation

TEST_CASE("arming adopts inherited positions and orders") {
  Rig r({}, 1e6, false);
  r.e.on_connectivity(true, true, r.now);
  AccountSnapshot s = r.snapshot();
  s.position[0] = -30;
  s.n_open = 1;
  s.open[0] = {900, 0, Side::Sell, 10010, 50, 20};
  CHECK_FALSE(r.e.arm(s, r.now));  // no mark to value the position with
  r.refresh();
  REQUIRE(r.e.arm(s, r.now));
  CHECK(r.e.position(0) == -30);
  CHECK(r.e.reserved(0, Side::Sell) == 30);
  CHECK(r.e.equity() == doctest::Approx(1e6));
  r.last = 900;
  r.now += kMilli;
  r.e.on_exec(r.fill_report(900, Side::Sell, 30, 50, 0));
  CHECK(r.e.position(0) == -60);
  CHECK(r.e.strategy_position(RiskEngine::kUnattributed, 0) == -60);
  CHECK(r.e.state() == RiskState::Normal);
  CHECK(r.buy(60, 0, 2) == kOk);
}

TEST_CASE("fills around the arming snapshot are counted exactly once") {
  Rig r({}, 1e6, false);
  r.refresh();
  const AccountSnapshot old = r.snapshot();
  r.now += kMilli;
  ExecReport f = r.fill_report(5, Side::Buy, 10, 10, 0);
  r.e.on_exec(f);
  CHECK_FALSE(r.e.arm(old, r.now));  // taken before a fill we know of
  AccountSnapshot s = r.snapshot();
  s.position[0] = 10;
  REQUIRE(r.e.arm(s, r.now));
  f.exec_id = 777;  // another print from before the snapshot, reported late
  r.e.on_exec(f);
  CHECK(r.e.position(0) == 10);
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("a matching snapshot verifies; later fills do not confuse it") {
  Rig r;
  r.trade(Side::Buy, 10);
  const AccountSnapshot s = r.snapshot();
  CHECK(r.e.verify_positions(s, r.now));
  r.trade(Side::Buy, 5);
  CHECK(r.e.verify_positions(s, r.now));  // as of its own time it is still right
  AccountSnapshot partial = s;
  partial.complete = false;
  partial.position[0] = 999;
  CHECK_FALSE(r.e.verify_positions(partial, r.now));  // a failed query proves nothing
  CHECK(r.e.state() == RiskState::Normal);
}

TEST_CASE("an unexplained difference halts at once") {
  for (const InstrId i : {InstrId{0}, InstrId{5}}) {  // also in an instrument we do not even trade
    Rig r;
    REQUIRE(r.buy(3) == kOk);
    AccountSnapshot s = r.snapshot();
    s.position[i] = i == 0 ? 4 : 1;
    CHECK_FALSE(r.e.verify_positions(s, r.now));
    CHECK(r.e.kill_reason() == KillReason::PositionMismatch);
  }
}

TEST_CASE("a difference that outstanding orders could explain gets a grace period") {
  for (const bool arrives : {true, false}) {
    Rig r;
    REQUIRE(r.buy(10) == kOk);
    const ExecReport f = r.fill_report(1, Side::Buy, 10, 10, 0);
    r.now += kMilli;
    AccountSnapshot s = r.snapshot();
    s.position[0] = 10;
    CHECK_FALSE(r.e.verify_positions(s, r.now));
    CHECK(r.e.state() == RiskState::Normal);
    r.wait(2 * kSecond - 1);
    CHECK(r.e.state() == RiskState::Normal);
    if (arrives) r.e.on_exec(f);
    r.wait(kSecond);
    CHECK(r.e.state() == (arrives ? RiskState::Normal : RiskState::Halted));
  }
}

TEST_CASE("an order whose fate is unknown stays reserved until a later snapshot lacks it") {
  Rig r;
  REQUIRE(r.buy(10) == kOk);
  r.now += kSecond;
  CHECK(r.e.verify_positions(r.snapshot(), r.now));
  CHECK(r.e.reserved(0, Side::Buy) == 10);  // may still have been in flight
  r.now += 2 * kSecond;
  AccountSnapshot s = r.snapshot();
  s.n_open = 1;
  s.open[0] = {1, 0, Side::Buy, 10000, 10, 0};
  CHECK(r.e.verify_positions(s, r.now));
  CHECK(r.e.reserved(0, Side::Buy) == 10);  // the venue still has it
  s.n_open = 0;
  CHECK(r.e.verify_positions(s, r.now));
  CHECK(r.e.reserved(0, Side::Buy) == 0);
  CHECK(r.e.open_orders() == 0);
}

TEST_CASE("open orders at the venue that we do not count") {
  SUBCASE("believed closed: counted again") {
    Rig r;
    REQUIRE(r.buy(10, 0, 4) == kOk);
    r.e.on_exec(r.report(1, ExecType::Cancelled, Side::Buy));
    r.now += kMilli;
    AccountSnapshot s = r.snapshot();
    s.n_open = 1;
    s.open[0] = {1, 0, Side::Buy, 10000, 10, 0};
    r.e.verify_positions(s, r.now);
    CHECK(r.e.reserved(0, Side::Buy) == 10);
    CHECK(r.e.open_orders() == 1);
    CHECK(r.e.state() == RiskState::Normal);
  }
  SUBCASE("closed after the snapshot was taken: ignored") {
    Rig r;
    REQUIRE(r.buy(10) == kOk);
    AccountSnapshot s = r.snapshot();
    s.n_open = 1;
    s.open[0] = {1, 0, Side::Buy, 10000, 10, 0};
    r.now += kMilli;
    r.e.on_exec(r.report(1, ExecType::Cancelled, Side::Buy));
    CHECK(r.e.verify_positions(s, r.now));
    CHECK(r.e.open_orders() == 0);
  }
  SUBCASE("never approved: halt") {
    Rig r;
    AccountSnapshot s = r.snapshot();
    s.n_open = 1;
    s.open[0] = {12345, 0, Side::Buy, 10000, 10, 0};
    r.e.verify_positions(s, r.now);
    CHECK(r.e.kill_reason() == KillReason::InternalError);
  }
}

// ------------------------------------------------------------------ accounting and views

TEST_CASE("average price, realised and unrealised PnL, flips, fees, funding") {
  Rig r;
  r.trade(Side::Buy, 10, 10000, 1);
  r.trade(Side::Buy, 30, 10040, 1);
  CHECK(r.e.average_price_ticks(0) == doctest::Approx(10030));
  r.trade(Side::Sell, 20, 10050, 1);
  CHECK(r.e.realised_pnl() == doctest::Approx(20 * 0.20));
  CHECK(r.e.average_price_ticks(0) == doctest::Approx(10030));
  r.trade(Side::Sell, 50, 10010, 1);  // closes 20 at a loss, opens 30 short
  CHECK(r.e.position(0) == -30);
  CHECK(r.e.realised_pnl() == doctest::Approx(4 - 20 * 0.20));
  CHECK(r.e.average_price_ticks(0) == doctest::Approx(10010));
  r.e.on_funding(0, -2);  // received
  r.book(0, 9999, 10001);
  CHECK(r.e.fees() == doctest::Approx(4));
  CHECK(r.e.funding() == doctest::Approx(-2));
  CHECK(r.e.equity() == doctest::Approx(1e6 + 0 + 30 * 0.10 - 4 + 2));
  CHECK(r.e.net_exposure() == doctest::Approx(-3000));
  CHECK(r.e.gross_exposure() == doctest::Approx(3000));
}

TEST_CASE("dashboard views") {
  Rig r([](auto& l) { l.max_open_orders = 4; });
  for (const auto& b : r.e.breakers()) CHECK_FALSE(b.tripped);
  r.trade(Side::Buy, 100);
  REQUIRE(r.buy(50) == kOk);
  for (const auto& u : r.e.limit_usage()) {
    INFO(u.name);
    CHECK(std::isfinite(u.value));
    CHECK(u.limit > 0);
    if (u.name == "gross_exposure" || u.name == "position_notional" || u.name == "strategy_notional") CHECK(u.value == doctest::Approx(15'000));
    if (u.name == "open_orders") CHECK(u.value == 1);
  }
  r.e.on_volatility(2, 99);  // never offered an order: a signal-only instrument trips nothing
  CHECK_FALSE(r.e.breakers()[2].tripped);
  r.e.on_volatility(0, 99);
  CHECK(r.e.breakers()[2].name == "volatility");
  CHECK(r.e.breakers()[2].tripped);
}

TEST_CASE("the gate and the report path never allocate") {
  Rig r;
  const OrderRequest a = r.order(Side::Buy, 5);
  const ExecReport f = r.fill_report(1, Side::Buy, 5, 5, 0);
  const std::size_t before = g_allocations;
  const RiskReject ok = r.e.check_and_reserve(a, r.now), dup = r.e.check_and_reserve(a, r.now);
  r.e.on_exec(f);
  r.e.on_timer(r.now);
  const std::size_t used = g_allocations - before;
  CHECK(ok == kOk);
  CHECK(dup == RiskReject::InvalidOrder);
  CHECK(used == 0);
}

// ------------------------------------------------------------------ randomised

// A venue that fills, cancels and reports at random over a network that delays, reorders and duplicates.
// After every step the engine's view must dominate the truth: whatever is live or filled at the venue is
// inside position + reservation. Whatever it approves must respect every limit even if all of it fills.
TEST_CASE("randomised: limits hold against the venue's truth, and all reservations return") {
  struct VenueOrder { OrderRequest o; Lots filled = 0; bool live = true; };
  for (const std::uint64_t seed : {1u, 2u, 3u, 4u}) {
    std::mt19937_64 g(seed);
    auto chance = [&](double p) { return std::generate_canonical<double, 53>(g) < p; };
    Rig r([](auto& l) {
      l.max_order_notional = 4'000; l.max_position_notional = 15'000; l.max_gross_exposure = 30'000; l.strategy_max_notional = 12'000;
      l.max_orders_per_s = 1e6; l.order_burst = 100'000; l.max_open_orders = 40;
    }, 28'000);  // leverage binds just below the gross limit
    const RiskLimits& lim = r.e.limits();
    std::map<OrderId, VenueOrder> venue;
    std::vector<ExecReport> wire;
    std::array<Lots, 3> truth{};
    Ticks mid[3] = {10000, 10000, 10000};
    std::array<std::uint64_t, static_cast<std::size_t>(RiskReject::Count)> seen{};
    const double unit = 0.01;

    auto send = [&](ExecReport x) { wire.push_back(x); if (chance(0.1)) wire.push_back(x); };
    auto venue_fill = [&](VenueOrder& v, Lots q) {
      v.filled += q;
      truth[v.o.instr] += sign(v.o.side) * q;
      const Lots leaves = v.o.qty - v.filled;
      send(r.fill_report(v.o.id, v.o.side, q, v.filled, leaves, mid[v.o.instr], 0.1, v.o.instr));
      if (leaves == 0) v.live = false;
    };
    auto venue_cancel = [&](VenueOrder& v) { v.live = false; send(r.report(v.o.id, ExecType::Cancelled, v.o.side, v.o.instr, v.filled)); };
    auto deliver = [&] {
      const std::size_t k = g() % std::min<std::size_t>(wire.size(), 12);
      ExecReport x = wire[k];
      wire.erase(wire.begin() + static_cast<std::ptrdiff_t>(k));
      x.recv_ns = r.now;
      r.e.on_exec(x);
    };
    auto extended = [&](InstrId i, Side s) {  // venue truth if every live order on this side fills
      Lots v = sign(s) * truth[i];
      for (const auto& [id, o] : venue) if (o.live && o.o.instr == i && o.o.side == s) v += o.o.qty - o.filled;
      return v;
    };

    const OrderRequest pinned = r.order(Side::Buy, 3);
    REQUIRE(r.submit(pinned) == kOk);
    venue[pinned.id] = {pinned};

    for (int step = 0; step < 30'000; ++step) {
      r.now += kMilli;
      for (InstrId i = 0; i < 3; ++i) {
        mid[i] = std::clamp<Ticks>(mid[i] + static_cast<Ticks>(g() % 11) - 5, 9500, 10500);
        r.book(i, mid[i] - 1, mid[i] + 1);
      }
      if (chance(0.5)) {
        const auto i = static_cast<InstrId>(g() % 3);
        const Side s = chance(0.5) ? Side::Buy : Side::Sell;
        const OrderRequest o = r.order(s, 1 + static_cast<Lots>(g() % 45), mid[i], chance(0.3) ? Tif::Ioc : Tif::PostOnly, i, static_cast<StrategyId>(g() % 3), chance(0.2));
        const double gross = r.e.worst_case_exposure(), own = r.e.strategy_exposure(o.strategy);
        const RiskReject verdict = r.submit(o);
        ++seen[static_cast<std::size_t>(verdict)];
        if (verdict == kOk && chance(0.05)) {
          r.e.release(o.id);
        } else if (verdict == kOk) {
          venue[o.id] = {o};
          const double eps = 1 + 1e-9;
          REQUIRE(static_cast<double>(extended(i, s)) * mid[i] * unit <= lim.max_position_notional * eps);
          if (o.reduce_only) REQUIRE(extended(i, s) <= 0);
          if (r.e.worst_case_exposure() > gross * eps) {
            REQUIRE(r.e.worst_case_exposure() <= lim.max_gross_exposure * eps);
            REQUIRE(r.e.worst_case_exposure() <= lim.max_leverage * r.e.equity() * eps);
          }
          const bool reducing = r.e.reserved(i, s) <= -sign(s) * r.e.position(i);
          if (!reducing && r.e.strategy_exposure(o.strategy) > own * eps) REQUIRE(r.e.strategy_exposure(o.strategy) <= lim.strategy_max_notional * eps);
          REQUIRE(r.e.open_orders() <= lim.max_open_orders);
        }
      }
      for (auto it = venue.begin(); it != venue.end();) {
        VenueOrder& v = it->second;
        if (v.live && v.o.id != pinned.id && chance(0.04)) {
          if (chance(0.4)) venue_cancel(v);
          else venue_fill(v, chance(0.5) ? v.o.qty - v.filled : 1 + static_cast<Lots>(g() % static_cast<std::uint64_t>(v.o.qty - v.filled)));
        }
        if (!v.live) it = venue.erase(it); else ++it;
      }
      while (!wire.empty() && (wire.size() > 25 || chance(0.6))) deliver();

      for (InstrId i = 0; i < 3; ++i) {
        for (const Side s : {Side::Buy, Side::Sell}) REQUIRE(extended(i, s) <= sign(s) * r.e.position(i) + r.e.reserved(i, s));
        Lots sum = 0;
        for (StrategyId k = 0; k <= kMaxStrategies; ++k) {
          const Lots p = r.e.strategy_position(k, i);
          REQUIRE(p * r.e.position(i) >= 0);
          sum += p;
        }
        REQUIRE(sum == r.e.position(i));
      }
      if (step % 100 == 0) {
        AccountSnapshot s = r.snapshot();
        for (InstrId i = 0; i < 3; ++i) s.position[i] = truth[i];
        for (const auto& [id, v] : venue) if (v.live) s.open[s.n_open++] = {id, v.o.instr, v.o.side, v.o.px, v.o.qty, v.filled};
        r.e.verify_positions(s, r.now);
        r.e.on_timer(r.now);
        double pnl = 0;
        for (std::size_t k = 0; k <= kMaxStrategies; ++k) pnl += r.e.strategy_pnl(k);
        REQUIRE(pnl == doctest::Approx(r.e.equity() - 28'000).epsilon(1e-6));
      }
      REQUIRE(r.e.state() == RiskState::Normal);
    }
    for (auto& [id, v] : venue) if (v.live) venue_cancel(v);
    while (!wire.empty()) deliver();
    for (InstrId i = 0; i < 3; ++i) {
      CHECK(r.e.position(i) == truth[i]);
      CHECK(r.e.reserved(i, Side::Buy) == 0);
      CHECK(r.e.reserved(i, Side::Sell) == 0);
    }
    CHECK(r.e.open_orders() == 0);
    CHECK(r.e.state() == RiskState::Normal);
    // The run is only worth something if it actually leaned on the limits.
    for (const RiskReject k : {kOk, RiskReject::MaxPosition, RiskReject::MaxLeverage, RiskReject::StrategyCapital, RiskReject::ReduceOnly})
      CHECK(seen[static_cast<std::size_t>(k)] > 100);
  }
}

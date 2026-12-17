// Regime detection, model artifacts, strategy decision tables and allocation rules.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <random>

#include "hft/signal/linear_model.hpp"
#include "hft/signal/regime.hpp"
#include "hft/strategy/allocator.hpp"
#include "hft/strategy/strategies.hpp"

using namespace hft;
using doctest::Approx;

namespace {

constexpr Nanos kT0 = 1'800'000'000LL * kSecond;

FeatureVector calm(Nanos t = kT0) {
  FeatureVector f;
  f.exch_ns = t;
  f.valid = true;
  f[F::VolRatio] = f[F::DepthRatio] = f[F::SpreadRatio] = 1;
  f[F::SpreadTicks] = 1;
  return f;
}

const std::string kModel = R"(# comment
hft-linear-model 1
name = test
version = 1
target = fill_markout_bps   # trailing comment
horizon_s = 10
trained_on = 2026-11-25..2026-11-30
clip_z = 4
intercept = 1.5
feature ImbL1 0.1 0.5 2
feature VolRatio 1 0.25 -0.5
)";

std::string replaced(std::string s, const std::string& from, const std::string& to) {
  const auto p = s.find(from);
  REQUIRE(p != std::string::npos);
  return s.replace(p, from.size(), to);
}

}  // namespace

// ---- regime ------------------------------------------------------------------------------------

TEST_CASE("regime: an invalid vector is warm-up and nothing else") {
  RegimeDetector d{RegimeConfig{}};
  FeatureVector f = calm();
  f[F::VolRatio] = 100;
  f.valid = false;
  CHECK(d.update(f).flags == kRegimeWarmup);
  CHECK(std::string(regime_label(d.state())) == "Warmup");
  CHECK(d.update(calm()).flags == 0);
  CHECK(std::string(regime_label(d.state())) == "Normal");
}

TEST_CASE("regime: thresholds have hysteresis in both directions") {
  struct Table { F feature; std::uint16_t flag; std::vector<std::pair<double, bool>> steps; };
  const std::vector<Table> tables = {
      {F::VolRatio, kRegimeHighVol, {{1.9, false}, {2.1, true}, {1.6, true}, {1.4, false}, {1.9, false}}},
      {F::VolRatio, kRegimeLowVol, {{0.6, false}, {0.4, true}, {0.6, true}, {0.8, false}, {0.6, false}}},
      {F::DepthRatio, kRegimeIlliquid, {{0.5, false}, {0.3, true}, {0.5, true}, {0.7, false}}},
      {F::SpreadRatio, kRegimeWideSpread, {{1.7, false}, {1.9, true}, {1.5, true}, {1.3, false}}},
  };
  for (const Table& t : tables) {
    RegimeDetector d{RegimeConfig{}};
    Nanos now = kT0;
    for (const auto& [value, expected] : t.steps) {
      FeatureVector f = calm(now += kMilli);
      f[t.feature] = value;
      INFO("flag ", t.flag, " value ", value);
      CHECK(d.update(f).any(t.flag) == expected);
    }
  }
}

TEST_CASE("regime: trend and reversion against a martingale, whatever its activity") {
  const auto run = [](auto next_return, int seconds) {
    RegimeDetector d{RegimeConfig{}};
    for (int i = 0; i < seconds * 4; ++i) {  // four decisions per second, one return per second
      FeatureVector f = calm(kT0 + i * 250 * kMilli);
      f[F::Ret1sBps] = next_return(i / 4);
      d.update(f);
    }
    return d;
  };
  const RegimeDetector trend = run([](int) { return 1.0; }, 200);
  CHECK(trend.state().any(kRegimeTrending));
  CHECK(trend.state().efficiency == Approx(1));
  CHECK(trend.variance_ratio() == Approx(10));
  const RegimeDetector bounce = run([](int s) { return s % 2 ? 1.0 : -1.0; }, 200);
  CHECK(bounce.state().any(kRegimeMeanReverting));
  CHECK(bounce.state().efficiency == Approx(0));
  CHECK_FALSE(run([](int) { return 1.0; }, 40).state().any(kRegimeTrending));  // too little evidence
  CHECK(run([](int) { return 0.0; }, 200).state().flags == 0);                 // a frozen price is neither

  for (const double activity : {1.0, 0.1}) {  // dense and sparse independent jumps
    std::mt19937_64 rng(17);
    double sum = 0, er = 0;
    int trending = 0, reverting = 0;
    const int paths = 60;
    for (int p = 0; p < paths; ++p) {
      const std::uint64_t salt = rng();
      const RegimeDetector d = run([&](int s) {
        std::mt19937_64 g(salt + static_cast<std::uint64_t>(s));
        g.discard(3);
        if (static_cast<double>(g() % 1000) >= activity * 1000) return 0.0;
        return g() % 2 ? 1.0 : -1.0;
      }, 900);
      sum += d.variance_ratio();
      er += d.state().efficiency;
      trending += d.state().any(kRegimeTrending);
      reverting += d.state().any(kRegimeMeanReverting);
    }
    INFO("activity ", activity, " mean VR ", sum / paths, " mean ER ", er / paths, " trending ", trending, " reverting ", reverting);
    CHECK(sum / paths == Approx(1).epsilon(0.1));
    CHECK(trending + reverting <= paths / 5);
    if (activity < 0.5) CHECK(er / paths > 0.6);  // why the raw efficiency ratio is not used for the flags
  }
}

TEST_CASE("regime: shocks and abnormal activity are held, then released") {
  RegimeDetector d{RegimeConfig{}};
  Nanos t = kT0;
  const auto feed = [&](double depth, double vol, double rate) {
    FeatureVector f = calm(t += 100 * kMilli);
    f[F::DepthRatio] = depth;
    f[F::VolRatio] = vol;
    f[F::LogTradeRate] = std::log1p(rate);
    return d.update(f);
  };
  for (int i = 0; i < 100; ++i) CHECK(feed(1, 1, 2).flags == 0);
  CHECK(feed(0.45, 1, 2).any(kRegimeLiquidityShock));
  CHECK_FALSE(d.state().any(kRegimeIlliquid));  // above the slow threshold: only the speed is alarming
  for (int i = 0; i < 49; ++i) CHECK(feed(1, 1, 2).any(kRegimeLiquidityShock));
  feed(1, 1, 2);
  CHECK_FALSE(feed(1, 1, 2).any(kRegimeLiquidityShock));

  CHECK_FALSE(feed(1, 1, 19).any(kRegimeAbnormal));  // a burst from a low base, below the absolute floor
  CHECK(feed(1, 1, 60).any(kRegimeAbnormal));
  for (int i = 0; i < 299; ++i) CHECK(feed(1, 1, 2).any(kRegimeAbnormal));
  feed(1, 1, 2);
  CHECK_FALSE(feed(1, 1, 2).any(kRegimeAbnormal));
  CHECK(feed(1, 6, 2).any(kRegimeAbnormal));
  CHECK(std::string(regime_label(d.state())) == "Abnormal");  // outranks HighVol, which is also set
  CHECK(d.state().any(kRegimeHighVol));
}

TEST_CASE("regime: occupancy, mask parsing and configuration") {
  RegimeDetector d{RegimeConfig{}};
  for (int i = 0; i <= 100; ++i) {
    FeatureVector f = calm(kT0 + i * 100 * kMilli);
    if (i < 50) f[F::VolRatio] = 3;
    d.update(f);
  }
  CHECK(d.total_seconds() == Approx(10));
  CHECK(d.occupancy_seconds()[1] == Approx(5));  // high_vol
  CHECK(d.normal_seconds() == Approx(5));

  CHECK(parse_regime_mask({"abnormal", "warmup"}) == (kRegimeAbnormal | kRegimeWarmup));
  CHECK(parse_regime_mask({"none"}) == 0);
  CHECK_THROWS(parse_regime_mask({"abnormall"}));
  for (std::size_t i = 0; i < kNumRegimeFlags; ++i) CHECK(parse_regime_mask({kRegimeFlagNames[i]}) == 1u << i);
  const Config c = Config::parse("[regime]\nhigh_vol_enter = 3\n");
  CHECK(RegimeConfig::from_config(c).high_vol_enter == 3);
  CHECK_NOTHROW(c.check_all_used());
  CHECK_THROWS(RegimeConfig::from_config(Config::parse("[regime]\nhigh_vol_enter = 1\n")));  // below its exit
}

// ---- model -------------------------------------------------------------------------------------

TEST_CASE("model: prediction, parity and clipping") {
  const LinearModel m = LinearModel::parse(kModel);
  CHECK(m.name() == "test");
  CHECK(m.target() == "fill_markout_bps");
  CHECK(m.horizon_s() == 10);
  CHECK(m.size() == 2);
  FeatureVector f = calm();
  f[F::ImbL1] = 0.6;
  f[F::VolRatio] = 1.5;
  int clipped = -1;
  CHECK(m.predict(f, Side::Buy, clipped) == Approx(1.5 + 2 * 1.0 - 0.5 * 2.0));        // z = 1, 2
  CHECK(clipped == 0);
  CHECK(m.predict(f, Side::Sell, clipped) == Approx(1.5 + 2 * (-0.7 / 0.5) - 0.5 * 2));  // odd negated BEFORE standardising
  f[F::ImbL1] = 100;
  CHECK(m.predict(f, Side::Buy, clipped) == Approx(1.5 + 2 * 4 - 1));
  CHECK(clipped == 1);
  f[F::VolRatio] = -100;
  CHECK(m.predict(f, Side::Sell, clipped) == Approx(1.5 - 2 * 4 + 0.5 * 4));
  CHECK(clipped == 2);
  f[F::ImbL1] = std::numeric_limits<double>::quiet_NaN();
  CHECK(std::isnan(m.predict(f, Side::Buy)));  // must not be mistaken for an extreme value
}

TEST_CASE("model: anything unclear is rejected") {
  CHECK_NOTHROW(LinearModel::parse(kModel));
  const std::vector<std::pair<std::string, std::string>> edits = {
      {"hft-linear-model 1", "hft-linear-model 2"}, {"hft-linear-model 1\n", ""},
      {"name = test\n", ""},                        {"version = 1\n", ""},
      {"target = fill_markout_bps", "target = pnl"}, {"horizon_s = 10\n", ""},
      {"horizon_s = 10", "horizon_s = 0"},          {"trained_on = 2026-11-25..2026-11-30\n", ""},
      {"clip_z = 4\n", ""},                         {"clip_z = 4", "clip_z = -1"},
      {"clip_z = 4", "clip_z = 4x"},                {"intercept = 1.5\n", ""},
      {"intercept = 1.5", "intercept = nan"},       {"intercept = 1.5", "intercept = inf"},
      {"intercept = 1.5", "intercept = 1.5\nintercept = 1.5"}, {"intercept = 1.5", "intercept 1.5"},
      {"intercept = 1.5", "intercept = 1.5\nlambda = 3"},      {"feature ImbL1", "feature ImbL2"},
      {"0.1 0.5 2", "0.1 0 2"},                     {"0.1 0.5 2", "0.1 -0.5 2"},
      {"0.1 0.5 2", "0.1 0.5"},                     {"0.1 0.5 2", "0.1 0.5 2 3"},
      {"0.1 0.5 2", "0.1 0.5 nan"},                 {"0.1 0.5 2", "0.1 1e-320 2"},
      {"feature VolRatio 1 0.25 -0.5", "feature ImbL1 1 0.25 -0.5"},
      {"feature ImbL1 0.1 0.5 2\nfeature VolRatio 1 0.25 -0.5\n", ""},
  };
  for (const auto& [from, to] : edits) {
    INFO("'", from, "' -> '", to, "'");
    CHECK_THROWS(LinearModel::parse(replaced(kModel, from, to)));
  }
  CHECK_THROWS(LinearModel::parse(""));
  CHECK_THROWS(LinearModel::load("/nonexistent/file.model"));
}

// ---- strategies --------------------------------------------------------------------------------

namespace {

// One ADA-like market: tick 0.0001 at 0.1236/0.1237, so half a spread is 4.04 bps and a tick 8.09.
struct Market {
  InstrumentSpec spec = InstrumentSpec::make("ADAUSDT", 0.0001, 1);
  L2Book book;
  FeatureVector f = calm();
  RegimeState regime{0, 0};
  FeeSchedule fees{2.0, 5.5};
  Lots position = 0, limit = 10000;
  Nanos now = kT0;
  std::uint64_t seq = 0;

  Market() { quote(1236, 1237); }
  void quote(Ticks bid, Ticks ask, std::uint32_t qty = 1'000'000) {
    MdMsg m{};
    m.h = {now, now, ++seq, 1, 1, MsgType::Snapshot, 0, 0, 0};
    m.levels[0] = {bid, qty};
    m.levels[1] = {ask, qty};
    REQUIRE(book.apply(m) == BookStatus::Ok);
    f[F::SpreadTicks] = ask - bid;
  }
  StrategyContext context() const { return {0, now, spec, book, f, regime, fees, position, limit}; }
  Intent ask(IStrategy& s) {
    Intent out;
    s.evaluate(context(), out);
    return out;
  }
  double half() const { return 0.5 * (book.ask().px - book.bid().px) / book.mid() * 1e4; }
};

std::unique_ptr<IStrategy> strategy(const std::string& name, const std::string& keys) {
  const Config c = Config::parse("[strategy." + name + "]\norder_notional = 100\n" + keys);
  auto s = make_strategy(name, c, 3);
  c.check_all_used();
  return s;
}

struct ModelFile {
  std::string path;
  explicit ModelFile(const std::string& text) : path((std::filesystem::temp_directory_path() / ("hft_model_" + std::to_string(::getpid()))).string()) {
    std::ofstream(path) << text;
  }
  ~ModelFile() { std::filesystem::remove(path); }
};

}  // namespace

TEST_CASE("naive maker quotes both touches inside the inventory limit") {
  const auto s = strategy("naive_maker", "");
  Market m;
  Intent q = m.ask(*s);
  CHECK(q[Side::Buy].px == 1236);
  CHECK(q[Side::Sell].px == 1237);
  CHECK(q[Side::Buy].qty == 809);  // 100 USDT at 0.1236
  CHECK(q[Side::Buy].tif == Tif::PostOnly);
  CHECK(q[Side::Buy].strategy == 3);
  CHECK(q[Side::Buy].edge_bps == Approx(m.half() - 2));
  m.position = m.limit - 100;
  q = m.ask(*s);
  CHECK(q[Side::Buy].qty == 100);
  CHECK(q[Side::Sell].qty > 0);
  m.position = m.limit;
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  m.position = -m.limit - 5;  // already beyond the limit
  CHECK_FALSE(m.ask(*s)[Side::Sell].active());
  CHECK(m.ask(*s)[Side::Buy].active());
  m.position = m.limit - 10;  // 10 lots are worth 1.2 USDT: below the venue minimum
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  m.position = 0;
  m.regime.flags = kRegimeAbnormal;
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
}

TEST_CASE("symbol filter, instance types and factory errors") {
  const auto s = strategy("second", "type = naive_maker\nsymbols = DOGEUSDT\n");
  CHECK(s->name() == "second");
  Market m;
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  CHECK_THROWS(strategy("rsi_bot", ""));
  CHECK_THROWS(strategy("passive_maker", "entry_bpz = 1\n"));  // unknown key
  CHECK_THROWS(strategy("passive_maker", "keep_bps = 2\nentry_bps = 1\n"));
  CHECK_THROWS(strategy("passive_maker", "improve_spread_ticks = 1\n"));
  CHECK_THROWS(strategy("passive_maker", "block_regimes = stormy\n"));
  CHECK_THROWS(strategy("momentum_taker", ""));  // a model is required
  CHECK_THROWS(make_strategy("naive_maker", Config::parse("[strategy.naive_maker]\n"), 0));  // no size
}

TEST_CASE("passive maker without a model: quoting decision table") {
  // edge = half + sign*fair - adverse - maker fee = 0.044 + sign*fair with the defaults below
  const std::string keys = "entry_bps = 0.5\nkeep_bps = 0\ngamma = 0\nmicro_weight = 1\ndisloc_weight = 0.5\nadverse_bps = 2\n";
  struct Case { double micro, disloc; bool bid, ask; };
  for (const Case& c : {Case{0, 0, false, false}, {1, 0, true, false}, {-1, 0, false, true}, {0, 2, true, false}, {0, -2, false, true},
                        {1, -2, false, false}, {std::nan(""), 0, false, false}}) {
    const auto s = strategy("passive_maker", keys);
    Market m;
    m.f[F::MicroDevBps] = c.micro;
    m.f[F::Disloc60s] = c.disloc;
    const Intent q = m.ask(*s);
    INFO("micro ", c.micro, " disloc ", c.disloc);
    CHECK(q[Side::Buy].active() == c.bid);
    CHECK(q[Side::Sell].active() == c.ask);
    if (c.bid) CHECK(q[Side::Buy].edge_bps == Approx(m.half() + c.micro + 0.5 * c.disloc - 4));
    if (c.bid) CHECK(q[Side::Buy].px == 1236);
    if (c.ask) CHECK(q[Side::Sell].px == 1237);
  }
}

TEST_CASE("passive maker: hysteresis belongs to the quoted price and expires") {
  const auto fresh = [] { return strategy("passive_maker", "entry_bps = 0.5\nkeep_bps = 0\ngamma = 0\n"); };
  Market m;
  const auto edge = [&](double e) { m.f[F::MicroDevBps] = e + 4 - m.half(); };  // sets the buy edge
  auto s = fresh();
  edge(0.3);
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  edge(0.6);
  const Lots qty = m.ask(*s)[Side::Buy].qty;
  CHECK(qty > 0);
  edge(0.1);
  CHECK(m.ask(*s)[Side::Buy].qty == qty);  // kept, at an unchanged size
  edge(1.9);
  CHECK(m.ask(*s)[Side::Buy].qty == qty);  // conviction alone does not give up the queue position
  edge(-0.1);
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  edge(0.1);
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());

  edge(0.6);
  CHECK(m.ask(*s)[Side::Buy].active());
  m.quote(1235, 1236);
  edge(0.1);
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());  // a new price has no queue position to protect

  m.quote(1236, 1237);
  edge(0.6);
  CHECK(m.ask(*s)[Side::Buy].active());
  m.now += 3 * kSecond;  // not asked for a while: whatever was quoted has been withdrawn
  edge(0.1);
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());

  edge(0.6);
  CHECK(m.ask(*s)[Side::Buy].active());
  m.f.valid = false;
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  m.f.valid = true;
  edge(0.1);
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
}

TEST_CASE("passive maker: size grows with the edge in quarter steps") {
  Market m;
  for (const auto& [e, quarters] : std::vector<std::pair<double, int>>{{0.4, 1}, {0.6, 2}, {1.2, 3}, {1.9, 4}, {50, 4}}) {
    const auto s = strategy("passive_maker", "entry_bps = 0\nkeep_bps = 0\ngamma = 0\nfull_size_edge_bps = 2\n");
    m.f[F::MicroDevBps] = e + 4 - m.half();
    INFO("edge ", e);
    CHECK(m.ask(*s)[Side::Buy].qty == 809 * quarters / 4);
  }
}

TEST_CASE("passive maker: inventory shifts both sides, and unwinding never flips") {
  // risk = gamma * vol * sqrt(25) * inventory = 0.2 * 2 * 5 = 2 bps at the full limit
  const std::string keys = "entry_bps = 0.5\nkeep_bps = 0.5\ngamma = 0.2\ninventory_horizon_s = 25\nadverse_bps = 0\n";
  Market m;
  m.f[F::VolFastBps] = 2;
  const double base = m.half() - 2;  // 2.04 on both sides when flat
  auto s = strategy("passive_maker", keys);
  CHECK(m.ask(*s)[Side::Buy].edge_bps == Approx(base));
  m.position = 8000;  // penalty 1.6: buy 0.44 < 0.5, sell 3.64
  Intent q = m.ask(*s);
  CHECK_FALSE(q[Side::Buy].active());
  CHECK(q[Side::Sell].edge_bps == Approx(base));  // the reported edge excludes the risk adjustment
  CHECK(q[Side::Sell].qty == 808);

  // A sell that is only worth quoting because it unwinds is limited to the position.
  m.f[F::MicroDevBps] = 2.0;  // sell edge 0.04, subsidised by inventory
  m.limit = 500;
  m.position = 450;
  s = strategy("passive_maker", keys);
  q = m.ask(*s);
  CHECK(q[Side::Sell].qty == 450);
  CHECK(q[Side::Sell].edge_bps == Approx(base - 2));

  // The reduce threshold applies only above its inventory fraction.
  const std::string strict = "entry_bps = 3\nkeep_bps = 3\nreduce_bps = 0\nreduce_fraction = 0.5\ngamma = 0\nadverse_bps = 0\n";
  m.f[F::MicroDevBps] = 0;
  m.position = 300;
  CHECK(m.ask(*strategy("passive_maker", strict))[Side::Sell].qty == 300);
  CHECK_FALSE(m.ask(*strategy("passive_maker", strict))[Side::Buy].active());
  m.position = 200;
  CHECK_FALSE(m.ask(*strategy("passive_maker", strict))[Side::Sell].active());
}

TEST_CASE("passive maker: a blocked regime allows unwinding only") {
  const auto s = strategy("passive_maker", "entry_bps = 0\nkeep_bps = 0\ngamma = 0\nadverse_bps = 0\nblock_regimes = high_vol\n");
  Market m;
  m.regime.flags = kRegimeHighVol;
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  CHECK_FALSE(m.ask(*s)[Side::Sell].active());
  m.position = 200;
  CHECK_FALSE(m.ask(*s)[Side::Buy].active());
  CHECK(m.ask(*s)[Side::Sell].qty == 200);
  m.regime.flags = kRegimeAbnormal;  // not in this strategy's mask
  CHECK(m.ask(*s)[Side::Buy].active());
  m.regime.flags = kRegimeWarmup;    // features are meaningless: not even unwinding
  CHECK_FALSE(m.ask(*s)[Side::Sell].active());
}

TEST_CASE("passive maker: one tick inside a wide spread, priced one tick worse") {
  const std::string keys = "entry_bps = 0.5\nkeep_bps = 0\ngamma = 0\nadverse_bps = 2\nimprove_spread_ticks = 3\n";
  Market m;
  m.quote(1235, 1238);  // half spread 12.13 bps, tick 8.09
  Intent q = m.ask(*strategy("passive_maker", keys));
  CHECK(q[Side::Buy].px == 1235);  // 12.13 - 8.09 - 4 = 0.04 < entry: join instead
  m.f[F::MicroDevBps] = 1;
  q = m.ask(*strategy("passive_maker", keys));
  CHECK(q[Side::Buy].px == 1236);
  CHECK(q[Side::Buy].edge_bps == Approx(m.half() + 1 - 4 - 1e4 / m.book.mid()));
  CHECK(q[Side::Sell].px == 1238);
  m.quote(1235, 1237);
  CHECK(m.ask(*strategy("passive_maker", keys))[Side::Buy].px == 1235);  // spread below the minimum
}

TEST_CASE("passive maker with a model: edge, out-of-range inputs and the fair value guard") {
  const ModelFile file(kModel);
  const std::string keys = "entry_bps = 0.5\nkeep_bps = 0\ngamma = 0\nmodel = " + file.path + "\nmax_clipped = 1\n";
  Market m;
  m.f[F::ImbL1] = 0.6;  // buy 1.5 + 2, sell 1.5 - 2.8
  Intent q = m.ask(*strategy("passive_maker", keys));
  CHECK(q[Side::Buy].edge_bps == Approx(3.5 - 2));
  CHECK(q[Side::Buy].confidence == 1);
  CHECK_FALSE(q[Side::Sell].active());
  m.f[F::ImbL1] = 50;
  CHECK(m.ask(*strategy("passive_maker", keys))[Side::Buy].confidence == Approx(0.5));
  m.f[F::VolRatio] = -50;  // a second input outside the training range
  CHECK_FALSE(m.ask(*strategy("passive_maker", keys))[Side::Buy].active());
  m.f[F::VolRatio] = 1;
  m.f[F::Disloc60s] = -10;  // the leader says fair value is 5 bps lower, beyond our bid at -4.04
  CHECK_FALSE(m.ask(*strategy("passive_maker", keys))[Side::Buy].active());
  CHECK_THROWS(strategy("momentum_taker", "model = " + file.path + "\n"));  // wrong target
}

TEST_CASE("latent value taker: the signal must pay for the whole round trip") {
  // crossing = half + taker = 9.54; round trip 19.09; capture 1 makes the signal equal the dislocation
  const std::string keys = "capture = 1\nmargin_bps = 1\nmin_leader_move_bps = 2\nmax_own_move_bps = 1\n";
  struct Case { double disloc, leader, own; int side; };  // side: +1 buy, -1 sell, 0 nothing
  for (const Case& c : {Case{20.0, 5, 0, 0}, {20.2, 5, 0, 1}, {-20.2, -5, 0, -1}, {20.2, 1, 0, 0}, {20.2, -5, 0, 0}, {20.2, 5, 2, 0},
                        {std::nan(""), 5, 0, 0}}) {
    Market m;
    m.f[F::Disloc60s] = c.disloc;
    m.f[F::LeaderRet10sBps] = c.leader;
    m.f[F::Ret1sBps] = c.own;
    const Intent q = m.ask(*strategy("latent_value_taker", keys));
    INFO("disloc ", c.disloc, " leader ", c.leader, " own ", c.own);
    CHECK(q[Side::Buy].active() == (c.side > 0));
    CHECK(q[Side::Sell].active() == (c.side < 0));
    if (c.side > 0) {
      CHECK(q[Side::Buy].px == 1237);
      CHECK(q[Side::Buy].tif == Tif::Ioc);
      CHECK(q[Side::Buy].edge_bps == Approx(20.2 - 2 * (m.half() + 5.5)));
    }
    if (c.side < 0) CHECK(q[Side::Sell].px == 1236);
  }
  Market m;
  m.f[F::Disloc60s] = 30;
  m.f[F::LeaderRet10sBps] = 5;
  CHECK_FALSE(m.ask(*strategy("latent_value_taker", keys + "min_tick_bps = 9\n"))[Side::Buy].active());  // not a large tick
  m.quote(1236, 1237, 1000);
  CHECK(m.ask(*strategy("latent_value_taker", keys))[Side::Buy].qty == 500);  // half of what is displayed
  m.regime.flags = kRegimeLiquidityShock;
  CHECK_FALSE(m.ask(*strategy("latent_value_taker", keys))[Side::Buy].active());
}

namespace {

struct TakerRun : Market {
  std::unique_ptr<IStrategy> s = strategy("latent_value_taker",
      "capture = 1\nmargin_bps = 0\nexit_cost_bps = 0\nmin_leader_move_bps = 0\nmax_own_move_bps = 100\nmax_hold_s = 5\n"
      "entry_window_ms = 300\nentry_timeout_ms = 1000\ncooldown_ms = 1000\nexit_slip_ticks = 1\n");
  Intent at(double ms, double disloc) {
    now = kT0 + static_cast<Nanos>(ms * 1e6);
    f[F::Disloc60s] = disloc;
    return ask(*s);
  }
};

}  // namespace

TEST_CASE("taker life cycle: standing entry, late fill, holding, final exit") {
  TakerRun m;
  CHECK(m.at(0, 20)[Side::Buy].qty > 0);
  CHECK(m.at(100, 20)[Side::Buy].qty > 0);            // still wanted: execution may have been busy cancelling
  CHECK_FALSE(m.at(150, 1)[Side::Buy].active());      // signal gone for a moment
  CHECK(m.at(250, 20)[Side::Buy].qty > 0);
  CHECK_FALSE(m.at(350, 20)[Side::Buy].active());     // window over, waiting for late fills
  CHECK_FALSE(m.at(350, -20)[Side::Sell].active());   // and not starting anything else meanwhile
  m.position = 600;                                   // the fill report arrives late
  Intent q = m.at(1200, 20);
  CHECK_FALSE((q[Side::Buy].active() || q[Side::Sell].active()));  // holding
  q = m.at(1300, -1);                                 // support gone: get out
  CHECK(q[Side::Sell].qty == 600);
  CHECK(q[Side::Sell].tif == Tif::Ioc);
  CHECK(q[Side::Sell].px == 1235);                    // one tick through the bid
  CHECK(m.at(1310, 20)[Side::Sell].qty == 600);       // decided is decided, and it keeps standing
  m.position = 250;
  CHECK(m.at(1400, 20)[Side::Sell].qty == 250);
  m.position = 10;                                    // 1.2 USDT: the venue would refuse it
  CHECK_FALSE(m.at(1500, 20)[Side::Sell].active());
  CHECK_FALSE(m.at(2400, 20)[Side::Buy].active());    // cooling down
  CHECK(m.at(2500, 20)[Side::Buy].active());
}

TEST_CASE("taker: missed entries, holding limit and unusable features") {
  TakerRun m;
  CHECK(m.at(0, 20)[Side::Buy].active());
  CHECK_FALSE(m.at(1000, 20)[Side::Buy].active());  // missed
  CHECK_FALSE(m.at(1999, 20)[Side::Buy].active());
  CHECK(m.at(2000, 20)[Side::Buy].active());
  m.position = 500;
  CHECK_FALSE(m.at(2100, 20)[Side::Sell].active());
  CHECK_FALSE(m.at(7000, 20)[Side::Sell].active());
  CHECK(m.at(7100, 20)[Side::Sell].qty == 500);     // five seconds after the fill, however good the signal
  m.position = 0;
  m.at(7200, 0);

  CHECK(m.at(9000, 20)[Side::Buy].active());
  m.position = 500;
  CHECK_FALSE(m.at(9100, 20)[Side::Sell].active());
  m.f.valid = false;
  m.regime.flags = kRegimeWarmup;
  CHECK(m.at(9200, 20)[Side::Sell].qty == 500);     // cannot judge the position any more: close it
}

TEST_CASE("taker: never closes more than the net position, nor what it did not open") {
  TakerRun m;
  m.position = -400;                        // someone else's short
  CHECK(m.at(0, 20)[Side::Buy].active());
  m.position = 200;                         // we bought 600
  CHECK(m.at(100, -5)[Side::Sell].qty == 200);
  TakerRun n;
  n.position = 700;
  CHECK_FALSE(n.at(0, -1)[Side::Sell].active());  // not our position: no exit
  CHECK(n.at(10, 20)[Side::Buy].active());
  n.position = 1000;
  CHECK(n.at(100, -5)[Side::Sell].qty == 300);
}

TEST_CASE("momentum taker trades its model's return prediction") {
  const ModelFile file(replaced(replaced(replaced(kModel, "fill_markout_bps", "return_bps"), "intercept = 1.5", "intercept = 0"), "0.1 0.5 2", "0 0.5 10"));
  const std::string keys = "model = " + file.path + "\nmargin_bps = 0\nmax_clipped = 0\n";
  Market m;
  m.f[F::ImbL1] = 0.9;  // 18 bps against a round trip of 19.09
  CHECK_FALSE(m.ask(*strategy("momentum_taker", keys))[Side::Buy].active());
  m.f[F::ImbL1] = 1.0;
  const Intent q = m.ask(*strategy("momentum_taker", keys));
  CHECK(q[Side::Buy].edge_bps == Approx(20 - 2 * (m.half() + 5.5)));
  CHECK_FALSE(q[Side::Sell].active());
  m.f[F::ImbL1] = -1.0;
  CHECK(m.ask(*strategy("momentum_taker", keys))[Side::Sell].active());
  m.f[F::ImbL1] = 3.0;  // beyond the clipping range
  CHECK_FALSE(m.ask(*strategy("momentum_taker", keys))[Side::Buy].active());
}

// ---- allocation --------------------------------------------------------------------------------

namespace {

QuoteIntent passive(Ticks px, Lots qty, double edge, double confidence = 1) { return {px, qty, Tif::PostOnly, 0, edge, confidence}; }
QuoteIntent ioc(Ticks px, Lots qty, double edge) { return {px, qty, Tif::Ioc, 0, edge, 1}; }

struct AllocRig : Market {
  AllocatorConfig cfg;
  std::array<Intent, 3> in{};
  std::unique_ptr<StrategyAllocator> a;
  Intent combine() {
    if (!a) a = std::make_unique<StrategyAllocator>(cfg, in.size());
    Intent out;
    a->combine(in, context(), out);
    return out;
  }
};

}  // namespace

TEST_CASE("allocator: best confidence-weighted edge wins each side; sizes are not added") {
  AllocRig r;
  r.in[0][Side::Buy] = passive(1236, 100, 3, 0.5);
  r.in[1][Side::Buy] = passive(1235, 70, 2, 1.0);
  r.in[2][Side::Sell] = passive(1237, 50, 1, 1.0);
  const Intent q = r.combine();
  CHECK(q[Side::Buy].strategy == 1);
  CHECK(q[Side::Buy].qty == 70);
  CHECK(q[Side::Buy].px == 1235);
  CHECK(q[Side::Sell].strategy == 2);
}

TEST_CASE("allocator: negative edges, not-a-number and idle strategies") {
  AllocRig r;
  r.in[0][Side::Buy] = passive(1236, 100, -2, 0.5);  // worse than the same loss held with confidence
  r.in[1][Side::Buy] = passive(1236, 100, -2, 1.0);
  CHECK(r.combine()[Side::Buy].strategy == 1);
  r.in[2][Side::Buy] = passive(1236, 100, std::nan(""), 1.0);
  CHECK(r.combine()[Side::Buy].strategy == 1);
  r.in = {};
  CHECK_FALSE(r.combine()[Side::Buy].active());
}

TEST_CASE("allocator: no self-crossing") {
  AllocRig r;
  r.in[0][Side::Buy] = ioc(1237, 100, 5);       // would lift strategy 1's offer
  r.in[1][Side::Sell] = passive(1237, 100, 1);
  Intent q = r.combine();
  CHECK(q[Side::Buy].active());
  CHECK_FALSE(q[Side::Sell].active());
  r.in[1][Side::Sell] = passive(1237, 100, 9);
  q = r.combine();
  CHECK_FALSE(q[Side::Buy].active());
  CHECK(q[Side::Sell].active());
  r.in[1][Side::Sell] = passive(1238, 100, 1);  // one tick apart is fine
  q = r.combine();
  CHECK((q[Side::Buy].active() && q[Side::Sell].active()));
}

TEST_CASE("allocator: result always fits the remaining position room") {
  AllocRig r;
  r.limit = 1000;
  r.in[0][Side::Buy] = passive(1236, 800, 1);
  r.in[0][Side::Sell] = passive(1237, 800, 1);
  for (const Lots pos : {0, 500, 1000, 1200, -900, -1000}) {
    r.position = pos;
    const Intent q = r.combine();
    INFO("position ", pos);
    CHECK(q[Side::Buy].qty == std::clamp<Lots>(1000 - pos, 0, 800));
    CHECK(q[Side::Sell].qty == std::clamp<Lots>(1000 + pos, 0, 800));
  }
}

TEST_CASE("allocator: an exit outranks a better scored quote, but only if it really is an exit") {
  AllocRig r;
  r.position = 300;
  r.in[0][Side::Sell] = passive(1237, 100, 8);
  r.in[1][Side::Sell] = ioc(1235, 300, -9);
  CHECK(r.combine()[Side::Sell].strategy == 1);
  r.in[2][Side::Buy] = passive(1236, 100, 50);  // crosses the exit: the exit still wins
  CHECK_FALSE(r.combine()[Side::Buy].active());
  r.in[2] = {};
  r.position = 200;                             // 300 would flip the position: an ordinary order
  CHECK(r.combine()[Side::Sell].strategy == 0);
}

TEST_CASE("allocator: regime multipliers") {
  const std::vector<std::string> names = {"maker", "taker", "third"};
  const Config c = Config::parse("[allocator]\nmult_high_vol = 0.5\nmult_maker_high_vol = 0\nmult_taker_trending = 4\n");
  AllocRig r;
  r.cfg = AllocatorConfig::from_config(c, names);
  CHECK_NOTHROW(c.check_all_used());
  r.in[0][Side::Buy] = passive(1236, 100, 10);
  r.in[1][Side::Buy] = passive(1236, 100, 3);
  r.in[2][Side::Buy] = passive(1236, 100, 5);
  CHECK(r.combine()[Side::Buy].strategy == 0);
  r.regime.flags = kRegimeHighVol;  // maker off; 1.5 against 2.5
  CHECK(r.combine()[Side::Buy].strategy == 2);
  r.regime.flags = kRegimeHighVol | kRegimeTrending;  // multipliers compound: 6 against 2.5
  CHECK(r.combine()[Side::Buy].strategy == 1);
  CHECK_THROWS(AllocatorConfig::from_config(Config::parse("[allocator]\nmult_high_vol = -1\n"), names));
}

TEST_CASE("allocator: significant losses suspend, noise does not, and the record restarts clean") {
  AllocRig r;
  r.in[0][Side::Buy] = passive(1236, 100, 5);
  r.in[1][Side::Buy] = passive(1236, 100, 1);
  CHECK(r.combine()[Side::Buy].strategy == 0);

  std::mt19937_64 rng(2);
  std::normal_distribution<double> noise(0, 10);
  for (int i = 0; i < 2000; ++i) r.a->on_fill_markout(1, noise(rng) + 0.5);
  CHECK_FALSE(r.a->suspended(1));
  for (int i = 0; i < 49; ++i) r.a->on_fill_markout(0, -5 + 0.1 * noise(rng));
  CHECK_FALSE(r.a->suspended(0));  // overwhelming, but too few fills to judge
  CHECK(r.a->stats(0).multiplier == 1);
  r.a->on_fill_markout(0, -5);
  CHECK(r.a->suspended(0));
  CHECK(r.a->stats(0).suspensions == 1);
  CHECK(r.combine()[Side::Buy].strategy == 1);

  r.position = 100;  // while suspended it may close, not open
  r.in[1] = {};
  r.in[0][Side::Sell] = ioc(1235, 100, -9);
  const Intent q = r.combine();
  CHECK_FALSE(q[Side::Buy].active());
  CHECK(q[Side::Sell].active());

  r.a->on_fill_markout(0, -5);  // a straggler from before
  r.now += 3601 * kSecond;
  r.in[0][Side::Sell] = {};
  CHECK(r.combine()[Side::Buy].strategy == 0);
  CHECK(r.a->stats(0).fills == 0);
}

TEST_CASE("allocator: mild losses reduce the multiplier towards its floor, gains never raise it above one") {
  AllocatorConfig cfg;
  cfg.memory_fills = 1e6;
  StrategyAllocator a(cfg, 2);
  for (int i = 0; i < 300; ++i) {
    a.on_fill_markout(0, i % 2 ? 9.0 : -11.0);  // mean -1, sd 10, n_eff 100: t = -1
    a.on_fill_markout(1, i % 2 ? 19.0 : 1.0);
  }
  CHECK(a.stats(0).mean_bps == Approx(-1).epsilon(0.01));
  CHECK(a.stats(0).t_stat == Approx(-1).epsilon(0.01));
  CHECK(a.stats(0).multiplier == Approx(1 - 0.75 / 3).epsilon(0.01));
  CHECK(a.stats(1).multiplier == 1);
  a.on_fill_markout(0, std::nan(""));
  CHECK(std::isfinite(a.stats(0).mean_bps));
}

// Replay driver and run recorder: event order, causality, determinism, file handling, live stepping.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <vector>

#include "hft/core/clock.hpp"
#include "hft/sim/recorder.hpp"
#include "hft/sim/replay.hpp"

#ifndef HFT_SOURCE_DIR
#define HFT_SOURCE_DIR "."
#endif

using namespace hft;
namespace fs = std::filesystem;

namespace {

constexpr Nanos kMs = kMilli;
constexpr Nanos kT0 = 1'700'000'000 * kSecond;
using Levels = std::vector<Level>;
using Messages = std::vector<std::unique_ptr<MdMsg>>;

const InstrumentSpec kA = InstrumentSpec::make("AAAUSDT", 0.01, 1, 0);
const InstrumentSpec kB = InstrumentSpec::make("BBBUSDT", 0.05, 0.1, 0);

struct TempDir {
  fs::path path;
  TempDir() {
    std::string t = (fs::temp_directory_path() / "hft-replay-XXXXXX").string();
    if (!::mkdtemp(t.data())) throw std::runtime_error("mkdtemp failed");
    path = t;
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
  std::string operator/(const std::string& name) const { return (path / name).string(); }
};

std::string slurp(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::unique_ptr<MdMsg> book_msg(Nanos exch, Nanos pub, MsgType type, std::uint64_t seq, const Levels& bids, const Levels& asks) {
  auto m = std::make_unique<MdMsg>();
  m->h = {exch, pub, seq, static_cast<std::uint16_t>(bids.size()), static_cast<std::uint16_t>(asks.size()), type, 0, 0, 0};
  std::size_t n = 0;
  for (const auto* side : {&bids, &asks}) for (const Level& l : *side) m->levels[n++] = l;
  return m;
}
std::unique_ptr<MdMsg> trade_msg(Nanos exch, Side aggressor, Ticks px, std::uint32_t qty) {
  auto m = std::make_unique<MdMsg>();
  m->h = {exch, exch, 0, 1, 0, MsgType::Trade, 0, static_cast<std::uint8_t>(aggressor == Side::Sell ? kFlagAggressorSell : 0), 0};
  m->levels[0] = {px, qty};
  return m;
}
void save(const std::string& path, const InstrumentSpec& spec, const Messages& msgs) {
  EventLogWriter w(path, spec);
  for (const auto& m : msgs) w.write(*m);
  w.finalise();
}

SimConfig sim_config(Nanos order, Nanos ack) {
  SimConfig c;
  c.order_latency.base = order;
  c.ack_latency.base = ack;
  c.fees = {2.0, 5.5};
  return c;
}
ReplayConfig replay_config(Nanos book, Nanos trade, Nanos timer = 0) {
  ReplayConfig c;
  c.book_latency.base = book;
  c.trade_latency.base = trade;
  c.timer_interval = timer;
  c.drain_ns = 20 * kMs;
  return c;
}

// Writes down everything it is told, with times in ms relative to kT0.
struct Scribe : ITradingEngine {
  std::vector<std::string> log;
  std::vector<std::pair<Nanos, MsgHeader>> md;
  static std::string at(Nanos t) { return "@" + std::to_string((t - kT0) / kMs); }
  void on_md(const MdMsg& m, Nanos now) override {
    md.emplace_back(now, m.h);
    log.push_back((m.h.type == MsgType::Trade ? "trade" : "book") + std::to_string(m.h.instr) + at(now));
  }
  void on_exec(const ExecReport& r) override { log.push_back("exec" + std::to_string(r.id) + at(r.recv_ns)); }
  void on_account(const AccountSnapshot& s) override { log.push_back("account" + at(s.recv_ns)); }
  void on_gateway_state(bool up, Nanos now) override { log.push_back((up ? "up" : "down") + at(now)); }
  void on_funding(InstrId i, double rate, Nanos now) override {
    std::ostringstream s;
    s << "funding" << int{i} << ":" << rate << at(now);
    log.push_back(s.str());
  }
  void on_timer(Nanos now) override { log.push_back("timer" + at(now)); }
};

}  // namespace

TEST_CASE("all sources merge into one order, at local times, with instrument ids restored") {
  TempDir tmp;
  Messages a, b;
  a.push_back(book_msg(kT0 + 10 * kMs, kT0 + 12 * kMs, MsgType::Snapshot, 1, {{100, 5}}, {{101, 5}}));
  a.push_back(trade_msg(kT0 + 20 * kMs, Side::Sell, 100, 2));
  a.push_back(book_msg(kT0 + 20 * kMs, kT0 + 24 * kMs, MsgType::Delta, 2, {{100, 3}}, {}));
  b.push_back(book_msg(kT0 + 11 * kMs, kT0 + 11 * kMs, MsgType::Bbo, 1, {{50, 5}}, {{51, 5}}));
  b.push_back(trade_msg(kT0 + 21 * kMs, Side::Buy, 51, 1));
  save(tmp / "a.evt", kA, a);
  save(tmp / "b.evt", kB, b);
  std::ofstream(tmp / "funding.csv") << kT0 - kMs << ",0.5\n" << kT0 + 25 * kMs << ",0.0001\n";

  const std::vector<InstrumentSpec> specs = {kA, kB};
  SimExchange ex(sim_config(0, 0), specs);
  Scribe e;
  ReplayDriver driver(replay_config(5 * kMs, 5 * kMs, 10 * kMs), ex, e);
  const std::vector<SymbolSource> src = {{{tmp / "a.evt"}, tmp / "funding.csv"}, {{tmp / "b.evt"}, ""}};
  const ReplayStats st = driver.run(src);

  // The print at 20 reaches us (25) before the book update that already contains it (29). Funding and
  // the print tie at 25: funding first. Funding from before the first message is not replayed.
  CHECK((e.log == std::vector<std::string>{"book1@16", "book0@17", "timer@20", "funding0:0.0001@25", "trade0@25", "trade1@26",
                                           "book0@29", "timer@30", "timer@40"}));
  CHECK(st.books == 3);
  CHECK(st.trades == 2);
  CHECK(st.fundings == 1);
  CHECK(st.first_exch_ns == kT0 + 10 * kMs);
  CHECK(st.last_exch_ns == kT0 + 21 * kMs);
  CHECK(st.out_of_order == 0);
}

TEST_CASE("days chain into one stream; unsuitable files are refused before the run starts") {
  TempDir tmp;
  Messages d1, d2;
  d1.push_back(book_msg(kT0, kT0, MsgType::Snapshot, 7, {{100, 5}}, {{101, 5}}));
  d1.push_back(book_msg(kT0 + 10 * kMs, kT0 + 60 * kMs, MsgType::Delta, 8, {{100, 6}}, {}));
  d2.push_back(book_msg(kT0 + 20 * kMs, kT0 + 21 * kMs, MsgType::Snapshot, 1, {{100, 7}}, {{101, 5}}));
  d2.push_back(book_msg(kT0 + 70 * kMs, kT0 + 70 * kMs, MsgType::Delta, 2, {{100, 8}}, {}));
  save(tmp / "d1.evt", kA, d1);
  save(tmp / "d2.evt", kA, d2);
  auto run = [&](const InstrumentSpec& spec, const std::vector<std::string>& files) {
    SimExchange ex(sim_config(0, 0), std::span(&spec, 1));
    Scribe e;
    const std::vector<SymbolSource> src = {{files, ""}};
    ReplayDriver(replay_config(0, 0), ex, e).run(src);
    return e;
  };
  // The last update of day one is published after day two began: the stream stays in venue order.
  const Scribe e = run(kA, {tmp / "d1.evt", tmp / "d2.evt"});
  CHECK((e.log == std::vector<std::string>{"book0@0", "book0@60", "book0@60", "book0@70"}));
  CHECK(e.md[1].second.seq == 8);
  CHECK(e.md[2].second.seq == 1);

  // Day one may run a little into day two, which opens with a full snapshot; a long overlap is an error.
  Messages late;
  late.push_back(book_msg(kT0, kT0, MsgType::Snapshot, 7, {{100, 5}}, {{101, 5}}));
  late.push_back(book_msg(kT0 + 10 * kMs, kT0 + 60 * kMs, MsgType::Delta, 8, {{100, 6}}, {}));
  late.push_back(book_msg(kT0 + 30 * kMs, kT0 + 31 * kMs, MsgType::Delta, 9, {{100, 9}}, {}));
  save(tmp / "late.evt", kA, late);
  CHECK(run(kA, {tmp / "late.evt", tmp / "d2.evt"}).log == e.log);
  late.push_back(book_msg(kT0 + 6 * kSecond, kT0 + 6 * kSecond, MsgType::Delta, 10, {{100, 9}}, {}));
  save(tmp / "later.evt", kA, late);
  CHECK_THROWS(run(kA, {tmp / "later.evt", tmp / "d2.evt"}));

  CHECK_THROWS(run(kA, {tmp / "d2.evt", tmp / "d1.evt"}));
  CHECK_THROWS(run(kA, {tmp / "d1.evt", tmp / "missing.evt"}));
  CHECK_THROWS(run(kB, {tmp / "d1.evt"}));
  CHECK_THROWS(run(InstrumentSpec::make("AAAUSDT", 0.001, 1), {tmp / "d1.evt"}));
  CHECK_THROWS(run(kA, {}));
}

TEST_CASE("a replay can start and stop in the middle of a log") {
  TempDir tmp;
  Messages d;
  d.push_back(book_msg(kT0, kT0, MsgType::Snapshot, 1, {{100, 5}, {99, 4}}, {{101, 5}}));
  d.push_back(trade_msg(kT0 + 5 * kMs, Side::Sell, 100, 1));
  d.push_back(book_msg(kT0 + 900 * kMs, kT0 + 901 * kMs, MsgType::Delta, 2, {{99, 0}, {98, 9}}, {{102, 3}}));
  d.push_back(book_msg(kT0 + 1100 * kMs, kT0 + 1100 * kMs, MsgType::Delta, 3, {{100, 6}}, {}));
  d.push_back(trade_msg(kT0 + 1200 * kMs, Side::Sell, 100, 1));
  d.push_back(trade_msg(kT0 + 3000 * kMs, Side::Sell, 100, 1));
  save(tmp / "d.evt", kA, d);
  SimExchange ex(sim_config(0, 0), std::span(&kA, 1));
  struct : Scribe {
    L2Book book;
    void on_md(const MdMsg& m, Nanos now) override {
      if (m.is_book()) CHECK((book.apply(m) == BookStatus::Ok));
      Scribe::on_md(m, now);
    }
  } e;
  ReplayConfig c = replay_config(0, 0);
  c.start_ns = kT0 + kSecond;
  c.end_ns = kT0 + 2 * kSecond;
  const std::vector<SymbolSource> src = {{{tmp / "d.evt"}, ""}};
  const ReplayStats st = ReplayDriver(c, ex, e).run(src);
  // The opening snapshot keeps the timestamps of the update it stands for; later deltas apply to it.
  CHECK((e.log == std::vector<std::string>{"book0@901", "book0@1100", "trade0@1200"}));
  CHECK(st.messages() == 3);
  CHECK(e.book.bids().size() == 2);
  CHECK(e.book.bids().qty_at(98) == 9);
  CHECK(e.book.bids().qty_at(100) == 6);
  CHECK(e.book.asks().qty_at(102) == 3);
  c.start_ns = kT0 + 10 * kSecond;
  c.end_ns = kT0 + 20 * kSecond;
  CHECK_THROWS(ReplayDriver(c, ex, e).run(src));
}

TEST_CASE("UTC parsing") {
  CHECK(parse_utc("1970-01-01") == 0);
  CHECK(parse_utc("2026-12-14") == 1797206400 * kSecond);
  CHECK(parse_utc("2026-12-14T01:02:03") == (1797206400 + 3723) * kSecond);
  for (const char* bad : {"2026-13-01", "2026-02-30", "yesterday", "2026-12-14T25:00:00", "2026-12-14T01"}) CHECK_THROWS(parse_utc(bad));
}

// ---- causality ----------------------------------------------------------------------------------------

namespace {

// Coherent random market: a book update roughly every 100 ms, published with a delay, prints between.
Messages random_market(std::uint64_t seed, int updates, bool delayed_publication = true) {
  sim::Rng rng(seed, 5);
  auto below = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng.next() % n); };
  Messages out;
  std::map<Ticks, std::uint32_t> shown[2];
  Ticks mid = 1000;
  Nanos t = kT0;
  for (int u = 0; u < updates; ++u) {
    const Nanos next = t + 95 * kMs + below(10) * kMs;
    std::vector<Nanos> times;
    for (std::uint32_t k = below(6); k > 0; --k) times.push_back(t + 1 + below(static_cast<std::uint32_t>((next - t) / 1000)) * 1000);
    std::sort(times.begin(), times.end());
    for (const Nanos p : times) {
      const bool sell = below(2) != 0;
      out.push_back(trade_msg(p, sell ? Side::Sell : Side::Buy, mid + (sell ? -1 : 1) * static_cast<Ticks>(1 + below(3)), 1 + below(40)));
    }
    t = next;
    mid += static_cast<Ticks>(below(3)) - 1;
    Levels lv[2];
    for (int s = 0; s < 2; ++s) {
      std::map<Ticks, std::uint32_t> fresh;
      for (int k = 1; k <= 8; ++k) if (const auto q = k == 8 ? 5 : below(40)) fresh[mid + (s == 0 ? -k : k)] = q;
      for (const auto& [p, q] : shown[s]) if (u > 0 && !fresh.count(p)) lv[s].push_back({p, 0});
      for (const auto& [p, q] : fresh) lv[s].push_back({p, q});
      shown[s] = fresh;
    }
    const Nanos pub = t + (delayed_publication ? (5 + below(40)) * kMs : 0);
    out.push_back(book_msg(t, pub, u == 0 ? MsgType::Snapshot : MsgType::Delta, static_cast<std::uint64_t>(u + 1), lv[0], lv[1]));
  }
  return out;
}

// Trades at random on what it has been told. `blind` ignores its own reports when deciding.
struct RandomTrader : ITradingEngine {
  IOrderGateway& gw;
  const SimExchange& ex;
  std::vector<InstrumentSpec> specs;
  sim::Rng rng;
  bool blind;
  RunRecorder* rec = nullptr;
  std::array<L2Book, 2> book;
  std::array<bool, 2> ioc_pending{};
  std::array<Lots, 2> position{};
  std::map<OrderId, OrderRequest> sent;
  std::vector<OrderId> passive;
  std::vector<ExecReport> fills;
  OrderId next = 0;
  int venue_ahead_of_client = 0;
  double fees = 0;

  RandomTrader(IOrderGateway& g, const SimExchange& x, std::vector<InstrumentSpec> s, std::uint64_t seed, bool b = false)
      : gw(g), ex(x), specs(std::move(s)), rng(seed, 6), blind(b) {}
  std::uint32_t below(std::uint32_t n) { return static_cast<std::uint32_t>(rng.next() % n); }
  void note(Nanos now) { if (ex.market_ns() > now) ++venue_ahead_of_client; }

  void on_md(const MdMsg& m, Nanos now) override {
    note(now);
    const InstrId i = m.h.instr;
    if (m.is_book()) book[i].apply(m);
    if (!book[i].valid()) return;
    const std::uint32_t dice = below(10);
    OrderRequest o;
    o.instr = i;
    o.side = below(2) ? Side::Buy : Side::Sell;
    o.qty = 1 + below(30);
    o.decision_ns = now;
    const Ticks own = book[i].side(o.side).best().px, opp = book[i].side(opposite(o.side)).best().px;
    if (dice == 0 && (blind || !ioc_pending[i])) {
      o.tif = Tif::Ioc;
      o.px = opp + sign(o.side) * static_cast<Ticks>(below(3));
    } else if (dice <= 3) {
      o.tif = Tif::PostOnly;
      o.px = own + sign(o.side) * (static_cast<Ticks>(below(3)) - 1);
    } else if (dice == 4 && !passive.empty()) {
      const OrderId id = passive[below(static_cast<std::uint32_t>(passive.size()))];
      gw.cancel(id, sent[id].instr, now);
      return;
    } else {
      return;
    }
    o.id = ++next;
    if (!gw.send(o, now)) return;
    sent[o.id] = o;
    if (o.tif == Tif::Ioc) ioc_pending[i] = true;
    else passive.push_back(o.id);
  }
  void on_exec(const ExecReport& r) override {
    note(r.recv_ns);
    const OrderRequest& o = sent.at(r.id);
    const bool done = r.type == ExecType::Reject || r.type == ExecType::Cancelled || (r.type == ExecType::Fill && r.leaves_qty == 0);
    if (done && o.tif == Tif::Ioc) ioc_pending[o.instr] = false;
    if (r.type != ExecType::Fill) return;
    fills.push_back(r);
    position[r.instr] += sign(r.side) * r.last_qty;
    fees += r.fee;
    if (!rec) return;
    const InstrumentSpec& s = specs[r.instr];
    FillRow f;
    f.recv_ns = r.recv_ns, f.exch_ns = r.exch_ns, f.symbol = s.symbol, f.side = r.side, f.px = s.price(r.last_px), f.qty = s.qty(r.last_qty);
    f.notional = s.notional(r.last_px, r.last_qty), f.fee = r.fee, f.maker = r.maker, f.strategy = "random", f.order_id = r.id;
    f.exec_id = r.exec_id, f.mid = s.price(book[r.instr].mid()), f.position_after = s.qty(position[r.instr]);
    rec->fill(f);
  }
  void on_account(const AccountSnapshot& s) override { note(s.recv_ns); }
  void on_gateway_state(bool, Nanos now) override { note(now); }
  void on_funding(InstrId, double, Nanos now) override { note(now); }
  void on_timer(Nanos now) override {
    note(now);
    if (!rec) return;
    EquityRow e;
    e.ts_ns = now, e.fees = fees, e.equity = 1000 - fees, e.strategy_pnl = std::span(&e.equity, 1);
    rec->equity(e);
  }
};

// A gateway through which every order reaches the venue earlier than physics allows.
struct TimeMachine : IOrderGateway {
  SimExchange& ex;
  Nanos cheat;
  TimeMachine(SimExchange& e, Nanos c) : ex(e), cheat(c) {}
  bool send(const OrderRequest& o, Nanos now) override { return ex.send(o, now - cheat); }
  bool cancel(OrderId id, InstrId i, Nanos now) override { return ex.cancel(id, i, now); }
  bool cancel_all(Nanos now) override { return ex.cancel_all(now); }
  bool request_account(Nanos now) override { return ex.request_account(now); }
  bool connected() const override { return ex.connected(); }
};

// Re-derives from the raw messages alone what each order may have met, given that it arrived
// `latency` after the decision, and counts every fill that this does not allow.
int violations(const RandomTrader& t, const std::array<const Messages*, 2>& raw, Nanos latency) {
  int bad = 0;
  std::map<OrderId, std::vector<ExecReport>> by_order;
  for (const ExecReport& f : t.fills) by_order[f.id].push_back(f);
  for (InstrId i = 0; i < 2; ++i) {
    std::vector<const OrderRequest*> iocs;
    for (const auto& [id, o] : t.sent) if (o.instr == i && o.tif == Tif::Ioc) iocs.push_back(&o);
    std::map<Ticks, std::uint32_t> side[2];
    std::size_t k = 0;
    for (const auto& m : *raw[i]) {
      if (!m->is_book()) continue;
      for (int s = 0; s < 2; ++s)
        for (const Level& l : s == 0 ? m->bids() : m->asks()) { if (l.qty) side[s][l.px] = l.qty; else side[s].erase(l.px); }
      for (; k < iocs.size() && iocs[k]->decision_ns + latency <= m->h.exch_ns; ++k) {  // this is its book
        const OrderRequest& o = *iocs[k];
        std::vector<Level> want;
        Lots rem = o.qty;
        auto take = [&](Ticks px, std::uint32_t q) {
          if (rem == 0 || px * sign(o.side) > o.px * sign(o.side)) return;
          want.push_back({px, static_cast<std::uint32_t>(std::min<Lots>(rem, q))});
          rem -= want.back().qty;
        };
        if (o.side == Side::Buy) for (const auto& [p, q] : side[1]) take(p, q);
        else for (auto it = side[0].rbegin(); it != side[0].rend(); ++it) take(it->first, it->second);
        const auto& got = by_order[o.id];
        bool same = got.size() == want.size();
        for (std::size_t n = 0; same && n < got.size(); ++n)
          same = got[n].last_px == want[n].px && got[n].last_qty == want[n].qty && got[n].exch_ns == m->h.exch_ns && !got[n].maker;
        bad += !same;
      }
    }
    for (; k < iocs.size(); ++k) bad += !by_order[iocs[k]->id].empty();  // no later book: no fill
  }
  // Passive fills need a cause: a print or quote that reached our price, stamped after our arrival.
  std::array<std::multimap<Nanos, const MdMsg*>, 2> at;
  for (InstrId i = 0; i < 2; ++i) for (const auto& m : *raw[i]) at[i].emplace(m->h.exch_ns, m.get());
  for (const ExecReport& f : t.fills) {
    const OrderRequest& o = t.sent.at(f.id);
    if (o.tif != Tif::PostOnly) continue;
    const int mul = sign(o.side);
    bool cause = false;
    const auto [lo, hi] = at[o.instr].equal_range(f.exch_ns);
    for (auto it = lo; it != hi; ++it) {
      const MdMsg& m = *it->second;
      if (m.h.type == MsgType::Trade) {
        const Ticks p = m.levels[0].px;
        cause |= p * mul < o.px * mul || (p == o.px && m.aggressor() == opposite(o.side));
      } else {
        cause = true;  // quote reached us: the price condition is covered by the simulator tests
      }
    }
    bad += !(cause && f.exch_ns > o.decision_ns + latency && f.last_px == o.px && f.maker);
  }
  return bad;
}

}  // namespace

TEST_CASE("causality: no order meets the market earlier than its own latency allows") {
  TempDir tmp;
  const Messages a = random_market(1, 3000), b = random_market(2, 3000);
  save(tmp / "a.evt", kA, a);
  save(tmp / "b.evt", kB, b);
  const std::vector<SymbolSource> src = {{{tmp / "a.evt"}, ""}, {{tmp / "b.evt"}, ""}};
  const std::vector<InstrumentSpec> specs = {kA, kB};
  for (const Nanos latency : {Nanos{0}, 3 * kMs, 70 * kMs, 260 * kMs}) {
    CAPTURE(latency);
    SimExchange ex(sim_config(latency, 4 * kMs), specs);
    RandomTrader t(ex, ex, specs, 3);
    ReplayDriver(replay_config(6 * kMs, 2 * kMs, 50 * kMs), ex, t).run(src);
    CHECK(t.venue_ahead_of_client == 0);
    CHECK(violations(t, {&a, &b}, latency) == 0);
    std::size_t maker = 0;
    for (const ExecReport& f : t.fills) maker += f.maker;
    CHECK(maker > 100);  // the check above is not vacuous
    CHECK(t.fills.size() - maker > 100);
    CHECK(ex.venue_position(0) == t.position[0]);
    CHECK(ex.venue_position(1) == t.position[1]);
  }
  // Power of the checker: the same run with orders that arrive 60 ms too early must be caught.
  SimExchange ex(sim_config(70 * kMs, 4 * kMs), specs);
  TimeMachine cheat(ex, 60 * kMs);
  RandomTrader t(cheat, ex, specs, 3);
  ReplayDriver(replay_config(6 * kMs, 2 * kMs), ex, t).run(src);
  CHECK(violations(t, {&a, &b}, 70 * kMs) > 50);
}

TEST_CASE("feed jitter keeps every stream in order and never delivers early") {
  TempDir tmp;
  const Messages a = random_market(4, 2000);
  save(tmp / "a.evt", kA, a);
  SimExchange ex(sim_config(0, 0), std::span(&kA, 1));
  Scribe e;
  ReplayConfig c = replay_config(6 * kMs, 2 * kMs);
  c.book_latency.jitter_median = c.trade_latency.jitter_median = 20 * kMs;
  c.book_latency.jitter_sigma = c.trade_latency.jitter_sigma = 1.2;
  c.drain_ns = 3600 * kSecond;
  const std::vector<SymbolSource> src = {{{tmp / "a.evt"}, ""}};
  ReplayDriver(c, ex, e).run(src);
  REQUIRE(e.md.size() == a.size());
  std::size_t next[2] = {0, 0};
  Nanos last = 0;
  for (const auto& [now, h] : e.md) {
    const bool trade = h.type == MsgType::Trade;
    std::size_t& k = next[trade];
    while ((a[k]->h.type == MsgType::Trade) != trade) ++k;
    CHECK(h.exch_ns == a[k]->h.exch_ns);  // same sequence as the log
    CHECK(h.seq == a[k]->h.seq);
    CHECK(now >= h.pub_ns + (trade ? 2 : 6) * kMs);
    CHECK(now >= last);
    last = now;
    ++k;
  }
}

TEST_CASE("determinism: a seed fixes every byte of the output, another seed changes it") {
  TempDir tmp;
  save(tmp / "a.evt", kA, random_market(8, 2000));
  save(tmp / "b.evt", kB, random_market(9, 2000));
  const std::vector<SymbolSource> src = {{{tmp / "a.evt"}, ""}, {{tmp / "b.evt"}, ""}};
  const std::vector<InstrumentSpec> specs = {kA, kB};
  auto run = [&](const std::string& name, std::uint64_t seed) {
    SimConfig c = sim_config(5 * kMs, 5 * kMs);
    c.seed = seed;
    c.order_latency.jitter_median = c.ack_latency.jitter_median = 3 * kMs;
    c.order_latency.jitter_sigma = c.ack_latency.jitter_sigma = 1;
    c.faults.duplicate_report_prob = c.faults.drop_report_prob = c.faults.reject_prob = 0.02;
    c.faults.disconnects_per_day = 2000;
    c.faults.disconnect_mean = 300 * kMs;
    SimExchange ex(c, specs);
    ReplayConfig r = replay_config(5 * kMs, 1 * kMs, 100 * kMs);
    r.book_latency.jitter_median = 2 * kMs;
    r.book_latency.jitter_sigma = 1;
    r.seed = seed;
    {
      RunRecorder rec(tmp / name, {"random"});
      RandomTrader t(ex, ex, specs, 3);
      t.rec = &rec;
      ReplayDriver(r, ex, t).run(src);
    }
    return slurp(tmp / name + "/fills.csv") + slurp(tmp / name + "/equity.csv");
  };
  const std::string first = run("r1", 1);
  CHECK(first.size() > 50'000);
  CHECK(first == run("r2", 1));
  CHECK(first != run("r3", 2));
}

// ---- live stepping -------------------------------------------------------------------------------------

TEST_CASE("live step: the venue sees the message first, then due reports, the message, the timer") {
  SimExchange ex(sim_config(1 * kMs, 2 * kMs), std::span(&kA, 1));
  struct : Scribe {
    SimExchange* ex = nullptr;
    void on_md(const MdMsg& m, Nanos now) override {
      Scribe::on_md(m, now);
      if (log.size() > 2) return;
      OrderRequest o;
      o.id = 1, o.px = 100, o.qty = 1;
      ex->send(o, now);
    }
  } e;
  e.ex = &ex;
  ReplayConfig c = replay_config(0, 0, 50 * kMs);
  c.live_settle_ns = 30 * kMs;
  ReplayDriver d(c, ex, e);
  d.step_live(*book_msg(kT0 + 100 * kMs, kT0 + 105 * kMs, MsgType::Snapshot, 1, {{100, 1}}, {{101, 5}}), kT0 + 105 * kMs);
  CHECK((e.log == std::vector<std::string>{"book0@105", "timer@105"}));
  d.poll_live(kT0 + 110 * kMs);  // arrived at 106, but a message from before 106 could still be on its way
  CHECK(e.log.size() == 2);
  d.poll_live(kT0 + 136 * kMs);
  CHECK(e.log.back() == "exec1@110");  // due at 108, but the engine has already lived through 110
  d.step_live(*trade_msg(kT0 + 150 * kMs, Side::Sell, 99, 5), kT0 + 155 * kMs);
  CHECK((std::vector<std::string>(e.log.end() - 3, e.log.end()) == std::vector<std::string>{"exec1@152", "trade0@155", "timer@155"}));
  d.step_live(*trade_msg(kT0 + 160 * kMs, Side::Sell, 99, 5), kT0 + 120 * kMs);  // receive clock stepped back
  CHECK(e.log.back() == "trade0@155");
}

TEST_CASE("live stepping reproduces the replay when messages arrive in venue order") {
  TempDir tmp;
  const Messages a = random_market(21, 3000, false);
  save(tmp / "a.evt", kA, a);
  const std::vector<SymbolSource> src = {{{tmp / "a.evt"}, ""}};
  const std::vector<InstrumentSpec> specs = {kA};
  auto trace = [](const RandomTrader& t) {
    std::ostringstream s;
    for (const ExecReport& f : t.fills) s << f.id << ' ' << f.last_px << ' ' << f.last_qty << ' ' << f.maker << ' ' << f.exch_ns << '\n';
    return s.str();
  };
  const SimConfig sc = sim_config(25 * kMs, 30 * kMs);
  ReplayConfig rc = replay_config(20 * kMs, 20 * kMs);
  rc.drain_ns = 10 * kSecond;  // both runs settle everything in flight

  SimExchange ex1(sc, specs);
  RandomTrader replayed(ex1, ex1, specs, 5, true);
  ReplayDriver(rc, ex1, replayed).run(src);

  SimExchange ex2(sc, specs);
  RandomTrader live(ex2, ex2, specs, 5, true);
  ReplayDriver d(rc, ex2, live);
  for (const auto& m : a) d.step_live(*m, m->h.exch_ns + 20 * kMs);
  d.poll_live(a.back()->h.exch_ns + 10 * kSecond);

  CHECK(replayed.fills.size() > 300);
  const bool identical = trace(replayed) == trace(live);
  CHECK(identical);
}

// ---- recorder ------------------------------------------------------------------------------------------

TEST_CASE("recorder writes the documented files") {
  TempDir tmp;
  const std::string dir = tmp / "runs/r1";
  {
    RunRecorder rec(dir, {"maker", "taker"});
    FillRow f;
    f.recv_ns = 2000, f.exch_ns = 1000, f.symbol = "ADAUSDT", f.side = Side::Sell, f.px = 1237 * 0.0001, f.qty = 10, f.notional = 1.237;
    f.fee = 1.237 * 2e-4, f.maker = true, f.strategy = "maker", f.order_id = 5, f.exec_id = 7, f.mid = 0.12365, f.position_after = -10;
    rec.fill(f);
    const double pnl[] = {1.5, -0.25};
    EquityRow e;
    e.ts_ns = 3000, e.equity = 10001.25, e.realized = 1.5, e.unrealized = 0.25, e.fees = 0.5, e.gross_exposure = 1.237, e.net_exposure = -1.237;
    e.open_orders = 2, e.strategy_pnl = pnl;
    rec.equity(e);
    e.strategy_pnl = {};
    CHECK_THROWS(rec.equity(e));
    rec.flush();
    CHECK(slurp(dir + "/fills.csv").size() > 150);  // visible while the run is still going
    rec.config("[a]\nb = 1\n");
    RunMeta m;
    m.run_id = "r\"1", m.mode = "backtest", m.config_hash = 0xabc, m.symbols = {"ADAUSDT"}, m.start_ns = 1, m.end_ns = 2, m.seed = 3;
    m.fees["ADAUSDT"] = {2, 5.5}, m.latency["order"] = {1000, 0, 0}, m.data_files = {"x.evt"}, m.build = "test";
    rec.meta(m);
    m.mode = "demo";
    CHECK_THROWS(rec.meta(m));
    RunSummary s;
    s.orders = 4, s.risk_rejects["MaxPosition"] = 2, s.regime_occupancy["Normal"] = 0.75, s.extra["bad"] = std::nan("");
    rec.summary(s);
    LatencyHistogram h;
    h.record(10);
    h.record(20);
    rec.latency({{"book", h}});
  }
  CHECK(slurp(dir + "/fills.csv") ==
        "recv_ns,exch_ns,symbol,side,px,qty,notional,fee,maker,strategy,order_id,exec_id,mid,position_after\n"
        "2000,1000,ADAUSDT,Sell,0.1237,10,1.237,0.0002474,1,maker,5,7,0.12365,-10\n");
  CHECK(slurp(dir + "/equity.csv") ==
        "ts_ns,equity,realized,unrealized,fees,funding,gross_exposure,net_exposure,drawdown,open_orders,pnl_maker,pnl_taker\n"
        "3000,10001.25,1.5,0.25,0.5,0,1.237,-1.237,0,2,1.5,-0.25\n");
  CHECK(slurp(dir + "/config.ini") == "[a]\nb = 1\n");
  CHECK(slurp(dir + "/meta.json") ==
        R"({"run_id":"r\"1","mode":"backtest","config_hash":"0000000000000abc","symbols":["ADAUSDT"],"start_ns":1,"end_ns":2,"seed":3,)"
        R"("fees":{"ADAUSDT":{"maker_bps":2,"taker_bps":5.5}},"latency":{"order":{"base_ns":1000,"jitter_median_ns":0,"jitter_sigma":0}},)"
        R"("data_files":["x.evt"],"build":"test"})" "\n");
  CHECK(slurp(dir + "/summary.json") ==
        R"({"orders":4,"acks":0,"rejects":0,"cancels":0,"fills":0,"risk_rejects":{"MaxPosition":2},"feed_faults":{},)"
        R"("regime_occupancy":{"Normal":0.75},"extra":{"bad":null}})" "\n");
  CHECK(slurp(dir + "/latency.json") == R"({"book":{"count":2,"mean":15,"p50":10,"p90":20,"p99":20,"p999":20,"max":20}})" "\n");
  CHECK_THROWS(RunRecorder(dir, {"maker", "taker"}));  // an earlier result is never overwritten silently
  CHECK_NOTHROW(RunRecorder(dir, {"maker", "taker"}, true));
  CHECK_THROWS(RunRecorder(tmp / "r2", {"a,b"}));
}

TEST_CASE("JSON escaping") {
  sim::JsonWriter j;
  j.begin_array().value("a\"b\\c\nd\x01").value(true).value(-3).null().value(0.1).value(INFINITY).begin_object().end_object().end_array();
  CHECK(j.str() == R"(["a\"b\\c\nd\u0001",true,-3,null,0.1,null,{}])");
}

// ---- one real day --------------------------------------------------------------------------------------

namespace {
// Keeps one lot at each touch, position limited to +-50 lots: the least that exercises the whole loop.
struct TouchEngine : ITradingEngine {
  IOrderGateway& gw;
  bool trade;
  L2Book book;
  struct Working { OrderId id = 0; Ticks px = 0; bool cancelling = false; } working[2];
  Lots position = 0;
  double fees = 0, notional = 0;
  std::uint64_t fills = 0, md = 0;
  OrderId next = 0;
  InstrumentSpec spec;
  TouchEngine(IOrderGateway& g, InstrumentSpec s, bool t) : gw(g), trade(t), spec(std::move(s)) {}
  void on_md(const MdMsg& m, Nanos now) override {
    ++md;
    if (!m.is_book()) return;
    book.apply(m);
    if (!trade || !book.valid()) return;
    for (const Side s : {Side::Buy, Side::Sell}) {
      Working& w = working[static_cast<int>(s)];
      const Ticks touch = book.side(s).best().px;
      if (w.id == 0) {
        if (position * sign(s) >= 50) continue;
        OrderRequest o;
        o.id = ++next, o.side = s, o.px = touch, o.qty = 1, o.decision_ns = now;
        if (gw.send(o, now)) w = {o.id, touch, false};
      } else if (w.px != touch && !w.cancelling) {
        w.cancelling = gw.cancel(w.id, 0, now);
      }
    }
  }
  void on_exec(const ExecReport& r) override {
    Working& w = working[static_cast<int>(r.side)];
    if (r.type == ExecType::Fill) {
      ++fills;
      position += sign(r.side) * r.last_qty;
      fees += r.fee;
      notional += spec.notional(r.last_px, r.last_qty);
    }
    const bool done = r.type == ExecType::Reject || r.type == ExecType::Cancelled || (r.type == ExecType::Fill && r.leaves_qty == 0);
    if (done && w.id == r.id) w = {};
  }
  void on_account(const AccountSnapshot&) override {}
  void on_gateway_state(bool, Nanos) override {}
  void on_funding(InstrId, double, Nanos) override {}
  void on_timer(Nanos) override {}
};
}  // namespace

TEST_CASE("smoke: one real ADAUSDT day") {
  const std::string file = std::string(HFT_SOURCE_DIR) + "/data/events/ADAUSDT_2026-11-25.evt";
  if (!fs::exists(file)) {
    MESSAGE("skipped: " << file << " not available");
    return;
  }
  const InstrumentSpec spec = InstrumentSpec::make("ADAUSDT", 0.0001, 1, 0);  // one-lot orders: no minimum notional
  const std::vector<SymbolSource> src = {{{file}, ""}};
  SimConfig sc = sim_config(5 * kMs, 5 * kMs);
  for (const bool trade : {false, true}) {
    SimExchange ex(sc, std::span(&spec, 1));
    TouchEngine e(ex, spec, trade);
    ReplayConfig rc = replay_config(5 * kMs, 5 * kMs, 100 * kMs);
    rc.drain_ns = 2 * kSecond;  // updates are published up to some 100 ms after the event
    ReplayDriver d(rc, ex, e);
    const Nanos t0 = mono_now();
    const ReplayStats st = d.run(src);
    const double seconds = static_cast<double>(mono_now() - t0) * 1e-9;
    CHECK(st.messages() > 500'000);
    CHECK(e.md == st.messages());
    CHECK(st.out_of_order == 0);
    CHECK(ex.stats().book_faults == 0);
    MESSAGE((trade ? "touch maker: " : "no orders:   ") << st.messages() << " messages in " << seconds << " s = "
            << static_cast<double>(st.messages()) / seconds / 1e6 << " M msg/s; orders " << ex.stats().orders << ", fills " << e.fills
            << ", post-only rejects " << ex.stats().rejects << ", participation " << ex.volume(0).participation());
    if (!trade) continue;
    CHECK(e.fills > 1000);
    CHECK(e.position == ex.venue_position(0));
    CHECK(e.fills == ex.stats().maker_fills);
    CHECK(ex.stats().taker_fills == 0);
    CHECK(e.fees == doctest::Approx(e.notional * 2e-4));
  }
}

// Write-ahead journal: round trips, torn and damaged files, real process kills, simulated power loss.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <signal.h>
#include <sys/wait.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

#include "hft/exec/journal.hpp"

using namespace hft;

namespace {

const std::vector<InstrumentSpec> kSpecs = {InstrumentSpec::make("ADAUSDT", 0.0001, 1), InstrumentSpec::make("BTCUSDT", 0.1, 0.001)};
constexpr Nanos kT0 = 1'000 * kSecond;
const std::vector<double> kMarks = {1234.5, 900'001.0};

struct TempFile {
  std::string path;
  explicit TempFile(const char* tag) : path((std::filesystem::temp_directory_path() / ("hft_jrnl_" + std::to_string(::getpid()) + "_" + tag)).string()) { std::filesystem::remove(path); }
  ~TempFile() { std::filesystem::remove(path); }
  std::string read() const { std::ifstream f(path, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
  void write(const std::string& bytes) const { std::ofstream(path, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size())); }
};

JournalOptions options(SyncMode m = SyncMode::None, std::size_t capacity = 4096) {
  JournalOptions o;
  o.capacity_records = capacity;
  o.sync = m;
  o.sync_interval = kMilli;
  return o;
}

struct State {
  std::array<Lots, 2> position{};
  double net = 0, fees = 0, funding = 0;
  std::size_t open = 0;
  std::uint64_t trips = 0;
  bool operator==(const State&) const = default;
};
State state_of(const OrderManager& oms, const Ledger& ledger) {
  const Pnl p = ledger.portfolio_pnl(kMarks);
  return {{oms.position(0), oms.position(1)}, p.net(), p.fees, p.funding, oms.open_count(), ledger.portfolio_trips().trips};
}

// A random trading session written the way the engine writes it. states[n] is the state after n records.
struct Session {
  OrderManager oms{kSpecs, 1};
  Ledger ledger{kSpecs};
  std::vector<State> states;
  std::uint64_t exec_id = 1;
  Nanos now = kT0;
  std::mt19937_64 rng;
  explicit Session(std::uint64_t seed) : rng(seed) {}

  std::int64_t uniform(std::int64_t a, std::int64_t b) { return std::uniform_int_distribution<std::int64_t>(a, b)(rng); }
  void mark(const JournalWriter& j) {
    states.resize(j.records() + 1);
    states.back() = state_of(oms, ledger);
  }
  void exec(JournalWriter& j, const ExecReport& r) {
    REQUIRE(j.append_exec(r));
    ledger.on_exec(r, oms.on_exec(r));
    mark(j);
  }
  void run(JournalWriter& j, std::uint64_t until_records) {
    if (states.empty()) mark(j);
    while (j.records() < until_records) {
      now += uniform(1, 100) * kMilli;
      const auto i = static_cast<InstrId>(uniform(0, 1));
      std::vector<Order*> open;
      oms.for_each_open(i, [&](Order& o) { open.push_back(&o); });
      const auto what = uniform(0, 19);
      if (what == 0) {
        REQUIRE(j.append_funding(i, 1e-4, kMarks[i], now));
        ledger.on_funding(i, 1e-4, kMarks[i]);
        mark(j);
      } else if (what == 1) {
        REQUIRE(j.append_adjust(i, kUnattributed, 7, 1000, now));
        ledger.adjust(i, kUnattributed, 7, 1000);
        oms.set_position(i, oms.position(i) + 7);
        mark(j);
      } else if (open.empty() || what < 7) {
        const OrderRequest r{oms.next_id(), i, uniform(0, 1) ? Side::Buy : Side::Sell, Tif::PostOnly, static_cast<StrategyId>(uniform(0, 2)), false,
                             static_cast<Ticks>(uniform(1000, 1100)), uniform(1, 500), now};
        REQUIRE(j.append_order(r, now));
        Order* o = oms.create(r, now);
        REQUIRE(o);
        mark(j);
        if (uniform(0, 9) == 0) { REQUIRE(j.append_not_sent(r.id, i, now)); oms.mark_not_sent(*o, now); mark(j); }
      } else {
        Order& o = *open[static_cast<std::size_t>(uniform(0, static_cast<std::int64_t>(open.size()) - 1))];
        ExecReport r;
        r.id = o.req.id; r.instr = i; r.side = o.req.side; r.exch_ns = now - kMilli; r.recv_ns = now;
        if (what < 10) { r.type = ExecType::Ack; exec(j, r); }
        else if (what < 12) { REQUIRE(j.append_cancel(o.req.id, i, now)); oms.mark_cancel_sent(o, now); mark(j); }
        else if (what < 14) { r.type = ExecType::Cancelled; r.cum_qty = o.cum_qty; exec(j, r); }
        else {
          r.type = ExecType::Fill;
          r.exec_id = exec_id++;
          r.last_px = o.req.px;
          r.last_qty = uniform(1, o.req.qty - o.cum_qty);
          r.cum_qty = o.cum_qty + r.last_qty;
          r.leaves_qty = o.req.qty - r.cum_qty;
          r.fee = 0.0003 * static_cast<double>(r.last_qty);
          r.maker = true;
          exec(j, r);
          if (uniform(0, 3) == 0) exec(j, r);  // duplicated report
        }
      }
    }
  }
};

struct Recovered {
  OrderManager oms{kSpecs, 1};
  Ledger ledger{kSpecs};
  RecoveryReport report;
  explicit Recovered(const std::string& path) { report = recover(path, oms, ledger); }
  State state() const { return state_of(oms, ledger); }
};

std::size_t offset_of(std::uint64_t record_index) { return sizeof(JournalHeader) + record_index * sizeof(JournalRecord); }
bool zero(const std::string& s, std::size_t from, std::size_t to) { return s.find_first_not_of('\0', from) >= to; }

}  // namespace

TEST_CASE("CRC-32C matches a bitwise reference") {
  const auto reference = [](const unsigned char* p, std::size_t n) {
    std::uint32_t c = ~0u;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u))); }
    return ~c;
  };
  CHECK(reference(reinterpret_cast<const unsigned char*>("123456789"), 9) == 0xE3069283u);  // published check value
  std::mt19937_64 rng(1);
  unsigned char block[128];
  for (int i = 0; i < 1000; ++i) {
    for (auto& b : block) b = static_cast<unsigned char>(rng());
    REQUIRE(detail::block_crc(block) == reference(block + 4, 124));
  }
}

TEST_CASE("every field survives the round trip") {
  TempFile f("fields");
  const OrderRequest o{42, 1, Side::Sell, Tif::Ioc, 3, true, 901'234, 5'000'000'000, 111};
  ExecReport e;
  e.id = 42; e.exec_id = 0xDEADBEEFCAFEull; e.instr = 1; e.side = Side::Sell; e.type = ExecType::Fill; e.reason = VenueReason::Other; e.maker = true;
  e.last_px = 901'235; e.last_qty = 7; e.cum_qty = 8; e.leaves_qty = 9; e.fee = -0.125; e.exch_ns = 222; e.recv_ns = 333;
  {
    JournalWriter j(f.path, options());
    CHECK(j.append_order(o, 1));
    CHECK(j.append_exec(e));
    CHECK(j.append_cancel(42, 1, 2));
    CHECK(j.append_cancel_all(3));
    CHECK(j.append_funding(1, -0.0001, 900'000.5, 4));
    CHECK(j.append_adjust(1, kUnattributed, -77, 900'000, 5));
    CHECK(j.append_not_sent(43, 0, 6));
    CHECK(j.records() == 7);
  }
  CHECK(std::filesystem::file_size(f.path) == offset_of(7));  // the unused reservation is returned
  const std::string image = f.read();
  std::vector<JournalRecord> r;
  CHECK_FALSE(scan_journal(image.data(), image.size(), [&](const JournalRecord& x) { r.push_back(x); }).torn_tail);
  REQUIRE(r.size() == 7);
  CHECK(r[0].type == JournalType::Order);
  CHECK(r[0].id == 42); CHECK(r[0].instr == 1); CHECK(r[0].side == 1); CHECK(static_cast<Tif>(r[0].code) == Tif::Ioc); CHECK(r[0].strategy == 3);
  CHECK(r[0].reduce_only == 1); CHECK(r[0].px == 901'234); CHECK(r[0].qty == 5'000'000'000); CHECK(r[0].exch_ns == 111); CHECK(r[0].ts_ns == 1);
  CHECK(r[1].exec_id == e.exec_id); CHECK(static_cast<ExecType>(r[1].code) == ExecType::Fill); CHECK(r[1].reason == VenueReason::Other); CHECK(r[1].maker == 1);
  CHECK(r[1].px == e.last_px); CHECK(r[1].qty == 7); CHECK(r[1].cum_qty == 8); CHECK(r[1].leaves_qty == 9); CHECK(r[1].value == -0.125);
  CHECK(r[1].exch_ns == 222); CHECK(r[1].ts_ns == 333);
  CHECK(r[4].value == -0.0001); CHECK(r[4].mark == 900'000.5);
  CHECK(r[5].strategy == kUnattributed); CHECK(r[5].qty == -77);
}

TEST_CASE("truncation at every byte of the last records recovers exactly the intact prefix") {
  for (std::uint64_t seed = 1; seed <= 3; ++seed) {
    CAPTURE(seed);
    TempFile f("trunc");
    Session s(seed);
    { JournalWriter j(f.path, options()); s.run(j, 400); }
    const std::string image = f.read();
    const std::uint64_t total = s.states.size() - 1;
    REQUIRE(image.size() == offset_of(total));
    CHECK(Recovered(f.path).state() == s.states[total]);

    for (std::size_t cut = offset_of(total - 5); cut <= image.size(); ++cut) {
      CAPTURE(cut);
      const std::uint64_t whole = (cut - offset_of(0)) / sizeof(JournalRecord);
      const std::size_t start = offset_of(whole);
      // Variant 1: the file ends there. Variant 2: the rest of the preallocated file is still zero, as
      // after a kill during the copy. If only zeros are missing, the record is in fact complete.
      for (const bool preallocated : {false, true}) {
        CAPTURE(preallocated);
        std::string cut_image = image.substr(0, cut);
        std::uint64_t expect = whole;
        bool torn = !zero(image, start, cut);
        if (preallocated) {
          cut_image.resize(image.size() + 4096, '\0');
          if (torn && zero(image, cut, start + sizeof(JournalRecord))) { ++expect; torn = false; }
        }
        f.write(cut_image);
        const Recovered r(f.path);
        REQUIRE(r.report.records == expect);
        REQUIRE(r.report.torn_tail == torn);
        REQUIRE(r.state() == s.states[expect]);
        REQUIRE(r.report.unresolved == r.oms.open_count());
        REQUIRE(r.oms.unknown_count() == r.oms.open_count());
      }
    }
  }
}

TEST_CASE("damage in the middle is refused, damage to the final record drops only that record") {
  TempFile f("damage");
  Session s(9);
  { JournalWriter j(f.path, options()); s.run(j, 60); }
  const std::string image = f.read();
  const std::uint64_t total = s.states.size() - 1;
  std::mt19937_64 rng(4);
  for (std::size_t byte = 0; byte < sizeof(JournalRecord); ++byte) {
    CAPTURE(byte);
    const char flip = static_cast<char>(1u << (rng() % 8));
    std::string bad = image;
    bad[offset_of(20) + byte] = static_cast<char>(bad[offset_of(20) + byte] ^ flip);
    f.write(bad);
    CHECK_THROWS_AS(Recovered{f.path}, JournalError);
    CHECK_THROWS_AS(JournalWriter(f.path, options(), JournalWriter::Open::Append), JournalError);
    CHECK(f.read() == bad);  // a refused file is evidence: not a byte of it changes

    bad = image;
    bad[offset_of(total - 1) + byte] = static_cast<char>(bad[offset_of(total - 1) + byte] ^ flip);
    f.write(bad);
    const Recovered r(f.path);
    CHECK(r.report.torn_tail);
    CHECK(r.state() == s.states[total - 1]);
  }
  SUBCASE("a missing record") {
    std::string bad = image;
    bad.erase(offset_of(30), sizeof(JournalRecord));
    f.write(bad);
    CHECK_THROWS_AS(Recovered{f.path}, JournalError);
  }
  SUBCASE("a zeroed record") {
    std::string bad = image;
    bad.replace(offset_of(30), sizeof(JournalRecord), sizeof(JournalRecord), '\0');
    f.write(bad);
    CHECK_THROWS_AS(Recovered{f.path}, JournalError);
  }
  SUBCASE("a replayed record") {
    std::string bad = image;
    bad.replace(offset_of(31), sizeof(JournalRecord), image.substr(offset_of(30), sizeof(JournalRecord)));
    f.write(bad);
    CHECK_THROWS_AS(Recovered{f.path}, JournalError);
  }
  SUBCASE("header") {
    for (const std::size_t n : {std::size_t{0}, std::size_t{5}, sizeof(JournalHeader) - 1}) { f.write(image.substr(0, n)); CHECK_THROWS_AS(Recovered{f.path}, JournalError); }
    for (std::size_t byte = 0; byte < sizeof(JournalHeader); ++byte) {
      std::string bad = image;
      bad[byte] = static_cast<char>(bad[byte] ^ 1);
      f.write(bad);
      CHECK_THROWS_AS(Recovered{f.path}, JournalError);
    }
  }
}

TEST_CASE("power loss: unsynced pages vanish at random; the result is an exact prefix or a refusal") {
  TempFile f("power");
  Session s(5);
  { JournalWriter j(f.path, options()); s.run(j, 600); }
  const std::string image = f.read();
  std::mt19937_64 rng(6);
  int refused = 0, recovered = 0;
  for (int trial = 0; trial < 300; ++trial) {
    std::string disk = image;
    const std::size_t synced_pages = 1 + rng() % 12;
    for (std::size_t p = synced_pages; p * 4096 < disk.size(); ++p)
      if (rng() % 3 == 0) std::fill(disk.begin() + static_cast<std::ptrdiff_t>(p * 4096), disk.begin() + static_cast<std::ptrdiff_t>(std::min(disk.size(), (p + 1) * 4096)), '\0');
    f.write(disk);
    try {
      const Recovered r(f.path);
      CHECK(r.state() == s.states[r.report.records]);
      CHECK(offset_of(r.report.records) >= std::min(image.size(), synced_pages * 4096));
      ++recovered;
    } catch (const JournalError&) { ++refused; }
  }
  CHECK(refused > 50);
  CHECK(recovered > 10);
}

TEST_CASE("SIGKILL during appends loses nothing that was acknowledged") {
  for (const SyncMode mode : {SyncMode::None, SyncMode::Background, SyncMode::EveryRecord}) {
    CAPTURE(static_cast<int>(mode));
    TempFile f("kill");
    const std::uint64_t enough = mode == SyncMode::EveryRecord ? 30 : 20'000;
    auto* acknowledged = static_cast<std::atomic<std::uint64_t>*>(::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    REQUIRE(acknowledged != MAP_FAILED);
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
      JournalWriter j(f.path, options(mode, 1 << 20));
      for (OrderId id = 1; id <= (1 << 20); ++id) {
        if (!j.append_order({id, 0, Side::Buy, Tif::PostOnly, 0, false, 1000, static_cast<Lots>(id), 0}, static_cast<Nanos>(id))) ::_exit(1);
        acknowledged->store(id);  // "the order has been sent"
      }
      ::pause();
      ::_exit(0);
    }
    for (int i = 0; i < 60'000 && acknowledged->load() < enough; ++i) ::usleep(1000);
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
    CHECK(WIFSIGNALED(status));
    const std::uint64_t promised = acknowledged->load();
    ::munmap(acknowledged, 4096);
    REQUIRE(promised >= enough);

    const std::string before = f.path + ".copy";
    std::filesystem::copy_file(f.path, before);
    std::uint64_t seen = 0;
    const detail::Fd fd(::open(before.c_str(), O_RDONLY));
    const JournalScan scan = detail::scan_journal_file(fd.get(), before, [&](const JournalRecord& r) { ++seen; REQUIRE(r.id == seen); REQUIRE(r.qty == static_cast<Lots>(seen)); });
    CHECK(scan.records >= promised);
    CHECK(scan.records <= promised + 1);
    {
      JournalWriter j(f.path, options(), JournalWriter::Open::Append);  // the restarted process goes on
      CHECK(j.records() == scan.records);
      CHECK(j.append_cancel_all(1));
    }
    const std::string image = f.read();
    CHECK(scan_journal(image.data(), image.size(), [](const JournalRecord&) {}).records == scan.records + 1);
    std::filesystem::remove(before);
  }
}

TEST_CASE("restart: torn tail dropped, numbering and ids continue, a second recovery sees both sessions") {
  TempFile f("restart");
  Session s(12);
  { JournalWriter j(f.path, options()); s.run(j, 100); }
  std::string image = f.read();
  const std::uint64_t total = s.states.size() - 1;
  f.write(image.substr(0, image.size() - 60));  // died while writing the last record

  Recovered r(f.path);
  CHECK(r.report.torn_tail);
  CHECK(r.report.records == total - 1);
  OrderId highest = 0;
  for (OrderId id = 1; id < 200; ++id) if (r.oms.find(id)) highest = id;
  {
    JournalWriter j(f.path, options(), JournalWriter::Open::Append);
    CHECK(j.records() == total - 1);
    const OrderRequest o{r.oms.next_id(), 0, Side::Buy, Tif::PostOnly, 0, false, 1000, 10, 0};
    CHECK(o.id > highest);
    REQUIRE(j.append_order(o, s.now));
    r.oms.create(o, s.now);
    ExecReport e;
    e.id = o.id; e.type = ExecType::Fill; e.exec_id = 1'000'000; e.last_px = 1000; e.last_qty = e.cum_qty = 10; e.recv_ns = e.exch_ns = s.now;
    REQUIRE(j.append_exec(e));
    r.ledger.on_exec(e, r.oms.on_exec(e));
  }
  const Recovered again(f.path);
  CHECK_FALSE(again.report.torn_tail);
  CHECK(again.state() == r.state());
}

TEST_CASE("reconciliation effects are replayed: adopted orders keep counting, gone orders stay gone") {
  TempFile f("reconcile");
  State live;
  {
    JournalWriter j(f.path, options());
    OrderManager oms(kSpecs, 10);
    Ledger ledger(kSpecs);
    const OrderRequest lost{oms.next_id(), 0, Side::Buy, Tif::PostOnly, 0, false, 1000, 50, 0};
    REQUIRE(j.append_order(lost, kT0));
    oms.mark_unknown(*oms.create(lost, kT0), kT0 + 2 * kSecond);
    AccountSnapshot s;
    s.exch_ns = s.recv_ns = kT0 + 3 * kSecond;
    s.complete = true;
    s.open[s.n_open++] = {5, 0, Side::Sell, 1010, 200, 80};
    const ReconcileResult r = oms.reconcile(s, s.recv_ns);
    CHECK(r.count(ReconcileAction::Gone) == 1);
    CHECK(r.count(ReconcileAction::Adopted) == 1);
    REQUIRE(j.append_reconcile(r, oms, s.recv_ns));
    ExecReport e;
    e.id = 5; e.side = Side::Sell; e.type = ExecType::Fill; e.exec_id = 1; e.last_px = 1010; e.last_qty = 20; e.cum_qty = 100; e.leaves_qty = 100;
    e.recv_ns = e.exch_ns = kT0 + 4 * kSecond;
    REQUIRE(j.append_exec(e));
    ledger.on_exec(e, oms.on_exec(e));
    live = state_of(oms, ledger);
    CHECK(live.position[0] == -20);
    CHECK(live.open == 1);
  }
  const Recovered r(f.path);
  CHECK(r.state() == live);
  CHECK(r.oms.find(5)->adopted);
  CHECK(r.oms.find(10)->state == OrderState::Cancelled);
  CHECK(r.ledger.owned(kUnattributed, 0).position() == -20);
}

TEST_CASE("opening rules: never overwrite, stop when full, report impossible locations") {
  TempFile f("open");
  {
    JournalWriter j(f.path, options(SyncMode::None, 2));
    CHECK(std::filesystem::file_size(f.path) == offset_of(2));  // space is reserved up front
    CHECK((std::filesystem::status(f.path).permissions() & std::filesystem::perms::others_all) == std::filesystem::perms::none);
    CHECK(j.append_cancel_all(1));
    CHECK(j.fill_ratio() == 0.5);
    CHECK(j.append_cancel_all(2));
    CHECK_FALSE(j.append_cancel_all(3));
    CHECK(j.healthy());
  }
  CHECK_THROWS_AS(JournalWriter(f.path, options()), JournalError);
  {
    JournalWriter j(f.path, options(SyncMode::None, 3), JournalWriter::Open::Append);  // a full journal can be continued
    for (int k = 3; k <= 5; ++k) CHECK(j.append_cancel_all(k));  // on top of what the old session used
    CHECK_FALSE(j.append_cancel_all(6));
  }
  CHECK_THROWS_AS(JournalWriter("/nonexistent/dir/x", options()), JournalError);
  CHECK_THROWS_AS(JournalWriter(f.path + ".none", options(), JournalWriter::Open::Append), JournalError);
  CHECK_THROWS_AS(Recovered{f.path + ".none"}, JournalError);
}

TEST_CASE("recovery needs fresh state and the same instruments") {
  TempFile f("fresh");
  Session s(2);
  { JournalWriter j(f.path, options()); s.run(j, 50); }
  CHECK_THROWS_AS(recover(f.path, s.oms, s.ledger), std::invalid_argument);
  const std::vector<InstrumentSpec> one = {kSpecs[0]};
  OrderManager oms(one, 1);
  Ledger ledger(one);
  CHECK_THROWS_AS(recover(f.path, oms, ledger), JournalError);
}

TEST_CASE("background sync runs alongside the writer") {
  TempFile f("background");
  JournalWriter j(f.path, options(SyncMode::Background, 1 << 16));
  for (int i = 0; i < 50'000; ++i) REQUIRE(j.append_cancel_all(i));
  CHECK(j.sync());
  CHECK(j.healthy());
  const std::string image = f.read();
  CHECK(scan_journal(image.data(), image.size(), [](const JournalRecord&) {}).records == 50'000);
}

TEST_CASE("configuration is read and validated") {
  const Config c = Config::parse("[journal]\ncapacity_records = 1000\nsync = every_record\nsync_interval_ms = 20\n");
  const JournalOptions o = JournalOptions::from_config(c);
  c.check_all_used();
  CHECK(o.capacity_records == 1000);
  CHECK(o.sync == SyncMode::EveryRecord);
  CHECK(o.sync_interval == 20 * kMilli);
  CHECK(JournalOptions::from_config(Config::parse("")).sync == SyncMode::Background);
  CHECK_THROWS(JournalOptions::from_config(Config::parse("[journal]\nsync = sometimes\n")));
  CHECK_THROWS(JournalOptions::from_config(Config::parse("[journal]\ncapacity_records = 0\n")));
}

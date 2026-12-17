// Market data: venue parser, order book, event log.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <random>
#include <vector>

#include "hft/md/book.hpp"
#include "hft/md/bybit_parser.hpp"
#include "hft/md/event_log.hpp"

using namespace hft;

namespace {

const InstrumentSpec kAda = InstrumentSpec::make("ADAUSDT", 0.0001, 1);

struct Parsed {
  ParseStatus status;
  std::vector<std::unique_ptr<MdMsg>> msgs;
};

// Parses from a heap block of exactly the input's size, so AddressSanitizer sees any over-read.
Parsed parse(std::string_view text, const InstrumentSpec& spec = kAda, Nanos recv = 0) {
  const std::unique_ptr<char[]> exact(new char[text.size()]);
  std::memcpy(exact.get(), text.data(), text.size());
  auto scratch = std::make_unique<MdMsg>();
  Parsed out;
  out.status = parse_bybit_fast({exact.get(), text.size()}, &spec, [&](std::string_view s) { return s == spec.symbol ? 0 : -1; }, recv,
                                *scratch, [&](const MdMsg& m) { out.msgs.push_back(std::make_unique<MdMsg>(m)); });
  return out;
}

std::string book_json(const std::string& bids, const std::string& asks, const std::string& type = "delta", int u = 7) {
  return R"({"topic":"orderbook.200.ADAUSDT","type":")" + type + R"(","ts":1797206400305,"data":{"s":"ADAUSDT","b":[)" + bids + R"(],"a":[)" + asks +
         R"(],"u":)" + std::to_string(u) + R"(,"seq":373592960234},"cts":1797206400275})";
}

const std::string kTrades =
    R"({"topic":"publicTrade.ADAUSDT","type":"snapshot","ts":1797206401390,"data":[)"
    R"({"T":1797206401383,"s":"ADAUSDT","S":"Buy","v":"23283","p":"0.1237","L":"ZeroPlusTick","i":"cb75","BT":false,"RPI":false},)"
    R"({"T":1797206401384,"s":"ADAUSDT","S":"Sell","v":"5","p":"0.1236","L":"MinusTick","i":"24c2","BT":false,"RPI":true}]})";

std::unique_ptr<MdMsg> message(MsgType type, std::uint64_t seq, const std::vector<Level>& bids, const std::vector<Level>& asks) {
  auto m = std::make_unique<MdMsg>();
  m->h = {static_cast<Nanos>(seq) * kMilli, 0, seq, static_cast<std::uint16_t>(bids.size()), static_cast<std::uint16_t>(asks.size()), type, 0, 0, 0};
  std::copy(bids.begin(), bids.end(), m->levels);
  std::copy(asks.begin(), asks.end(), m->levels + bids.size());
  return m;
}

}  // namespace

// ------------------------------------------------------------------ parser

TEST_CASE("parser: book delta") {
  const Parsed p = parse(book_json(R"(["0.1236","340008"],["0.1235","0"])", R"(["0.1237","419064"])"));
  REQUIRE(p.status == ParseStatus::Ok);
  REQUIRE(p.msgs.size() == 1);
  const MdMsg& m = *p.msgs[0];
  CHECK(m.h.type == MsgType::Delta);
  CHECK(m.h.seq == 7);
  CHECK(m.h.exch_ns == 1797206400275 * kMilli);  // matching-engine time, not publish time
  CHECK(m.h.pub_ns == 1797206400305 * kMilli);
  REQUIRE(m.bids().size() == 2);
  REQUIRE(m.asks().size() == 1);
  CHECK(m.bids()[0].px == 1236);
  CHECK(m.bids()[0].qty == 340008);
  CHECK(m.bids()[1].qty == 0);
  CHECK(m.asks()[0].px == 1237);
}

TEST_CASE("parser: snapshot, empty sides, live receive time, CRLF") {
  const Parsed p = parse(book_json("", "", "snapshot") + "\r", kAda, 42);
  REQUIRE(p.status == ParseStatus::Ok);
  CHECK(p.msgs.at(0)->h.type == MsgType::Snapshot);
  CHECK(p.msgs.at(0)->h.pub_ns == 42);
  CHECK(p.msgs.at(0)->bids().empty());
}

TEST_CASE("parser: one message per trade print") {
  const Parsed p = parse(kTrades, kAda, 99);
  REQUIRE(p.status == ParseStatus::Ok);
  REQUIRE(p.msgs.size() == 2);
  CHECK(p.msgs[0]->h.type == MsgType::Trade);
  CHECK(p.msgs[0]->aggressor() == Side::Buy);
  CHECK(p.msgs[0]->levels[0].px == 1237);
  CHECK(p.msgs[0]->levels[0].qty == 23283);
  CHECK(p.msgs[0]->h.exch_ns == 1797206401383 * kMilli);
  CHECK(p.msgs[0]->h.pub_ns == 99);
  CHECK((p.msgs[0]->h.flags & kFlagRpi) == 0);
  CHECK(p.msgs[1]->aggressor() == Side::Sell);
  CHECK((p.msgs[1]->h.flags & kFlagRpi) != 0);
}

TEST_CASE("parser: keys may come in another order") {
  const Parsed book = parse(R"({"topic":"orderbook.200.ADAUSDT","cts":1797206400275,"data":{"seq":1,"u":9,"b":[["0.1236","1"]],"extra":{"x":[1,"]"]},"a":[],"s":"ADAUSDT"},"type":"delta","ts":1797206400305})");
  REQUIRE(book.status == ParseStatus::Ok);
  CHECK(book.msgs.at(0)->h.seq == 9);
  CHECK(book.msgs.at(0)->h.exch_ns == 1797206400275 * kMilli);
  const Parsed trade = parse(R"({"topic":"publicTrade.ADAUSDT","ts":5,"data":[{"RPI":true,"p":"0.1237","S":"Sell","v":"2","T":1797206401383}],"type":"snapshot"})");
  REQUIRE(trade.status == ParseStatus::Ok);
  CHECK(trade.msgs.at(0)->levels[0].qty == 2);
  // Data before its topic cannot be interpreted: that must be a fault, not silence.
  CHECK(parse(R"({"data":{"s":"ADAUSDT","b":[],"a":[],"u":1},"topic":"orderbook.200.ADAUSDT","type":"delta","ts":5})").status == ParseStatus::Malformed);
}

TEST_CASE("parser: control traffic and foreign topics are ignored") {
  for (const char* s : {R"({"success":true,"ret_msg":"","conn_id":"a-b","req_id":"1","op":"subscribe"})", R"({"op":"pong","args":["1797206401383"]})",
                        R"({"topic":"tickers.ADAUSDT","type":"delta","data":{"a":1}})", R"({"topic":"orderbook.200.XRPUSDT","type":"delta","ts":1,"data":{}})",
                        R"({"topic":"nodots","ts":1})"}) {
    INFO(s);
    const Parsed p = parse(s);
    CHECK(p.status == ParseStatus::Ignored);
    CHECK(p.msgs.empty());
  }
}

TEST_CASE("parser: structural and semantic damage is Malformed") {
  const std::string good = book_json(R"(["0.1236","5"])", R"(["0.1237","6"])");
  REQUIRE(parse(good).status == ParseStatus::Ok);
  auto with = [&](const std::string& from, const std::string& to) {
    std::string s = good;
    const auto at = s.find(from);
    REQUIRE(at != std::string::npos);
    return s.replace(at, from.size(), to);
  };
  for (const std::string& s : {std::string(), std::string("["), std::string("{}"), std::string("nonsense"),
                               with("\"0.1236\"", "0.1236"),                   // unquoted price
                               with("0.1236", "0.12.36"), with("0.1236", "-0.1236"), with("0.1236", ""), with("0.1236", "."), with("0.1236", "1e-1"),
                               with("0.1236", "0.12365"),                      // off the tick grid: never rounded
                               with("\"5\"", "\"5.5\""),                       // off the lot grid
                               with("\"type\":\"delta\"", "\"type\":\"other\""),
                               with("\"ts\":1797206400305,", ""),              // no publish time
                               with("\"ts\":1797206400305", "\"ts\":99999999999999999999"),
                               with("\"ts\":1797206400305", "\"ts\":999999999999999999"),  // valid integer, absurd date
                               with("\"a\":[[\"0.1237\",\"6\"]],", ""),        // one side missing
                               with("\"b\":[[\"0.1236\",\"5\"]],\"a\":[[\"0.1237\",\"6\"]]", "\"a\":[],\"b\":[]"),  // layout needs bids first
                               with("[[\"0.1236\",\"5\"]]", "[[\"0.1236\",\"5\"],]"), with("[[\"0.1236\",\"5\"]]", "[[\"0.1236\",\"5\",\"6\"]]")}) {
    INFO(s);
    const Parsed p = parse(s);
    CHECK(p.status == ParseStatus::Malformed);
    CHECK(p.msgs.empty());
  }
  for (const char* from : {"\"Buy\"", "\"p\":\"0.1237\",", "\"v\":\"23283\",", "\"T\":1797206401383,"}) {
    std::string s = kTrades;
    s.replace(s.find(from), std::strlen(from), from == std::string_view("\"Buy\"") ? "\"buy\"" : "");
    INFO(s);
    CHECK(parse(s).status == ParseStatus::Malformed);
  }
}

TEST_CASE("parser: trailing zeros beyond the tick are exact, not off-grid") {
  const InstrumentSpec btc = InstrumentSpec::make("ADAUSDT", 0.1, 0.001);
  const Parsed p = parse(book_json(R"(["44689.30","0.010"])", R"(["44689.4","1"])"), btc);
  REQUIRE(p.status == ParseStatus::Ok);
  CHECK(p.msgs[0]->bids()[0].px == 446893);
  CHECK(p.msgs[0]->bids()[0].qty == 10);
  CHECK(p.msgs[0]->asks()[0].qty == 1000);
  const InstrumentSpec half = InstrumentSpec::make("ADAUSDT", 0.5, 1);
  CHECK(parse(book_json(R"(["10.5","1"])", ""), half).msgs.at(0)->bids()[0].px == 21);
  CHECK(parse(book_json(R"(["10.3","1"])", ""), half).status == ParseStatus::Malformed);
}

TEST_CASE("parser: numbers that do not fit are refused, never wrapped") {
  CHECK(parse(book_json(R"(["0.1236","4294967295"])", "")).status == ParseStatus::Ok);
  CHECK(parse(book_json(R"(["0.1236","4294967296"])", "")).status == ParseStatus::Overflow);
  CHECK(parse(book_json(R"(["214748.3648","1"])", "")).status == ParseStatus::Overflow);
  // Up to 18 digits are read, then scaled by 10^decimals. The scaling itself must not overflow.
  for (std::size_t digits = 15; digits <= 19; ++digits)
    for (const char d : {'1', '4', '9'}) {
      const Parsed p = parse(book_json("[\"" + std::string(digits, d) + "\",\"1\"]", ""));
      INFO(digits, " x ", d);
      CHECK((p.status == ParseStatus::Malformed || p.status == ParseStatus::Overflow));
      CHECK(p.msgs.empty());
    }
}

TEST_CASE("parser: more levels than a message can hold") {
  auto side = [](std::size_t n) {
    std::string s;
    for (std::size_t i = 0; i < n; ++i) s += (i ? ",[\"0." : "[\"0.") + std::to_string(1000 + i) + "\",\"1\"]";
    return s;
  };
  CHECK(parse(book_json(side(kMaxMsgLevels), "")).status == ParseStatus::Ok);
  CHECK(parse(book_json(side(kMaxMsgLevels + 1), "")).status == ParseStatus::Overflow);
  CHECK(parse(book_json(side(kMaxMsgLevels), R"(["0.9999","1"])")).status == ParseStatus::Overflow);
}

TEST_CASE("parser: truncation at every byte is safe and never yields a partial book") {
  const std::string book = book_json(R"(["0.1236","340008"],["0.1235","0"])", R"(["0.1237","419064"])");
  for (std::size_t n = 0; n < book.size(); ++n) {
    const Parsed p = parse(std::string_view(book).substr(0, n));
    INFO("length ", n);
    CHECK(p.status == ParseStatus::Malformed);
    CHECK(p.msgs.empty());
  }
  // Trade prints are delivered as they are read, so a damaged batch may deliver its intact prefix, but
  // the caller still learns about the damage.
  for (std::size_t n = 0; n < kTrades.size(); ++n) {
    const Parsed p = parse(std::string_view(kTrades).substr(0, n));
    CHECK(p.status == ParseStatus::Malformed);
    CHECK(p.msgs.size() <= 2);
  }
}

TEST_CASE("parser: random corruption never crashes") {
  std::mt19937_64 g(17);
  const std::string seeds[] = {book_json(R"(["0.1236","340008"],["0.1235","0"])", R"(["0.1237","419064"])"), kTrades};
  for (int i = 0; i < 100'000; ++i) {
    std::string s = seeds[i % 2];
    for (std::uint64_t k = 1 + g() % 4; k > 0; --k) s[g() % s.size()] = static_cast<char>(g() % 3 ? "0123456789.\",[]{}\\:t"[g() % 20] : g());
    const Parsed p = parse(s);
    for (const auto& m : p.msgs) REQUIRE(m->byte_size() <= sizeof(MdMsg));
  }
}

TEST_CASE("parser: agrees with simdjson on random valid messages") {
  std::mt19937_64 g(23);
  simdjson::ondemand::parser sj;
  const InstrumentSpec specs[] = {kAda, InstrumentSpec::make("ADAUSDT", 0.1, 0.001), InstrumentSpec::make("ADAUSDT", 0.05, 0.1)};
  auto reference = std::make_unique<MdMsg>();
  for (int i = 0; i < 5000; ++i) {
    const InstrumentSpec& spec = specs[i % 3];
    auto side = [&] {
      std::string s;
      for (std::uint64_t n = g() % 40, k = 0; k < n; ++k) {
        char buf[96];
        const auto px = static_cast<double>(1 + g() % 1'000'000) * spec.tick_size, qty = static_cast<double>(g() % 1'000'000) * spec.lot_size;
        // Random surplus zeros: venues differ in how many decimals they print.
        std::snprintf(buf, sizeof buf, "%s[\"%.*f\",\"%.*f\"]", k ? "," : "", spec.px_scale.decimals + static_cast<int>(g() % 2), px, spec.qty_scale.decimals + static_cast<int>(g() % 2), qty);
        s += buf;
      }
      return s;
    };
    const std::string text = book_json(side(), side(), i % 7 ? "delta" : "snapshot", i + 1);
    const Parsed fast = parse(text, spec);
    const simdjson::padded_string padded(text);
    REQUIRE(fast.status == ParseStatus::Ok);
    REQUIRE(parse_bybit_simdjson(sj, {padded.data(), padded.size()}, padded.size() + simdjson::SIMDJSON_PADDING, spec, *reference) == ParseStatus::Ok);
    REQUIRE(fast.msgs.size() == 1);
    REQUIRE(fast.msgs[0]->byte_size() == reference->byte_size());
    REQUIRE(std::memcmp(fast.msgs[0].get(), reference.get(), reference->byte_size()) == 0);
  }
}

// ------------------------------------------------------------------ book

namespace {

// Straightforward model of one side: price -> quantity.
using Model = std::map<Ticks, std::uint32_t>;

void check_side(const BookSide& side, const Model& model, bool bids) {
  REQUIRE(side.size() == model.size());
  REQUIRE(side.empty() == model.empty());
  std::size_t i = 0;
  auto same = [&](const auto& kv) {
    const Level l = side.at(i++);
    REQUIRE(l.px == kv.first);
    REQUIRE(l.qty == kv.second);
    REQUIRE(side.qty_at(kv.first) == kv.second);
  };
  if (bids) std::for_each(model.rbegin(), model.rend(), same);
  else std::for_each(model.begin(), model.end(), same);
}

}  // namespace

TEST_CASE("book side: matches a std::map under random updates") {
  for (const Side which : {Side::Buy, Side::Sell}) {
    std::mt19937_64 g(which == Side::Buy ? 101 : 102);
    BookSide side(which);
    Model model;
    for (int step = 0; step < 200'000; ++step) {
      // Mostly near a centre, sometimes far away; a quarter are deletes, many of unknown levels.
      const Ticks px = g() % 10 ? 10'000 + static_cast<Ticks>(g() % 60) : 1 + static_cast<Ticks>(g() % 20'000);
      const std::uint32_t qty = g() % 4 ? 1 + static_cast<std::uint32_t>(g()) % 1000 : 0;
      if (qty == 0) model.erase(px);
      else if (model.size() < BookSide::kCap || model.count(px)) model[px] = qty;
      else continue;
      REQUIRE(side.set(px, qty));
      if (step % 50'000 == 49'999) {  // drain completely, then start over
        for (const auto& [p, q] : model) REQUIRE(side.set(p, 0));
        model.clear();
      }
      if (step % 97 == 0) check_side(side, model, which == Side::Buy);
      const Ticks absent = 1 + static_cast<Ticks>(g() % 20'000);
      REQUIRE(side.qty_at(absent) == (model.count(absent) ? model[absent] : 0));
    }
    check_side(side, model, which == Side::Buy);
  }
}

TEST_CASE("book side: behaves at exactly full capacity") {
  for (const Side which : {Side::Buy, Side::Sell}) {
    BookSide side(which);
    for (Ticks i = 1; i <= static_cast<Ticks>(BookSide::kCap); ++i) REQUIRE(side.set(2 * i, 5));
    CHECK(side.size() == BookSide::kCap);
    CHECK_FALSE(side.set(3, 1));      // no room for a new level...
    CHECK(side.set(4, 9));            // ...but existing ones can change
    CHECK(side.qty_at(4) == 9);
    CHECK(side.set(side.best().px, 0));  // deleting the last array element
    CHECK(side.set(1, 7));            // inserting into the freed space
    CHECK(side.size() == BookSide::kCap);
    const Ticks best = side.best().px;
    CHECK(side.set(side.at(BookSide::kCap - 1).px, 0));
    CHECK(side.best().px == best);
  }
}

TEST_CASE("book: snapshot, delta, derived values") {
  L2Book b;
  CHECK_FALSE(b.valid());
  CHECK(b.apply(*message(MsgType::Delta, 1, {{99, 1}}, {{101, 1}})) == BookStatus::AwaitingSnapshot);
  REQUIRE(b.apply(*message(MsgType::Snapshot, 10, {{99, 5}, {98, 6}}, {{102, 7}, {103, 8}})) == BookStatus::Ok);
  REQUIRE(b.apply(*message(MsgType::Delta, 11, {{100, 2}, {98, 0}}, {{102, 0}})) == BookStatus::Ok);
  CHECK(b.valid());
  CHECK(b.seq() == 11);
  CHECK(b.exch_ns() == 11 * kMilli);
  CHECK(b.bid().px == 100);
  CHECK(b.ask().px == 103);
  CHECK(b.mid() == 101.5);
  CHECK(b.bids().size() == 2);
  REQUIRE(b.apply(*message(MsgType::Snapshot, 3, {{50, 1}}, {{51, 1}})) == BookStatus::Ok);  // venue restart: sequence may go back
  CHECK(b.bids().size() == 1);
  CHECK(b.seq() == 3);
}

TEST_CASE("book: duplicates are harmless, gaps are not") {
  L2Book b;
  REQUIRE(b.apply(*message(MsgType::Snapshot, 10, {{99, 5}}, {{101, 5}})) == BookStatus::Ok);
  REQUIRE(b.apply(*message(MsgType::Delta, 11, {{99, 6}}, {})) == BookStatus::Ok);
  CHECK(b.apply(*message(MsgType::Delta, 11, {{99, 77}}, {})) == BookStatus::Duplicate);
  CHECK(b.apply(*message(MsgType::Delta, 9, {{99, 77}}, {})) == BookStatus::Duplicate);
  CHECK(b.valid());
  CHECK(b.bid().qty == 6);
  CHECK(b.apply(*message(MsgType::Delta, 13, {{99, 8}}, {})) == BookStatus::SequenceGap);
  CHECK_FALSE(b.valid());
  CHECK(b.apply(*message(MsgType::Delta, 14, {{99, 8}}, {})) == BookStatus::AwaitingSnapshot);
  CHECK_FALSE(b.valid());
  CHECK(b.apply(*message(MsgType::Snapshot, 20, {{99, 5}}, {{101, 5}})) == BookStatus::Ok);
  CHECK(b.valid());
}

TEST_CASE("book: crossed, locked and one-sided states are invalid") {
  for (const auto& [bids, asks] : std::vector<std::pair<std::vector<Level>, std::vector<Level>>>{
           {{{102, 1}}, {}}, {{{101, 1}}, {}}, {{{99, 0}}, {}}, {{}, {{101, 0}}}}) {
    L2Book b;
    REQUIRE(b.apply(*message(MsgType::Snapshot, 10, {{99, 5}}, {{101, 5}})) == BookStatus::Ok);
    CHECK(b.apply(*message(MsgType::Delta, 11, bids, asks)) == BookStatus::Crossed);
    CHECK_FALSE(b.valid());
  }
  L2Book b;
  REQUIRE(b.apply(*message(MsgType::Snapshot, 1, {{99, 5}}, {{101, 5}})) == BookStatus::Ok);
  b.invalidate();
  CHECK_FALSE(b.valid());
}

TEST_CASE("book: overflow invalidates instead of dropping a level") {
  std::vector<Level> bids;
  for (Ticks i = 0; i < 600; ++i) bids.push_back({1000 + i, 1});
  L2Book b;
  REQUIRE(b.apply(*message(MsgType::Snapshot, 1, bids, {{5000, 1}})) == BookStatus::Ok);
  for (auto& l : bids) l.px += 1000;
  CHECK(b.apply(*message(MsgType::Delta, 2, bids, {})) == BookStatus::Overflow);
  CHECK_FALSE(b.valid());
}

TEST_CASE("book: best-bid-offer messages replace the whole book") {
  L2Book b;
  REQUIRE(b.apply(*message(MsgType::Bbo, 5, {{99, 5}}, {{101, 6}})) == BookStatus::Ok);
  REQUIRE(b.apply(*message(MsgType::Bbo, 900, {{98, 1}}, {{99, 2}})) == BookStatus::Ok);  // no sequence continuity needed
  CHECK(b.bids().size() == 1);
  CHECK(b.ask().px == 99);
}

// ------------------------------------------------------------------ event log

namespace {

struct TempFile {
  std::string path;
  TempFile() {
    std::string t = (std::filesystem::temp_directory_path() / "hft_test_XXXXXX").string();
    const int fd = ::mkstemp(t.data());
    REQUIRE(fd >= 0);
    ::close(fd);
    path = t;
  }
  ~TempFile() {
    std::filesystem::remove(path);
    std::filesystem::remove(path + ".tmp");
  }
};

}  // namespace

TEST_CASE("event log: round trip, rewind, metadata") {
  TempFile f;
  std::mt19937_64 g(31);
  std::vector<std::unique_ptr<MdMsg>> sent;
  {
    EventLogWriter w(f.path, kAda);
    for (int i = 0; i < 500; ++i) {
      std::vector<Level> b(g() % 20), a(g() % 20);
      for (auto& l : b) l = {static_cast<Ticks>(g() % 10000), static_cast<std::uint32_t>(g())};
      for (auto& l : a) l = {static_cast<Ticks>(g() % 10000), static_cast<std::uint32_t>(g())};
      sent.push_back(message(i % 2 ? MsgType::Delta : MsgType::Snapshot, static_cast<std::uint64_t>(i), b, a));
      w.write(*sent.back());
    }
    w.finalise();
  }
  EventLogReader moved(f.path);
  EventLogReader r(std::move(moved));
  CHECK(std::string(r.header().symbol) == "ADAUSDT");
  CHECK(r.header().tick_size == 0.0001);
  CHECK(r.header().n_records == sent.size());
  for (int pass = 0; pass < 2; ++pass) {
    for (const auto& want : sent) {
      const MdMsg* got = r.next();
      REQUIRE(got != nullptr);
      REQUIRE(got->byte_size() == want->byte_size());
      REQUIRE(std::memcmp(got, want.get(), want->byte_size()) == 0);
    }
    CHECK(r.next() == nullptr);
    CHECK(r.next() == nullptr);
    r.rewind();
  }
}

TEST_CASE("event log: an unfinished log never appears under its final name") {
  TempFile f;
  std::filesystem::remove(f.path);
  {
    EventLogWriter w(f.path, kAda);
    w.write(*message(MsgType::Snapshot, 1, {{1, 1}}, {{2, 1}}));
  }
  CHECK_FALSE(std::filesystem::exists(f.path));
  CHECK_THROWS(EventLogReader(f.path));
}

TEST_CASE("event log: damage at any length is an error, never a short read") {
  TempFile f;
  {
    EventLogWriter w(f.path, kAda);
    for (std::uint64_t i = 0; i < 5; ++i) w.write(*message(MsgType::Delta, i, {{1, 1}, {2, 2}}, {{3, 3}}));
    w.finalise();
  }
  const auto full = std::filesystem::file_size(f.path);
  auto drain = [&] {
    EventLogReader r(f.path);
    int n = 0;
    while (r.next()) ++n;
    return n;
  };
  CHECK(drain() == 5);
  // Includes lengths that end exactly on a record boundary, where only the record count can tell.
  for (auto size = full - 1; size > 0; --size) {
    std::filesystem::resize_file(f.path, size);
    INFO("truncated to ", size, " of ", full);
    CHECK_THROWS(drain());
  }
}

TEST_CASE("event log: wrong file type is refused") {
  TempFile f;
  std::FILE* out = std::fopen(f.path.c_str(), "wb");
  const std::string junk(200, 'x');
  std::fwrite(junk.data(), 1, junk.size(), out);
  std::fclose(out);
  CHECK_THROWS(EventLogReader(f.path));
}

// Structured asynchronous log: validity of every line, loss accounting, redaction, flushing.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>
#include <simdjson.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

#include "hft/core/async_log.hpp"

using namespace hft;

namespace {

struct TempLog {
  std::string path;
  TempLog() {
    std::string t = (std::filesystem::temp_directory_path() / "hft_log_XXXXXX").string();
    const int fd = ::mkstemp(t.data());
    REQUIRE(fd >= 0);
    ::close(fd);
    path = t;
  }
  ~TempLog() { std::filesystem::remove(path); }
  std::vector<std::string> lines() const {
    std::ifstream in(path);
    std::vector<std::string> v;
    for (std::string l; std::getline(in, l);) v.push_back(l);
    return v;
  }
};

simdjson::dom::element json(simdjson::dom::parser& p, const std::string& line) {
  INFO(line);
  simdjson::dom::element e;
  REQUIRE(p.parse(line).get(e) == simdjson::SUCCESS);
  return e;
}

}  // namespace

TEST_CASE("every field type becomes valid JSON") {
  TempLog f;
  {
    AsyncLog log(f.path);
    CHECK(log.info(123, "order_sent", {{"id", std::uint64_t{18446744073709551615u}}, {"px", -5}, {"edge", 1.25}, {"maker", true}, {"side", "Buy"}}));
    CHECK(log.warn(124, "odd \"text\"\n", {{"path", std::string_view("a\\b\tc\x01")}, {"utf8", "\xc3\xa9"}}));
    CHECK(log.error(125, "non_finite", {{"a", std::nan("")}, {"b", std::numeric_limits<double>::infinity()}, {"c", -std::numeric_limits<double>::infinity()}}));
    CHECK(log.info(126, "bare"));
  }
  const auto l = f.lines();
  REQUIRE(l.size() == 4);
  simdjson::dom::parser p;
  auto e = json(p, l[0]);
  CHECK(std::int64_t(e["ts_ns"]) == 123);
  CHECK(std::string_view(e["level"]) == "info");
  CHECK(std::string_view(e["event"]) == "order_sent");
  CHECK(std::uint64_t(e["id"]) == 18446744073709551615u);
  CHECK(std::int64_t(e["px"]) == -5);
  CHECK(double(e["edge"]) == 1.25);
  CHECK(bool(e["maker"]));
  CHECK(std::string_view(e["side"]) == "Buy");
  e = json(p, l[1]);
  CHECK(std::string_view(e["level"]) == "warn");
  CHECK(std::string_view(e["event"]) == "odd \"text\"\n");
  CHECK(std::string_view(e["path"]) == "a\\b\tc\x01");
  e = json(p, l[2]);
  CHECK(std::string_view(e["a"]) == "nan");
  CHECK(std::string_view(e["b"]) == "inf");
  CHECK(std::string_view(e["c"]) == "-inf");
  json(p, l[3]);
}

TEST_CASE("cuts are visible: long text, long event, too many fields") {
  TempLog f;
  {
    AsyncLog log(f.path);
    log.info(1, std::string(100, 'e'), {{std::string(50, 'f'), std::string_view(std::string(100, 't'))}});
    log.info(2, "many", {{"a", 1}, {"b", 2}, {"c", 3}, {"d", 4}, {"e", 5}, {"f", 6}, {"g", 7}, {"h", 8}, {"i", 9}, {"j", 10}});
  }
  const auto l = f.lines();
  REQUIRE(l.size() == 2);
  simdjson::dom::parser p;
  const std::string_view event = json(p, l[0])["event"];
  CHECK(event.size() < 100);
  CHECK(event.back() == '~');
  CHECK(l[0].find("ttt~\"") != std::string::npos);
  auto e = json(p, l[1]);
  CHECK(std::int64_t(e["h"]) == 8);
  CHECK(std::int64_t(e["fields_cut"]) == 2);
}

TEST_CASE("values of secret-looking keys never reach the file") {
  TempLog f;
  {
    AsyncLog log(f.path);
    log.info(1, "auth", {{"api_key", "AAAA1111"}, {"API_SECRET", "BBBB2222"}, {"authToken", "CCCC3333"}, {"Password", "DDDD4444"}, {"signature", 55556666}, {"symbol", "ADAUSDT"}});
  }
  const auto l = f.lines();
  REQUIRE(l.size() == 1);
  for (const char* s : {"AAAA1111", "BBBB2222", "CCCC3333", "DDDD4444", "55556666"}) CHECK(l[0].find(s) == std::string::npos);
  CHECK(l[0].find("ADAUSDT") != std::string::npos);
  CHECK_FALSE(AsyncLog::is_secret("signal"));
  CHECK_FALSE(AsyncLog::is_secret("price"));
}

TEST_CASE("level filter") {
  TempLog f;
  {
    AsyncLog log(f.path, LogLevel::Warn);
    CHECK(log.info(1, "hidden"));
    CHECK(log.error(2, "shown"));
  }
  CHECK(f.lines().size() == 1);
}

TEST_CASE("destruction flushes everything; reopening appends") {
  TempLog f;
  for (int round = 0; round < 2; ++round) {
    AsyncLog log(f.path, LogLevel::Info, 8192);
    for (int i = 0; i < 5000; ++i) REQUIRE(log.info(i, "n", {{"i", i}}));
  }
  const auto l = f.lines();
  REQUIRE(l.size() == 10'000);
  simdjson::dom::parser p;
  for (std::size_t i = 0; i < l.size(); ++i) REQUIRE(std::uint64_t(json(p, l[i])["i"]) == i % 5000);
}

TEST_CASE("overflow never blocks, and every lost record is accounted for") {
  TempLog f;
  constexpr std::uint64_t kRecords = 200'000;
  std::uint64_t accepted = 0, dropped = 0;
  {
    AsyncLog log(f.path, LogLevel::Info, 2);
    for (std::uint64_t i = 0; i < kRecords; ++i) accepted += log.info(static_cast<Nanos>(i), "n", {{"i", i}});
    dropped = log.dropped();
  }
  CHECK(accepted + dropped == kRecords);
  REQUIRE(dropped > 0);
  std::uint64_t written = 0, reported = 0, last = 0;
  bool ordered = true;
  simdjson::dom::parser p;
  for (const auto& l : f.lines()) {
    auto e = json(p, l);
    if (std::string_view(e["event"]) == "log_overflow") {
      reported += std::uint64_t(e["dropped"]);
      continue;
    }
    const std::uint64_t i = e["i"];
    ordered &= written == 0 || i > last;
    last = i;
    ++written;
  }
  CHECK(written == accepted);
  CHECK(reported == dropped);
  CHECK(ordered);
}

TEST_CASE("an unwritable path fails at construction") { CHECK_THROWS(AsyncLog("/nonexistent/dir/x.jsonl")); }

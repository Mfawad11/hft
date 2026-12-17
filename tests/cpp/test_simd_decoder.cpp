// The speculative decoder must be indistinguishable from the strict scanner: same status and same bytes
// for every input, valid or corrupted, and no read outside the buffer (run under ASan in CI).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <memory>
#include <random>

#include "hft/md/bybit_simd.hpp"

using namespace hft;

namespace {

std::string decimal(std::mt19937_64& g, int int_digits, int frac_digits) {
  std::string s = int_digits == 0 ? "0" : std::to_string(1 + g() % 9);
  for (int i = 1; i < int_digits; ++i) s += static_cast<char>('0' + g() % 10);
  if (frac_digits > 0) {
    s += '.';
    for (int i = 0; i < frac_digits; ++i) s += static_cast<char>('0' + g() % 10);
  }
  return s;
}

struct Shape { const char* symbol; double tick, lot; int px_int, px_frac, qty_int, qty_frac; bool surplus_zero; };

std::string message(std::mt19937_64& g, const Shape& sh, int nb, int na) {
  auto side = [&](int n) {
    std::string s;
    for (int i = 0; i < n; ++i) {
      if (i) s += ',';
      const bool del = g() % 5 == 0;
      s += "[\"" + decimal(g, sh.px_int, sh.px_frac) + (sh.surplus_zero ? "0" : "") + "\",\"" +
           (del ? "0" : decimal(g, 1 + static_cast<int>(g() % static_cast<unsigned>(sh.qty_int)), static_cast<int>(g() % static_cast<unsigned>(sh.qty_frac + 1)))) + "\"]";
    }
    return s;
  };
  const std::string ts = std::to_string(1797206400000ull + g() % 86400000ull);
  return "{\"topic\":\"orderbook.200." + std::string(sh.symbol) + "\",\"type\":\"delta\",\"ts\":" + ts + ",\"data\":{\"s\":\"" + sh.symbol +
         "\",\"b\":[" + side(nb) + "],\"a\":[" + side(na) + "],\"u\":" + std::to_string(1 + g() % 100000000) + ",\"seq\":" + std::to_string(g() % 1000000000000ull) +
         "},\"cts\":" + ts + "}";
}

const Shape kShapes[] = {
    {"ADAUSDT", 0.0001, 1, 0, 4, 7, 0, false},
    {"BTCUSDT", 0.1, 0.001, 5, 1, 3, 3, true},
    {"DOGEUSDT", 0.00001, 1, 0, 5, 8, 0, false},
    {"HALFUSDT", 0.5, 0.01, 3, 1, 4, 2, false},  // half of these prices are off the tick grid
};

struct Fixture {
  std::vector<InstrumentSpec> specs;
  BybitDecoder dec{std::vector<InstrumentSpec>{}, ""};
  std::unique_ptr<MdMsg> a = std::make_unique<MdMsg>(), b = std::make_unique<MdMsg>();
  std::uint64_t accepted = 0, rejected = 0;

  Fixture() {
    for (const auto& s : kShapes) specs.push_back(InstrumentSpec::make(s.symbol, s.tick, s.lot));
    dec = BybitDecoder(specs, "orderbook.200.");
  }
  bool equivalent(const std::string& text, Nanos recv) {
    const std::unique_ptr<char[]> exact(new char[text.size()]);  // no slack: ASan sees any over-read
    std::memcpy(exact.get(), text.data(), text.size());
    const std::string_view sv(exact.get(), text.size());
    auto resolve = [&](std::string_view s) { for (std::size_t i = 0; i < specs.size(); ++i) if (specs[i].symbol == s) return static_cast<int>(i); return -1; };
    int na = 0, nb = 0;
    const auto ra = parse_bybit_fast(sv, specs.data(), resolve, recv, *a, [&](const MdMsg&) { ++na; });
    const auto rb = dec.decode(sv, recv, *b, [&](const MdMsg&) { ++nb; });
    (ra == ParseStatus::Ok ? accepted : rejected)++;
    if (ra != rb || na != nb) return false;
    return ra != ParseStatus::Ok || std::memcmp(a.get(), b.get(), a->byte_size()) == 0;
  }
};

}  // namespace

TEST_CASE("valid messages take the fast path and match the scanner") {
  Fixture f;
  std::mt19937_64 g(1);
  for (int i = 0; i < 20000; ++i) {
    const Shape& sh = kShapes[i % 3];
    REQUIRE(f.equivalent(message(g, sh, static_cast<int>(g() % 30), static_cast<int>(g() % 30)), i % 2 ? 12345 : 0));
  }
  CHECK(f.rejected == 0);
  // Very short messages legitimately fall back; everything else must be speculative.
  CHECK(static_cast<double>(f.dec.speculative_hits()) > 0.97 * 20000);
}

TEST_CASE("known message decodes to known values") {
  Fixture f;
  const std::string s =
      R"({"topic":"orderbook.200.BTCUSDT","type":"delta","ts":1797206400305,"data":{"s":"BTCUSDT","b":[["44689.30","12.345"],["44689.20","0"]],"a":[["44689.40","0.5"]],"u":77,"seq":9},"cts":1797206400275})";
  int n = 0;
  REQUIRE(f.dec.decode(s, 0, *f.b, [&](const MdMsg& m) {
    ++n;
    CHECK(m.h.instr == 1);
    CHECK(m.h.type == MsgType::Delta);
    CHECK(m.h.seq == 77);
    CHECK(m.h.exch_ns == 1797206400275 * kMilli);
    CHECK(m.h.pub_ns == 1797206400305 * kMilli);
    REQUIRE(m.h.n_bids == 2);
    REQUIRE(m.h.n_asks == 1);
    CHECK(m.levels[0].px == 446893); CHECK(m.levels[0].qty == 12345);
    CHECK(m.levels[1].px == 446892); CHECK(m.levels[1].qty == 0);
    CHECK(m.levels[2].px == 446894); CHECK(m.levels[2].qty == 500);
  }) == ParseStatus::Ok);
  CHECK(n == 1);
  CHECK(f.dec.speculative_hits() == 1);
}

TEST_CASE("off-grid prices are rejected, never rounded") {
  Fixture f;
  std::mt19937_64 g(2);
  for (int i = 0; i < 5000; ++i) REQUIRE(f.equivalent(message(g, kShapes[3], 4, 4), 0));
  CHECK(f.rejected > 1000);
}

TEST_CASE("every truncation agrees with the scanner") {
  Fixture f;
  std::mt19937_64 g(3);
  for (int k = 0; k < 30; ++k) {
    const std::string s = message(g, kShapes[k % 4], 3, 3);
    for (std::size_t n = 0; n <= s.size(); ++n) REQUIRE(f.equivalent(s.substr(0, n), 0));
  }
}

TEST_CASE("mutated messages agree with the scanner") {
  Fixture f;
  std::mt19937_64 g(4);
  const std::string alphabet = "0123456789.,\"[]{}:-eE absuT\r\n";
  for (int i = 0; i < 300000; ++i) {
    std::string s = message(g, kShapes[g() % 4], static_cast<int>(g() % 6), static_cast<int>(g() % 6));
    for (std::uint64_t e = 1 + g() % 3; e > 0; --e) {
      const std::size_t pos = g() % s.size();
      const char c = alphabet[g() % alphabet.size()];
      switch (g() % 4) {
        case 0: s[pos] = c; break;
        case 1: s.insert(pos, 1, c); break;
        case 2: s.erase(pos, 1); break;
        default: s[pos] = static_cast<char>(g()); break;
      }
      if (s.empty()) s = "{";
    }
    INFO(s);
    REQUIRE(f.equivalent(s, 0));
  }
  MESSAGE("mutations accepted by both: ", f.accepted, ", rejected by both: ", f.rejected);
  CHECK(f.accepted > 0);
  CHECK(f.rejected > 0);
}

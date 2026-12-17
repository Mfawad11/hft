// Core building blocks: SPSC ring, latency histogram, configuration, decimal scales.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest.h>

#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/core/histogram.hpp"
#include "hft/core/spsc_ring.hpp"
#include "hft/core/types.hpp"

using namespace hft;

// ------------------------------------------------------------------ ring

TEST_CASE("ring: order, capacity and slot reuse") {
  SpscRing<int> r(4);
  CHECK(r.capacity() == 4);
  CHECK(r.front() == nullptr);
  int next_in = 0, next_out = 0;
  for (int round = 0; round < 10; ++round) {  // wraps the index several times
    while (int* s = r.try_claim()) {
      *s = next_in++;
      r.publish();
    }
    CHECK(r.size_approx() == 4);
    for (int k = 0; k < 3; ++k) {
      REQUIRE(r.front() != nullptr);
      CHECK(*r.front() == next_out++);
      r.pop();
    }
    CHECK(r.size_approx() == 1);
  }
}

TEST_CASE("ring: a claimed slot is invisible until published") {
  SpscRing<int> r(2);
  *r.try_claim() = 7;
  CHECK(r.front() == nullptr);
  CHECK(r.size_approx() == 0);
  r.publish();
  REQUIRE(r.front() != nullptr);
  CHECK(*r.front() == 7);
  CHECK(r.front() == r.front());  // peeking does not consume
}

TEST_CASE("ring: capacity must be a power of two") {
  CHECK_THROWS_AS(SpscRing<int>(0), std::invalid_argument);
  CHECK_THROWS_AS(SpscRing<int>(3), std::invalid_argument);
  CHECK_NOTHROW(SpscRing<int>(1));
}

TEST_CASE("ring: two threads transfer everything, in order, untorn") {
  struct Item { std::uint64_t seq, a, b, check; };
  constexpr std::uint64_t kItems = 400'000;
  for (const std::size_t capacity : {std::size_t{1}, std::size_t{8}, std::size_t{1024}}) {
    SpscRing<Item> r(capacity);
    const std::uint64_t n = capacity == 1 ? kItems / 20 : kItems;  // capacity 1 alternates on every item
    std::thread producer([&] {
      std::mt19937_64 g(5);
      for (std::uint64_t i = 0; i < n;) {
        Item* s = r.try_claim();
        if (!s) { std::this_thread::yield(); continue; }
        s->seq = i++;
        s->a = g();
        s->b = g();
        s->check = s->seq ^ s->a ^ s->b;
        r.publish();
      }
    });
    std::mt19937_64 g(5);
    std::uint64_t bad = 0;
    for (std::uint64_t i = 0; i < n;) {
      const Item* s = r.front();
      if (!s) { std::this_thread::yield(); continue; }
      const std::uint64_t a = g(), b = g();
      bad += s->seq != i || s->a != a || s->b != b || s->check != (i ^ a ^ b);
      r.pop();
      ++i;
    }
    producer.join();
    CHECK(bad == 0);
    CHECK(r.front() == nullptr);
  }
}

// ------------------------------------------------------------------ histogram

TEST_CASE("histogram: percentiles bound the exact order statistic within 1/64") {
  std::mt19937_64 g(11);
  for (int trial = 0; trial < 60; ++trial) {
    LatencyHistogram h;
    std::vector<std::uint64_t> x;
    const std::size_t n = 1 + g() % 3000;
    const double scale = std::exp2(static_cast<double>(g() % 34));
    for (std::size_t i = 0; i < n; ++i) {
      const double u = std::generate_canonical<double, 53>(g);
      const auto v = static_cast<std::uint64_t>(scale * (trial % 2 ? -std::log(1 - u) : u));  // exponential or uniform
      x.push_back(v);
      h.record(v);
    }
    std::sort(x.begin(), x.end());
    CHECK(h.count() == n);
    CHECK(h.min() == x.front());
    CHECK(h.max() == x.back());
    for (const double q : {0.001, 0.5, 0.9, 0.99, 0.999, 1.0}) {
      const auto rank = static_cast<std::size_t>(std::ceil(q * static_cast<double>(n)));
      const std::uint64_t exact = x[std::max<std::size_t>(rank, 1) - 1], got = h.percentile(q);
      INFO("q=", q, " n=", n, " exact=", exact, " got=", got);
      CHECK(got >= exact);
      CHECK(static_cast<double>(got - exact) <= static_cast<double>(exact) / 64);
    }
  }
}

TEST_CASE("histogram: bucket edges are exact around powers of two") {
  for (int e = 0; e < 40; ++e)
    for (const std::int64_t off : {-1, 0, 1}) {
      const std::int64_t v = (std::int64_t{1} << e) + off;
      if (v < 0) continue;
      LatencyHistogram h;
      h.record(static_cast<std::uint64_t>(v));
      CHECK(h.percentile(0.5) == static_cast<std::uint64_t>(v));  // single sample: clamped to max
    }
}

TEST_CASE("histogram: merge equals recording everything; empty and clamped values are safe") {
  LatencyHistogram a, b, all;
  std::mt19937_64 g(3);
  for (int i = 0; i < 5000; ++i) {
    const std::uint64_t v = g() % 1'000'000;
    (i % 3 ? a : b).record(v);
    all.record(v);
  }
  a.merge(b);
  CHECK(a.count() == all.count());
  CHECK(a.max() == all.max());
  CHECK(a.min() == all.min());
  CHECK(a.mean() == doctest::Approx(all.mean()));
  for (const double q : {0.1, 0.5, 0.99, 1.0}) CHECK(a.percentile(q) == all.percentile(q));

  LatencyHistogram e;
  CHECK(e.percentile(0.99) == 0);
  CHECK(e.min() == 0);
  CHECK(e.mean() == 0);
  e.record(~std::uint64_t{0});  // beyond the range: lands in the last bucket instead of out of bounds
  CHECK(e.count() == 1);
  CHECK(e.percentile(0.5) > 0);
  e.reset();
  CHECK(e.count() == 0);
}

// ------------------------------------------------------------------ config

TEST_CASE("config: sections, comments, typed access") {
  const Config c = Config::parse("# header\n[a]\nx = 1.5   # trailing\ny=3\r\n\n[b]\nflag = true\nnames = p, q ,, r\ntext = hello world\n");
  CHECK(c.num("a.x") == 1.5);
  CHECK(c.integer("a.y") == 3);
  CHECK(c.flag("b.flag"));
  CHECK(c.list("b.names") == std::vector<std::string>{"p", "q", "r"});
  CHECK(c.str("b.text") == "hello world");
  CHECK(c.num("a.missing", 9) == 9);
  CHECK_NOTHROW(c.check_all_used());
}

TEST_CASE("config: strict about everything a typo can produce") {
  CHECK_THROWS(Config::parse("x = 1\n"));             // key outside a section
  CHECK_THROWS(Config::parse("[a\nx = 1\n"));         // unterminated section
  CHECK_THROWS(Config::parse("[a]\njust text\n"));    // no '='
  CHECK_THROWS(Config::parse("[a]\nx=1\nx=2\n"));     // duplicate
  CHECK_THROWS(Config::load("/nonexistent/file.ini"));

  const Config c = Config::parse("[a]\nx = 1.5\nbad = 12abc\nempty =\nyes = yes\nhuge = 1e300\nnan = nan\ninf = inf\n");
  CHECK_THROWS(c.num("a.none"));
  CHECK_THROWS(c.num("a.bad"));
  CHECK_THROWS(c.num("a.empty"));
  CHECK_THROWS(c.integer("a.x"));
  CHECK_THROWS(c.integer("a.huge"));  // must not overflow the integer conversion
  CHECK_THROWS(c.flag("a.yes"));
  CHECK_THROWS(c.num("a.nan"));  // a non-finite setting is always a mistake
  CHECK_THROWS(c.num("a.inf"));
}

TEST_CASE("config: unread keys are reported by name") {
  const Config c = Config::parse("[risk]\nmax_loss = 1\nmax_los = 2\n");
  CHECK(c.num("risk.max_loss") == 1);
  CHECK(c.has("risk.max_los"));  // asking does not count as reading
  try {
    c.check_all_used();
    FAIL("typo not detected");
  } catch (const std::runtime_error& e) {
    CHECK(std::string(e.what()).find("risk.max_los") != std::string::npos);
  }
}

TEST_CASE("config: hash ignores layout, not content") {
  const Config a = Config::parse("[a]\nx = 1\n[b]\ny = 2\n"), b = Config::parse("# c\n[b]\ny=2\n[a]\nx=1\n");
  Config c = a;
  CHECK(a.hash() == b.hash());
  c.set("a.x", "3");
  CHECK(c.num("a.x") == 3);
  CHECK(a.hash() != c.hash());
}

TEST_CASE("config: include loads a base file that the including file overrides") {
  namespace fs = std::filesystem;
  const fs::path d = fs::temp_directory_path() / ("hft_cfg_" + std::to_string(::getpid()));
  fs::create_directories(d / "sub");
  auto write = [](const fs::path& p, const std::string& text) { std::ofstream(p) << text; };
  write(d / "base.ini", "[a]\nx = 1\ny = 2\n[b]\nz = 3\n");
  write(d / "sub" / "top.ini", "# example\ninclude = ../base.ini\n[a]\ny = 20\n[c]\nw = 4\n");
  const Config c = Config::load((d / "sub" / "top.ini").string());
  CHECK(c.num("a.x") == 1);
  CHECK(c.num("a.y") == 20);  // the including file wins
  CHECK(c.num("b.z") == 3);
  CHECK(c.num("c.w") == 4);
  CHECK(c.hash() == Config::parse("[a]\nx=1\ny=20\n[b]\nz=3\n[c]\nw=4\n").hash());  // the hash covers the resolved content
  // Unread inherited keys (a.x, b.z) are not errors; an unread key of the including file (c.w) is.
  const Config u = Config::load((d / "sub" / "top.ini").string());
  (void)u.num("a.y");
  CHECK_THROWS_WITH(u.check_all_used(), doctest::Contains("c.w"));
  (void)u.num("c.w");
  CHECK_NOTHROW(u.check_all_used());

  write(d / "dup.ini", "include = base.ini\n[a]\ny = 5\ny = 6\n");
  CHECK_THROWS(Config::load((d / "dup.ini").string()));  // duplicates within one file stay errors
  write(d / "late.ini", "[a]\ninclude = base.ini\n");
  // Inside a section it is an ordinary key, which programs then reject as unused (check_all_used).
  const Config late = Config::load((d / "late.ini").string());
  CHECK(late.has("a.include"));
  CHECK_FALSE(late.has("a.x"));
  write(d / "loop.ini", "include = loop.ini\n[a]\nx = 1\n");
  CHECK_THROWS(Config::load((d / "loop.ini").string()));
  write(d / "missing.ini", "include = nowhere.ini\n[a]\nx = 1\n");
  CHECK_THROWS(Config::load((d / "missing.ini").string()));
  CHECK_THROWS(Config::parse("include = base.ini\n[a]\nx = 1\n"));  // parse() alone never follows includes
  fs::remove_all(d);
}

// ------------------------------------------------------------------ decimal scale

TEST_CASE("decimal scale: venue tick and lot sizes") {
  auto check = [](double step, int decimals, std::int64_t unit) {
    const DecimalScale s = DecimalScale::from_step(step);
    INFO("step ", step);
    CHECK(s.decimals == decimals);
    CHECK(s.unit == unit);
  };
  check(0.0001, 4, 1);
  check(0.00001, 5, 1);
  check(0.1, 1, 1);
  check(0.001, 3, 1);
  check(0.05, 2, 5);
  check(0.5, 1, 5);
  check(2.5, 1, 25);
  check(1, 0, 1);
  check(10, 0, 10);
  check(1e-10, 10, 1);
}

TEST_CASE("decimal scale: every step of k / 10^d round trips") {
  for (int d = 0; d <= 8; ++d)
    for (const std::int64_t k : {1, 2, 5, 25, 125}) {
      const DecimalScale s = DecimalScale::from_step(static_cast<double>(k) / std::pow(10.0, d));
      CHECK(static_cast<double>(s.unit) / std::pow(10.0, s.decimals) == doctest::Approx(static_cast<double>(k) / std::pow(10.0, d)));
    }
}

TEST_CASE("decimal scale: unusable steps are refused") {
  for (const double bad : {0.0, -0.1, std::nan(""), HUGE_VAL, 1e-12}) CHECK_THROWS_AS(DecimalScale::from_step(bad), std::invalid_argument);
}

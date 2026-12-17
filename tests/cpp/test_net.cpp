#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include <random>

#include "hft/md/book.hpp"
#include "hft/net/bybit_public_feed.hpp"
#include "hft/net/bybit_rest.hpp"
#include "hft/net/live_gate.hpp"
#include "mock_venue_process.hpp"

using namespace hft;
using namespace hft::net;

namespace {

// Server-side frame: like a client frame but unmasked.
std::string server_frame(WsOp op, bool fin, std::string_view payload) {
  std::string s;
  s += static_cast<char>((fin ? 0x80 : 0) | static_cast<int>(op));
  const std::size_t n = payload.size();
  if (n < 126) s += static_cast<char>(n);
  else if (n <= 0xffff) { s += static_cast<char>(126); s += static_cast<char>(n >> 8); s += static_cast<char>(n); }
  else { s += static_cast<char>(127); for (int i = 7; i >= 0; --i) s += static_cast<char>(static_cast<std::uint64_t>(n) >> (8 * i)); }
  return s.append(payload);
}

void feed(WsDecoder& d, std::string_view bytes) {
  while (!bytes.empty()) {
    const auto w = d.writable();
    const std::size_t n = std::min(w.size(), bytes.size());
    REQUIRE(n > 0);
    std::memcpy(w.data(), bytes.data(), n);
    d.commit(n);
    bytes.remove_prefix(n);
  }
}

using Ev = WsDecoder::Event;

std::vector<std::pair<Ev, std::string>> drain(WsDecoder& d) {
  std::vector<std::pair<Ev, std::string>> out;
  while (true) {
    std::string_view p;
    const Ev e = d.next(p);
    if (e == Ev::NeedMore) return out;
    out.emplace_back(e, std::string(p));
    if (e == Ev::ProtocolError || e == Ev::TooBig) return out;
  }
}

const std::vector<InstrumentSpec> kSpecs = {InstrumentSpec::make("ADAUSDT", 0.0001, 1), InstrumentSpec::make("DOGEUSDT", 0.00001, 1)};

}  // namespace

TEST_CASE("client frames: length encodings, masking, decode by an independent unmasking") {
  std::mt19937 rng(7);
  for (const std::size_t n : {0u, 1u, 7u, 8u, 9u, 125u, 126u, 127u, 65535u, 65536u, 70001u}) {
    std::string payload(n, 0);
    for (char& c : payload) c = static_cast<char>(rng());
    std::string buf(kWsMaxHeader + n, 0);
    const std::uint32_t mask = rng();
    const std::size_t len = ws_encode_client_frame(buf.data(), WsOp::Text, true, payload, mask);
    const auto* b = reinterpret_cast<const unsigned char*>(buf.data());
    CHECK(b[0] == 0x81);
    CHECK((b[1] & 0x80) != 0);  // clients must mask
    const std::size_t h = n < 126 ? 2 : n <= 0xffff ? 4 : 10;
    REQUIRE(len == h + 4 + n);
    if (h == 4) CHECK(((b[2] << 8) | b[3]) == static_cast<int>(n));
    if (h == 10) CHECK(((std::size_t{b[7]} << 16) | (std::size_t{b[8]} << 8) | b[9]) == n);
    bool same = true;
    for (std::size_t i = 0; i < n; ++i) same &= static_cast<char>(b[h + 4 + i] ^ b[h + i % 4]) == payload[i];
    CHECK(same);
  }
}

TEST_CASE("decoder yields identical events for every split position") {
  std::string big(300, 'x');
  const std::string stream = server_frame(WsOp::Text, true, "{\"a\":1}") + server_frame(WsOp::Text, false, "frag") +
                             server_frame(WsOp::Ping, true, "hb") + server_frame(WsOp::Continuation, false, "") +
                             server_frame(WsOp::Continuation, true, "ment") + server_frame(WsOp::Binary, true, big) +
                             server_frame(WsOp::Pong, true, "") + server_frame(WsOp::Close, true, std::string("\x03\xe8", 2) + "bye");
  const std::vector<std::pair<Ev, std::string>> want = {{Ev::Text, "{\"a\":1}"}, {Ev::Ping, "hb"}, {Ev::Text, "fragment"}, {Ev::Binary, big},
                                                        {Ev::Pong, ""}, {Ev::Close, std::string("\x03\xe8", 2) + "bye"}};
  for (std::size_t cut = 0; cut <= stream.size(); ++cut) {
    WsDecoder d(4096);
    feed(d, std::string_view(stream).substr(0, cut));
    auto got = drain(d);
    feed(d, std::string_view(stream).substr(cut));
    for (auto& e : drain(d)) got.push_back(e);
    REQUIRE(got == want);
  }
  WsDecoder d(4096);
  std::vector<std::pair<Ev, std::string>> got;
  for (const char c : stream) { feed(d, {&c, 1}); for (auto& e : drain(d)) got.push_back(e); }
  CHECK(got == want);
}

TEST_CASE("decoder survives a long stream through compaction without allocating a larger buffer") {
  WsDecoder d(2000);
  std::mt19937 rng(3);
  std::string pending;
  std::vector<std::string> want, got;
  for (int i = 0; i < 20000; ++i) {
    std::string m(rng() % 2000, static_cast<char>('a' + i % 26));
    pending += server_frame(WsOp::Text, true, m);
    want.push_back(std::move(m));
  }
  for (std::string_view rest = pending; !rest.empty();) {
    const std::size_t n = std::min<std::size_t>(rest.size(), 1 + rng() % 5000);
    feed(d, rest.substr(0, n));
    rest.remove_prefix(n);
    for (auto& e : drain(d)) { REQUIRE(e.first == Ev::Text); got.push_back(e.second); }
  }
  CHECK(got == want);
}

TEST_CASE("decoder rejects protocol violations and oversized messages, and stays failed") {
  auto first = [](const std::string& bytes, std::size_t max = 1000) {
    WsDecoder d(max);
    feed(d, bytes);
    const auto ev = drain(d);
    REQUIRE(!ev.empty());
    std::string_view p;
    CHECK(d.next(p) == Ev::ProtocolError);
    return ev.back().first;
  };
  std::string masked = server_frame(WsOp::Text, true, "abcd");
  masked[1] = static_cast<char>(masked[1] | 0x80);
  CHECK(first(masked) == Ev::ProtocolError);
  std::string rsv = server_frame(WsOp::Text, true, "x");
  rsv[0] = static_cast<char>(rsv[0] | 0x40);
  CHECK(first(rsv) == Ev::ProtocolError);
  CHECK(first(server_frame(static_cast<WsOp>(3), true, "x")) == Ev::ProtocolError);
  CHECK(first(server_frame(static_cast<WsOp>(11), true, "x")) == Ev::ProtocolError);
  CHECK(first(server_frame(WsOp::Continuation, true, "x")) == Ev::ProtocolError);
  CHECK(first(server_frame(WsOp::Text, false, "x") + server_frame(WsOp::Text, true, "y")) == Ev::ProtocolError);
  CHECK(first(server_frame(WsOp::Ping, false, "x")) == Ev::ProtocolError);
  CHECK(first(server_frame(WsOp::Ping, true, std::string(126, 'p'))) == Ev::ProtocolError);
  CHECK(first(std::string("\x81\x7e\x00\x05hello", 9)) == Ev::ProtocolError);               // non-minimal 16-bit length
  CHECK(first(std::string("\x81\x7f\x80\x00\x00\x00\x00\x00\x00\x00", 10)) == Ev::ProtocolError);  // 2^63
  CHECK(first(server_frame(WsOp::Text, true, std::string(1001, 'x'))) == Ev::TooBig);
  CHECK(first(server_frame(WsOp::Text, false, std::string(600, 'x')) + server_frame(WsOp::Continuation, true, std::string(600, 'x'))) == Ev::TooBig);
  // Only the header of the oversized frame is needed to refuse it.
  CHECK(first(std::string("\x81\x7f\x00\x00\x00\x00\x7f\xff\xff\xff", 10)) == Ev::TooBig);
  WsDecoder ok(1000);
  feed(ok, server_frame(WsOp::Text, true, std::string(1000, 'x')));
  CHECK(drain(ok).size() == 1);
}

TEST_CASE("crypto: published vectors") {
  // RFC 4231 test case 2 and the widely published key/fox vector.
  auto h = hmac_sha256_hex("Jefe", "what do ya want for nothing?");
  CHECK(std::string(h.data(), 64) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  h = hmac_sha256_hex("key", "The quick brown fox jumps over the lazy dog");
  CHECK(std::string(h.data(), 64) == "f7bc83f430538424b13298e6aa6fb143ef4d59a14946175997479dbc2d1a3cd8");
  CHECK(ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");  // RFC 6455 section 1.3
  CHECK(BybitRest::prehash("1658384314791", "XXXXXXXXXX", "5000", "category=option&symbol=BTC-29JUL22-25000-C") ==
        "1658384314791XXXXXXXXXX5000category=option&symbol=BTC-29JUL22-25000-C");  // string given in the venue's guide
}

TEST_CASE("URL parsing") {
  Url u = Url::parse("wss://stream.bybit.com/v5/public/linear?x=1");
  CHECK((u.tls && u.host == "stream.bybit.com" && u.port == 443 && u.target == "/v5/public/linear?x=1" && u.authority() == "stream.bybit.com"));
  u = Url::parse("http://[::1]:8080");
  CHECK((!u.tls && u.host == "::1" && u.port == 8080 && u.target == "/" && u.authority() == "[::1]:8080"));
  for (const char* bad : {"stream.bybit.com", "ftp://x/", "wss://", "wss://h:0/", "wss://h:99999/", "wss://h:/", "wss://user:pw@h/", "wss://h/a b", "wss://h/\r\nX: y", "wss://[::1/"})
    CHECK_THROWS_AS(Url::parse(bad), NetError);
}

TEST_CASE("plain-text connections leave the machine under no circumstances") {
  CHECK_THROWS_WITH_AS(Stream::connect(Url::parse("http://192.0.2.1/"), 200), doctest::Contains("loopback"), NetError);
  CHECK_THROWS_AS(OrderEntryEndpoints::loopback("wss://stream.bybit.com/v5/trade", "ws://127.0.0.1/", "http://127.0.0.1/"), NetError);
}

TEST_CASE("HTTP responses: both framings, every split position, hostile input") {
  const std::string chunked = "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\nX-A:  b \r\n\r\n4;ext=1\r\nWiki\r\n5\r\npedia\r\n0\r\nTrailer: 1\r\n\r\n";
  const std::string sized = "HTTP/1.1 200 OK\r\nContent-Length: 9\r\nConnection: close\r\n\r\nWikipedia";
  for (const std::string& s : {chunked, sized})
    for (std::size_t cut = 0; cut <= s.size(); ++cut) {
      HttpResponseParser p;
      p.feed(std::string_view(s).substr(0, cut));
      p.feed(std::string_view(s).substr(cut));
      REQUIRE(p.done());
      CHECK(p.keep_alive() == (&s == &chunked || s == chunked));
      const HttpResponse r = p.take();
      CHECK((r.status == 200 && r.body == "Wikipedia"));
    }
  for (const char* bad : {"SMTP 220\r\n\r\n", "HTTP/1.1 abc\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", "HTTP/1.1 200 OK\r\nContent-Length: 99999999999\r\n\r\n",
                          "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n"}) {
    HttpResponseParser p;
    CHECK_THROWS_AS(p.feed(bad), NetError);
  }
  HttpResponseParser cut;
  cut.feed("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nWiki");
  CHECK_THROWS_AS(cut.finish(), NetError);
}

TEST_CASE("clock offset keeps the sample with the smallest round trip") {
  // True offset 250 ms; asymmetric legs. The error must stay within half the round trip.
  ClockOffset c;
  const Nanos truth = 250 * kMilli;
  std::mt19937 rng(5);
  for (int i = 0; i < 200; ++i) {
    const Nanos up = 10 * kMilli + static_cast<Nanos>(rng() % 90) * kMilli, down = 10 * kMilli + static_cast<Nanos>(rng() % 90) * kMilli;
    const Nanos t0 = 1'000 * kSecond + i * kSecond;
    c.add(t0, up + down, t0 + up + truth);
    CHECK(std::abs(c.offset_ns() - truth) <= c.error_bound_ns());
  }
  CHECK(c.samples() == 200);
  CHECK(c.min_rtt_ns() < 60 * kMilli);
  CHECK(ClockOffset{}.valid() == false);
}

TEST_CASE("back-off grows to the cap with jitter and resets") {
  Backoff b(100, 1000, 1);
  for (const int c : {100, 200, 400, 800, 1000, 1000}) { const int v = b.next_ms(); CHECK(v >= c / 2); CHECK(v <= c); }
  b.reset();
  CHECK(b.next_ms() <= 100);
}

TEST_CASE("credentials: file permissions, content rules, redaction") {
  const TempDir dir;
  const std::string good = "# comment\napi_key = AbC123\napi_secret=  s3cr3tValue \n";
  const Credentials c = Credentials::from_file(dir.file("ok", good));
  CHECK(c.key.view() == "AbC123");
  CHECK(c.secret.view() == "s3cr3tValue");
  CHECK_NOTHROW(Credentials::from_file(dir.file("ro", good, 0400)));
  for (const int mode : {0640, 0604, 0644, 0660, 0700}) CHECK_THROWS_WITH(Credentials::from_file(dir.file("m" + std::to_string(mode), good, mode)), doctest::Contains("0600"));
  REQUIRE(::symlink((dir.path + "/ok").c_str(), (dir.path + "/link").c_str()) == 0);
  CHECK_THROWS_WITH(Credentials::from_file(dir.path + "/link"), doctest::Contains("symbolic link"));
  CHECK_THROWS(Credentials::from_file(dir.path));
  CHECK_THROWS(Credentials::from_file(dir.path + "/absent"));
  CHECK_THROWS(Credentials::from_file(dir.file("nokey", "api_key = a\n")));
  CHECK_THROWS(Credentials::from_file(dir.file("twice", good + "api_key = other\n")));
  CHECK_THROWS(Credentials::from_file(dir.file("inject", "api_key = a\",\"x\napi_secret = b\n")));
  CHECK(c.redact("error sign! origin_string[1658AbC1235000x] s3cr3tValue") == "error sign! origin_string[1658<redacted>5000x] <redacted>");

  ::unsetenv("HFT_BYBIT_API_KEY");
  CHECK_THROWS(Credentials::from_environment());
  ::setenv("HFT_BYBIT_API_KEY", "EnvKey1", 1);
  ::setenv("HFT_BYBIT_API_SECRET", "EnvSecret1", 1);
  CHECK(Credentials::load("").key.view() == "EnvKey1");
  CHECK(std::getenv("HFT_BYBIT_API_SECRET") == nullptr);  // not inherited by child processes
}

TEST_CASE("live gate: every combination of conditions") {
  const TempDir dir;
  const std::uint64_t hash = 0x00ab12cd34ef5678ull;
  const Nanos now = 1'797'400'000 * kSecond;  // 2026-12-16T05:46:40Z
  auto auth = [](const std::string& h, const std::string& cap, const std::string& exp) {
    return "hft-live-authorization 1\nconfig_hash = " + h + "\ncapital_cap_usdt = " + cap + "\nexpires_utc = " + exp + "\n";
  };
  const std::string hex = LiveGate::hash_hex(hash), soon = "2026-12-17T00:00:00Z";
  CHECK(hex == "00ab12cd34ef5678");
  struct AuthCase { std::string file; std::optional<GateError> want; };
  const std::vector<AuthCase> auths = {
      {dir.file("good", auth(hex, "500", soon)), std::nullopt},
      {"", GateError::AuthorizationMissing},
      {dir.path + "/absent", GateError::AuthorizationUnreadable},
      {dir.file("perm", auth(hex, "500", soon), 0644), GateError::AuthorizationUnreadable},
      {dir.file("magic", "config_hash = " + hex + "\ncapital_cap_usdt = 500\nexpires_utc = " + soon + "\n"), GateError::AuthorizationMalformed},
      {dir.file("nocap", "hft-live-authorization 1\nconfig_hash = " + hex + "\nexpires_utc = " + soon + "\n"), GateError::AuthorizationMalformed},
      {dir.file("badcap", auth(hex, "-5", soon)), GateError::AuthorizationMalformed},
      {dir.file("nan", auth(hex, "nan", soon)), GateError::AuthorizationMalformed},
      {dir.file("inf", auth(hex, "inf", soon)), GateError::AuthorizationMalformed},
      {dir.file("baddate", auth(hex, "500", "2026-02-30T00:00:00Z")), GateError::AuthorizationMalformed},
      {dir.file("hash", auth("00ab12cd34ef5679", "500", soon)), GateError::ConfigHashMismatch},
      {dir.file("lowcap", auth(hex, "99.99", soon)), GateError::CapitalExceedsCap},
      {dir.file("expired", auth(hex, "500", "2026-12-16T05:46:40Z")), GateError::Expired},
      {dir.file("far", auth(hex, "500", "2026-12-24T00:00:00Z")), GateError::ExpiryTooFar},
  };
  const std::string phrase = LiveGate::confirmation_phrase(hash), other = LiveGate::confirmation_phrase(hash + 1);
  const std::vector<std::pair<const char*, std::optional<GateError>>> confirms = {
      {phrase.c_str(), std::nullopt}, {nullptr, GateError::ConfirmationMissing}, {"", GateError::ConfirmationMissing},
      {"yes", GateError::ConfirmationMismatch}, {other.c_str(), GateError::ConfirmationMismatch}};
  int combos = 0, allowed = 0;
  for (const bool compiled : {false, true})
    for (const char* mode : {"paper", "testnet", "live", "LIVE", ""})
      for (const double capital : {100.0, 0.0})
        for (const auto& a : auths)
          for (const auto& [confirm, confirm_err] : confirms) {
            ++combos;
            GateInputs in;
            in.compiled_live = compiled;
            in.mode = mode;
            in.config_hash = hash;
            in.requested_capital_usdt = capital;
            in.authorization_file = a.file;
            in.confirmation = confirm;
            in.now = now;
            const GateDecision d = LiveGate::evaluate(in);
            const std::string m = mode;
            std::vector<GateError> want;
            if (m != "paper" && m != "testnet" && m != "live") want = {GateError::UnknownMode};
            else if (m != "live") { if (confirm && *confirm) want = {GateError::ConfirmationWithoutLiveMode}; }
            else {
              if (!compiled) want.push_back(GateError::NotCompiled);
              if (capital <= 0) want.push_back(GateError::CapitalNotDeclared);
              if (a.want && !(a.want == GateError::CapitalExceedsCap && capital <= 0)) want.push_back(*a.want);
              if (confirm_err) want.push_back(*confirm_err);
              if (want.empty() && !kLiveCompiled) want.push_back(GateError::NotCompiled);  // inputs cannot talk a default build into it
            }
            INFO("mode=", m, " compiled=", compiled, " capital=", capital, " auth=", a.file, " msg=", d.message);
            REQUIRE(d.errors == want);
            REQUIRE(d.ok() == d.message.empty());
            const bool mainnet = d.endpoints && d.endpoints->kind() == OrderEntryEndpoints::Kind::Mainnet;
            REQUIRE(mainnet == (kLiveCompiled && compiled && m == "live" && want.empty()));
            REQUIRE(d.endpoints.has_value() == (want.empty() && m != "paper"));
            if (mainnet) { ++allowed; CHECK((d.endpoints->capital_cap_usdt() == 500 && d.endpoints->expires_ns() == 1'797'465'600 * kSecond)); }
            if (d.endpoints && !mainnet) CHECK(d.endpoints->trade_ws().find("testnet") != std::string::npos);
          }
  CHECK(combos == 2 * 5 * 2 * 14 * 5);
  CHECK(allowed == (kLiveCompiled ? 1 : 0));
}

TEST_CASE("live gate reads the configuration; defaults are safe") {
  ::unsetenv(LiveGate::kConfirmVariable);
  const Config empty = Config::parse("[risk]\nx = 1\n");
  const GateDecision d = LiveGate::evaluate(empty, wall_now());
  CHECK((d.ok() && d.mode == TradingMode::Paper && !d.endpoints));
  const Config live = Config::parse("[mode]\ntrading = live\n[live]\nmax_capital_usdt = 100\n");
  const GateDecision r = LiveGate::evaluate(live, wall_now());
  CHECK((!r.ok() && r.mode == TradingMode::Live && !r.endpoints));
  CHECK_NOTHROW(live.check_all_used());
  Nanos t;
  CHECK((LiveGate::parse_utc("1970-01-02T00:00:00Z", t) && t == kDay));
  for (const char* bad : {"2026-13-01T00:00:00Z", "2026-12-16 00:00:00Z", "2026-12-16T24:00:00Z", "2026-12-16T00:00:00", ""}) CHECK(!LiveGate::parse_utc(bad, t));
}

TEST_CASE("TLS: untrusted issuer and wrong host name are refused, a valid chain works") {
  const TempDir dir;
  auto make_cert = [&](const std::string& name, const std::string& san) {
    const std::string crt = dir.path + "/" + name + ".crt", key = dir.path + "/" + name + ".key";
    const std::string cmd = "openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=test -addext subjectAltName=" + san + " -keyout " + key + " -out " + crt + " 2>/dev/null";
    return std::pair(std::system(cmd.c_str()) == 0, std::vector<std::string>{"--tls", crt, key});
  };
  const auto [made, args] = make_cert("local", "DNS:localhost");
  if (!made) { std::puts("*** SKIPPED: TLS test needs the openssl command ***"); return; }
  const auto [made2, args2] = make_cert("other", "DNS:example.test");
  REQUIRE(made2);
  const MockVenue good(args), wrong_name(args2);
  REQUIRE_MOCK(good);
  REQUIRE_MOCK(wrong_name);
  WsOptions trusting;
  trusting.ca_file = args[1];
  WsClient strict, ok(trusting);
  CHECK_THROWS_WITH_AS(strict.connect(good.ws("/echo", "wss", "localhost")), doctest::Contains("certificate verify failed"), NetError);
  ok.connect(good.ws("/echo", "wss", "localhost"));
  CHECK((ok.tls_version() == "TLSv1.3" || ok.tls_version() == "TLSv1.2"));
  REQUIRE(ok.send_text("hello"));
  WsMessage m;
  REQUIRE(ok.poll(m, 2000) == WsPoll::Message);
  CHECK(m.payload == "hello");
  CHECK_THROWS_AS(ok.connect(good.ws("/echo", "wss", "127.0.0.1")), NetError);  // the certificate does not name the address
  trusting.ca_file = args2[1];
  WsClient mismatch(trusting);
  CHECK_THROWS_WITH_AS(mismatch.connect(wrong_name.ws("/echo", "wss", "localhost")), doctest::Contains("ostname mismatch"), NetError);
}

TEST_CASE("WebSocket client: echo of all sizes, oversize protection, close handshake, REST clock offset") {
  const MockVenue mock;
  REQUIRE_MOCK(mock);
  WsOptions o;
  o.max_message = 100'000;
  o.max_send = 200'000;
  WsClient c(o);
  c.connect(mock.ws("/echo"));
  WsMessage m;
  for (const std::size_t n : {0u, 1u, 125u, 126u, 65535u, 65536u, 100'000u}) {
    const std::string s(n, 'q');
    const Nanos before = wall_now();
    REQUIRE(c.send_text(s));
    REQUIRE(c.poll(m, 2000) == WsPoll::Message);
    CHECK(m.payload == s);
    CHECK((m.recv_ns >= before && m.recv_ns <= wall_now()));
  }
  CHECK(c.poll(m, 0) == WsPoll::Timeout);
  REQUIRE(c.send_text(std::string(100'001, 'q')));
  CHECK(c.poll(m, 2000) == WsPoll::Closed);
  CHECK(c.error().find("size limit") != std::string::npos);
  CHECK(!c.send_text("x"));  // a closed client reports "not sent"
  c.connect(mock.ws("/echo"));
  c.close();
  CHECK(!c.is_open());
  CHECK(c.close_code() == 1000);
  CHECK_THROWS_AS(c.connect(mock.http() + "/nothing"), NetError);  // not a WebSocket endpoint

  BybitRest rest(mock.http());
  const ClockOffset off = rest.measure_clock_offset(12, 1);  // also crosses the server's keep-alive limit twice
  CHECK(off.samples() == 12);
  CHECK(std::abs(off.offset_ns() - 250 * kMilli) <= off.error_bound_ns() + kMilli);
}

namespace {
// Applies the ring to real books and checks every message against what the mock guarantees.
struct Consumer {
  explicit Consumer(std::size_t cap) : ring(cap) {}
  void drain() {
    while (const MdMsg* m = ring.front()) {
      L2Book& b = books[m->h.instr];
      switch (m->h.type) {
        case MsgType::Disconnect: b.invalidate(); ++disconnects; break;
        case MsgType::Trade: ++trades; volume += m->levels[0].qty; rpi += (m->h.flags & kFlagRpi) != 0; break;
        default:
          if (b.apply(*m) != BookStatus::Ok || b.bids().qty_at(1200 * (m->h.instr ? 10 : 1)) != m->h.seq) ++bad;
          ++applied;
      }
      ring.pop();
    }
  }
  SpscRing<MdMsg> ring;
  std::array<L2Book, 2> books;
  std::uint64_t applied = 0, bad = 0, disconnects = 0, trades = 0, volume = 0, rpi = 0;
};

PublicFeedConfig fast_config(const MockVenue& mock, const std::string& scenario) {
  PublicFeedConfig c;
  c.url = mock.ws("/v5/public/linear?scenario=" + scenario);
  c.backoff_min_ms = 5;
  c.backoff_max_ms = 50;
  c.silence_probe_ms = 100;
  c.silence_dead_ms = 300;
  return c;
}
}  // namespace

TEST_CASE("public feed keeps books exact through every kind of disruption") {
  struct Case { const char* scenario; std::size_t ring; std::uint64_t applied; std::function<bool(const FeedStats&, const Consumer&)> expect; };
  const std::vector<Case> cases = {
      {"normal", 256, 300, [](const FeedStats& s, const Consumer& c) { return s.gaps == 0 && s.reconnects == 0 && c.disconnects == 0 && s.fast_path == s.deltas; }},
      {"gap", 256, 300, [](const FeedStats& s, const Consumer& c) { return s.gaps == 2 && s.resubscribes == 2 && s.reconnects == 0 && c.disconnects == 2; }},
      {"drop", 256, 300, [](const FeedStats& s, const Consumer& c) { return s.reconnects >= 1 && c.disconnects == 2 * s.reconnects && s.gaps == 0; }},
      {"malformed", 256, 300, [](const FeedStats& s, const Consumer& c) { return s.parse_errors == 1 && s.reconnects == 1 && c.disconnects == 2; }},
      {"fragmented", 256, 100, [](const FeedStats& s, const Consumer& c) { return s.gaps == 0 && s.reconnects == 0; }},
  };
  for (const Case& k : cases) {
    const MockVenue mock;
    REQUIRE_MOCK(mock);
    Consumer c(k.ring);
    BybitPublicFeed feed(fast_config(mock, k.scenario), kSpecs, c.ring);
    feed.start();
    const bool done = eventually([&] { c.drain(); return c.applied >= k.applied && feed.stats().synced && c.books[0].valid() && c.books[1].valid() && k.expect(feed.stats(), c); }, 10000);
    const FeedStats s = feed.stats();
    INFO(k.scenario, ": ", feed.last_error(), " applied=", c.applied, " gaps=", s.gaps, " reconnects=", s.reconnects, " disconnects=", c.disconnects, " resub=", s.resubscribes);
    CHECK(done);
    CHECK(c.bad == 0);
    feed.stop();
    CHECK(!feed.stats().connected);
    c.drain();
    CHECK(!c.books[0].valid());  // stopping invalidates too
    CHECK(feed.parse_latency().count() > 0);
  }
}

TEST_CASE("public feed: a full ring is announced and repaired, never papered over") {
  const MockVenue mock;
  REQUIRE_MOCK(mock);
  Consumer c(64);
  BybitPublicFeed feed(fast_config(mock, "burst"), kSpecs, c.ring);
  feed.start();
  REQUIRE(eventually([&] { return feed.stats().ring_full > 100; }));  // consumer stalled on purpose
  CHECK(!feed.stats().synced);
  const bool repaired = eventually([&] { c.drain(); return feed.stats().synced && c.books[0].valid() && c.books[1].valid() && c.applied > 400; }, 10000);
  INFO(feed.last_error());
  CHECK(repaired);
  CHECK(c.bad == 0);
  CHECK(c.disconnects >= 2);
  CHECK(feed.stats().gaps >= 1);
  CHECK(feed.stats().reconnects == 0);
}

TEST_CASE("public feed: trade batches, dead connection, refused subscription") {
  {
    const MockVenue mock;
    REQUIRE_MOCK(mock);
    Consumer c(2048);
    BybitPublicFeed feed(fast_config(mock, "trades"), kSpecs, c.ring);
    feed.start();
    CHECK(eventually([&] { c.drain(); return c.trades == 600; }));
    CHECK(c.volume == 2 * 300 * 301 / 2);  // every print arrived intact in its own slot
    CHECK(c.rpi == 120);
    CHECK(feed.stats().trades == 600);
  }
  {
    const MockVenue mock;
    REQUIRE_MOCK(mock);
    Consumer c(64);
    BybitPublicFeed feed(fast_config(mock, "silent"), kSpecs, c.ring);
    feed.start();
    CHECK(eventually([&] { c.drain(); return feed.stats().reconnects >= 2; }));
    CHECK(feed.last_error().find("no data") != std::string::npos);
    CHECK(c.disconnects >= 2);
  }
  {
    const MockVenue mock;
    REQUIRE_MOCK(mock);
    Consumer c(64);
    BybitPublicFeed feed(fast_config(mock, "reject"), kSpecs, c.ring);
    feed.start();
    CHECK(eventually([&] { return feed.last_error().find("rejected by the venue") != std::string::npos; }));
    CHECK(!feed.stats().synced);
    CHECK(c.applied == 0);
  }
}

// The only door to production order entry.
//
// BybitOrderGateway needs an OrderEntryEndpoints object. Testnet and loopback ones can be made freely;
// a mainnet one can only be made by LiveGate, and only when every condition below holds:
//   1. the binary was built with HFT_ENABLE_LIVE,
//   2. the configuration says mode.trading = live,
//   3. an owner-only authorization file names the exact configuration hash, a capital cap that covers
//      what the configuration may put at risk, and an expiry time at most 7 days ahead,
//   4. HFT_LIVE_CONFIRM holds the confirmation phrase, which includes the configuration hash.
// Anything missing is an error with its own code. There is no fallback: a live configuration without
// authorization does not become paper trading, and a confirmation phrase next to a non-live
// configuration is refused too, because the operator evidently expects something else to happen.
#pragma once
#include <time.h>

#include <charconv>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "hft/core/config.hpp"
#include "hft/net/credentials.hpp"
#include "hft/net/stream.hpp"

namespace hft::net {

#ifdef HFT_ENABLE_LIVE
inline constexpr bool kLiveCompiled = true;
#else
inline constexpr bool kLiveCompiled = false;
#endif

class OrderEntryEndpoints {
 public:
  enum class Kind : std::uint8_t { Loopback, Testnet, Mainnet };

  static OrderEntryEndpoints testnet() {
    return {Kind::Testnet, "wss://stream-testnet.bybit.com/v5/trade", "wss://stream-testnet.bybit.com/v5/private",
            "https://api-testnet.bybit.com", "wss://stream-testnet.bybit.com/v5/public/linear"};
  }
  // For tests against a local mock venue.
  static OrderEntryEndpoints loopback(std::string trade_ws, std::string private_ws, std::string rest) {
    for (const auto& u : {trade_ws, private_ws, rest}) {
      const std::string h = Url::parse(u).host;
      if (h != "127.0.0.1" && h != "::1" && h != "localhost") throw NetError("not a loopback endpoint: " + h);
    }
    return {Kind::Loopback, std::move(trade_ws), std::move(private_ws), std::move(rest), ""};
  }

  Kind kind() const { return kind_; }
  const std::string& trade_ws() const { return trade_ws_; }
  const std::string& private_ws() const { return private_ws_; }
  const std::string& rest() const { return rest_; }
  // Market data of the same environment. Trading one environment on prices of the other is a bug.
  const std::string& public_ws() const { return public_ws_; }
  double capital_cap_usdt() const { return cap_; }  // 0 = uncapped (not real money)
  Nanos expires_ns() const { return expires_; }     // 0 = never
  // Last line of defence for real money, independent of the risk engine: no single order above the
  // authorized cap, and once the authorization has expired only orders that reduce exposure.
  bool permits(double notional_usdt, bool reduce_only, Nanos venue_now) const {
    return kind_ != Kind::Mainnet || reduce_only || (venue_now < expires_ && notional_usdt <= cap_);
  }

 private:
  friend class LiveGate;
  OrderEntryEndpoints(Kind k, std::string t, std::string p, std::string r, std::string pub)
      : kind_(k), trade_ws_(std::move(t)), private_ws_(std::move(p)), rest_(std::move(r)), public_ws_(std::move(pub)) {}
  Kind kind_;
  std::string trade_ws_, private_ws_, rest_, public_ws_;
  double cap_ = 0;
  Nanos expires_ = 0;
};

enum class TradingMode : std::uint8_t { Paper, Testnet, Live };

enum class GateError : std::uint8_t {
  UnknownMode,                  // mode.trading is not paper, testnet or live
  NotCompiled,                  // built without HFT_ENABLE_LIVE
  AuthorizationMissing,         // live.authorization_file not configured
  AuthorizationUnreadable,      // absent, wrong permissions, wrong owner, symlink
  AuthorizationMalformed,       // a field is missing or unparseable
  ConfigHashMismatch,           // authorizes a different configuration
  CapitalNotDeclared,           // live.max_capital_usdt missing or not positive
  CapitalExceedsCap,            // configuration may risk more than was authorized
  Expired,
  ExpiryTooFar,                 // more than 7 days ahead: standing permissions are not allowed
  ConfirmationMissing,
  ConfirmationMismatch,
  ConfirmationWithoutLiveMode,  // phrase set, configuration not live
};
constexpr const char* to_string(GateError e) {
  constexpr const char* n[] = {"UnknownMode", "NotCompiled", "AuthorizationMissing", "AuthorizationUnreadable",
    "AuthorizationMalformed", "ConfigHashMismatch", "CapitalNotDeclared", "CapitalExceedsCap", "Expired", "ExpiryTooFar",
    "ConfirmationMissing", "ConfirmationMismatch", "ConfirmationWithoutLiveMode"};
  return n[static_cast<int>(e)];
}

struct GateInputs {
  bool compiled_live = kLiveCompiled;
  std::string mode = "paper";
  std::uint64_t config_hash = 0;
  double requested_capital_usdt = 0;  // the most this configuration can put at risk
  std::string authorization_file;
  const char* confirmation = nullptr;  // value of HFT_LIVE_CONFIRM or nullptr
  Nanos now = 0;                       // UTC
};

struct GateDecision {
  TradingMode mode = TradingMode::Paper;
  std::vector<GateError> errors;  // everything that is wrong, not just the first
  std::string message;
  std::optional<OrderEntryEndpoints> endpoints;  // empty for paper trading and for every refusal
  bool ok() const { return errors.empty(); }
};

class LiveGate {
 public:
  static constexpr const char* kConfirmVariable = "HFT_LIVE_CONFIRM";
  static constexpr Nanos kMaxValidity = 7 * kDay;

  static std::string hash_hex(std::uint64_t h) {
    char b[17];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h));
    return b;
  }
  static std::string confirmation_phrase(std::uint64_t config_hash) {
    return "I ACCEPT REAL MONEY TRADING FOR CONFIG " + hash_hex(config_hash);
  }

  // Reads mode.trading (default paper), live.authorization_file and live.max_capital_usdt.
  static GateDecision evaluate(const Config& cfg, Nanos now) {
    GateInputs in;
    in.mode = cfg.str("mode.trading", "paper");
    in.config_hash = cfg.hash();
    in.requested_capital_usdt = cfg.num("live.max_capital_usdt", 0.0);
    in.authorization_file = cfg.str("live.authorization_file", "");
    in.confirmation = std::getenv(kConfirmVariable);
    in.now = now;
    return evaluate(in);
  }

  static GateDecision evaluate(const GateInputs& in) {
    GateDecision d;
    auto refuse = [&d](GateError e, const std::string& why) {
      d.errors.push_back(e);
      d.message += (d.message.empty() ? "" : "; ") + std::string(to_string(e)) + ": " + why;
    };
    if (in.mode == "paper") d.mode = TradingMode::Paper;
    else if (in.mode == "testnet") d.mode = TradingMode::Testnet;
    else if (in.mode == "live") d.mode = TradingMode::Live;
    else {
      refuse(GateError::UnknownMode, "mode.trading = " + in.mode + " (expected paper, testnet or live)");
      return d;
    }
    const bool phrase_set = in.confirmation && *in.confirmation;
    if (d.mode != TradingMode::Live) {
      if (phrase_set) refuse(GateError::ConfirmationWithoutLiveMode, std::string(kConfirmVariable) + " is set but mode.trading = " + in.mode);
      else if (d.mode == TradingMode::Testnet) d.endpoints = OrderEntryEndpoints::testnet();
      return d;
    }

    if (!in.compiled_live) refuse(GateError::NotCompiled, "this binary was built without HFT_ENABLE_LIVE");
    if (!(in.requested_capital_usdt > 0)) refuse(GateError::CapitalNotDeclared, "live.max_capital_usdt must be positive");
    double cap = 0;
    Nanos expires = 0;
    check_authorization(in, cap, expires, refuse);
    if (!phrase_set) refuse(GateError::ConfirmationMissing, std::string(kConfirmVariable) + " is not set");
    else if (in.confirmation != confirmation_phrase(in.config_hash)) refuse(GateError::ConfirmationMismatch, std::string(kConfirmVariable) + " does not hold the phrase for this configuration");
    if (!d.errors.empty()) return d;

    if constexpr (kLiveCompiled) {  // the production URLs do not even exist in a default build
      OrderEntryEndpoints e(OrderEntryEndpoints::Kind::Mainnet, "wss://stream.bybit.com/v5/trade", "wss://stream.bybit.com/v5/private",
                            "https://api.bybit.com", "wss://stream.bybit.com/v5/public/linear");
      e.cap_ = cap;
      e.expires_ = expires;
      d.endpoints = std::move(e);
    } else {
      refuse(GateError::NotCompiled, "this binary was built without HFT_ENABLE_LIVE");
    }
    return d;
  }

  // Strict "YYYY-MM-DDTHH:MM:SSZ".
  static bool parse_utc(std::string_view s, Nanos& out) {
    if (s.size() != 20) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
      const char want = "dddd-dd-ddTdd:dd:ddZ"[i];
      if (want == 'd' ? (s[i] < '0' || s[i] > '9') : s[i] != want) return false;
    }
    auto num = [&](std::size_t at, std::size_t n) {
      int v = 0;
      for (std::size_t i = at; i < at + n; ++i) v = v * 10 + (s[i] - '0');
      return v;
    };
    tm t{};
    t.tm_year = num(0, 4) - 1900;
    t.tm_mon = num(5, 2) - 1;
    t.tm_mday = num(8, 2);
    t.tm_hour = num(11, 2);
    t.tm_min = num(14, 2);
    t.tm_sec = num(17, 2);
    const tm want = t;
    const time_t sec = ::timegm(&t);  // normalises, so a nonexistent date comes back changed
    if (t.tm_year != want.tm_year || t.tm_mon != want.tm_mon || t.tm_mday != want.tm_mday || t.tm_hour != want.tm_hour ||
        t.tm_min != want.tm_min || t.tm_sec != want.tm_sec || sec <= 0)
      return false;
    out = static_cast<Nanos>(sec) * kSecond;
    return true;
  }

 private:
  template <class Refuse>
  static void check_authorization(const GateInputs& in, double& cap, Nanos& expires, Refuse&& refuse) {
    if (in.authorization_file.empty()) { refuse(GateError::AuthorizationMissing, "live.authorization_file is not configured"); return; }
    SecretString file;
    std::string_view hash, cap_s, exp_s;
    try {
      file = read_private_file(in.authorization_file);
    } catch (const std::exception& e) {
      refuse(GateError::AuthorizationUnreadable, e.what());
      return;
    }
    try {
      const std::string_view text = file.view();
      if (!text.starts_with("hft-live-authorization 1\n")) throw std::runtime_error("first line must be 'hft-live-authorization 1'");
      for (const auto& [name, dst] : {std::pair{"config_hash", &hash}, {"capital_cap_usdt", &cap_s}, {"expires_utc", &exp_s}})
        if (!find_setting(text, name, *dst)) throw std::runtime_error(std::string("missing ") + name);
      const auto [p, ec] = std::from_chars(cap_s.data(), cap_s.data() + cap_s.size(), cap);
      if (ec != std::errc{} || p != cap_s.data() + cap_s.size() || !(cap > 0) || !(cap < 1e12)) throw std::runtime_error("capital_cap_usdt must be a positive number");
      if (!parse_utc(exp_s, expires)) throw std::runtime_error("expires_utc must look like 2026-01-31T18:00:00Z");
    } catch (const std::exception& e) {
      refuse(GateError::AuthorizationMalformed, e.what());
      return;
    }
    if (hash != hash_hex(in.config_hash)) refuse(GateError::ConfigHashMismatch, "file authorizes " + std::string(hash.substr(0, 32)) + ", configuration is " + hash_hex(in.config_hash));
    if (in.requested_capital_usdt > cap) refuse(GateError::CapitalExceedsCap, "configuration may risk more than the authorized cap");
    if (in.now >= expires) refuse(GateError::Expired, "authorization expired at " + std::string(exp_s));
    else if (expires - in.now > kMaxValidity) refuse(GateError::ExpiryTooFar, "authorization may be valid for at most 7 days");
  }
};

}  // namespace hft::net

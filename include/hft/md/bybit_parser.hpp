// Bybit v5 public stream parser (orderbook.N.SYM and publicTrade.SYM).
//
// Two implementations with identical contracts:
//   parse_bybit_fast     - single-pass scanner specialised to the venue's grammar. Hot path.
//   parse_bybit_simdjson - general JSON parser. Reference for differential tests and benchmarks.
// The scanner tolerates key reordering (it dispatches on keys) but rejects anything it does not
// recognise structurally; callers treat Malformed as a feed fault, never as "no news".
#pragma once
#include <simdjson.h>

#include <limits>
#include <string_view>

#include "hft/md/message.hpp"

namespace hft {

enum class ParseStatus : std::uint8_t { Ok, Ignored, Malformed, Overflow };

// Upper bound for a plausible millisecond timestamp (year 2100). Larger values are corrupt input and
// would overflow when converted to nanoseconds.
inline constexpr std::int64_t kMaxTimestampMs = 4'102'444'800'000;

namespace detail {

struct Cursor {
  const char* p;
  const char* end;
  bool eof() const { return p >= end; }
  bool eat(char c) {
    if (p < end && *p == c) { ++p; return true; }
    return false;
  }
  // Reads a quoted string without escapes (the venue never escapes these fields).
  bool str(std::string_view& out) {
    if (!eat('"')) return false;
    const char* s = p;
    while (p < end && *p != '"') ++p;
    if (p >= end) return false;
    out = {s, static_cast<std::size_t>(p - s)};
    ++p;
    return true;
  }
  bool integer(std::int64_t& out) {
    if (eof() || *p < '0' || *p > '9') return false;
    std::int64_t v = 0;
    int digits = 0;
    while (p < end && *p >= '0' && *p <= '9') {
      if (++digits > 18) return false;
      v = v * 10 + (*p++ - '0');
    }
    out = v;
    return true;
  }
  // Skips any JSON value; used for fields we do not consume.
  bool skip_value() {
    int depth = 0;
    while (p < end) {
      const char c = *p;
      if (c == '"') {
        ++p;
        while (p < end && *p != '"') p += (*p == '\\') ? 2 : 1;
        if (p >= end) return false;
        ++p;
      } else if (c == '{' || c == '[') {
        ++depth; ++p;
      } else if (c == '}' || c == ']') {
        if (depth == 0) return true;
        --depth; ++p;
      } else if (c == ',' && depth == 0) {
        return true;
      } else {
        ++p;
        continue;
      }
      if (depth == 0 && (p >= end || *p == ',' || *p == '}' || *p == ']')) return true;
    }
    return depth == 0;
  }
};

// Parses a decimal up to `stop` into integer units. Fails on non-multiples of the unit: a price off
// the tick grid means our instrument metadata is wrong, which must not be silently rounded away.
inline bool decimal_until(Cursor& c, char stop, const DecimalScale& s, std::int64_t& out) {
  std::int64_t v = 0;
  int frac = -1, digits = 0;
  while (c.p < c.end) {
    const char ch = *c.p++;
    if (ch >= '0' && ch <= '9') {
      if (++digits > 18) return false;
      if (frac >= 0) {
        if (frac >= s.decimals) {
          if (ch != '0') return false;
          continue;
        }
        ++frac;
      }
      v = v * 10 + (ch - '0');
    } else if (ch == '.') {
      if (frac >= 0) return false;
      frac = 0;
    } else if (ch == stop) {
      if (digits == 0) return false;
      for (int i = frac < 0 ? 0 : frac; i < s.decimals; ++i) {
        if (v > std::numeric_limits<std::int64_t>::max() / 10) return false;  // would wrap into a plausible price
        v *= 10;
      }
      if (s.unit != 1) {
        if (v % s.unit != 0) return false;
        v /= s.unit;
      }
      out = v;
      return true;
    } else {
      return false;
    }
  }
  return false;
}

inline ParseStatus level(Cursor& c, const InstrumentSpec& spec, Level& out) {
  std::int64_t px, qty;
  if (!c.eat('[') || !c.eat('"') || !decimal_until(c, '"', spec.px_scale, px) || !c.eat(',') ||
      !c.eat('"') || !decimal_until(c, '"', spec.qty_scale, qty) || !c.eat(']'))
    return ParseStatus::Malformed;
  if (px > std::numeric_limits<Ticks>::max() || qty > std::numeric_limits<std::uint32_t>::max())
    return ParseStatus::Overflow;
  out = {static_cast<Ticks>(px), static_cast<std::uint32_t>(qty)};
  return ParseStatus::Ok;
}

inline ParseStatus levels(Cursor& c, const InstrumentSpec& spec, Level* dst, std::size_t cap,
                          std::uint16_t& n) {
  n = 0;
  if (!c.eat('[')) return ParseStatus::Malformed;
  if (c.eat(']')) return ParseStatus::Ok;
  do {
    if (n >= cap) return ParseStatus::Overflow;
    if (auto st = level(c, spec, dst[n]); st != ParseStatus::Ok) return st;
    ++n;
  } while (c.eat(','));
  return c.eat(']') ? ParseStatus::Ok : ParseStatus::Malformed;
}

inline bool topic_symbol(std::string_view topic, std::string_view& sym, bool& is_trade) {
  const auto dot = topic.rfind('.');
  if (dot == std::string_view::npos) return false;
  sym = topic.substr(dot + 1);
  if (topic.starts_with("orderbook.")) { is_trade = false; return true; }
  if (topic.starts_with("publicTrade.")) { is_trade = true; return true; }
  return false;
}

}  // namespace detail

// Resolver: InstrId or -1 for a symbol. Sink: void(const MdMsg&), called once per book message and
// once per trade print. `scratch` avoids putting 8 KB on the stack and lets callers parse in place.
template <class Resolver, class Sink>
ParseStatus parse_bybit_fast(std::string_view json, const InstrumentSpec* specs, Resolver&& resolve,
                             Nanos recv_ns, MdMsg& scratch, Sink&& sink) {
  using namespace detail;
  Cursor c{json.data(), json.data() + json.size()};
  if (!c.eat('{')) return ParseStatus::Malformed;
  std::string_view key, topic, type, sym;
  std::int64_t ts = 0, cts = 0, u = 0;
  bool is_trade = false, have_data = false;
  int instr = -1;
  MdMsg& m = scratch;
  m.h.n_bids = m.h.n_asks = 0;

  do {
    if (!c.str(key) || !c.eat(':')) return ParseStatus::Malformed;
    if (key == "topic") {
      if (!c.str(topic)) return ParseStatus::Malformed;
      if (!topic_symbol(topic, sym, is_trade)) return ParseStatus::Ignored;
      instr = resolve(sym);
      if (instr < 0) return ParseStatus::Ignored;
    } else if (key == "type") {
      if (!c.str(type)) return ParseStatus::Malformed;
    } else if (key == "ts") {
      if (!c.integer(ts)) return ParseStatus::Malformed;
    } else if (key == "cts") {
      if (!c.integer(cts)) return ParseStatus::Malformed;
    } else if (key == "data" && instr >= 0) {
      const InstrumentSpec& spec = specs[instr];
      have_data = true;
      if (!is_trade) {
        if (!c.eat('{')) return ParseStatus::Malformed;
        bool got_b = false, got_a = false;
        do {
          if (!c.str(key) || !c.eat(':')) return ParseStatus::Malformed;
          if (key == "b") {
            if (got_a) return ParseStatus::Malformed;  // asks must follow bids in our layout
            if (auto st = levels(c, spec, m.levels, kMaxMsgLevels, m.h.n_bids); st != ParseStatus::Ok) return st;
            got_b = true;
          } else if (key == "a") {
            if (!got_b) return ParseStatus::Malformed;
            if (auto st = levels(c, spec, m.levels + m.h.n_bids, kMaxMsgLevels - m.h.n_bids, m.h.n_asks); st != ParseStatus::Ok) return st;
            got_a = true;
          } else if (key == "u") {
            if (!c.integer(u)) return ParseStatus::Malformed;
          } else if (!c.skip_value()) {
            return ParseStatus::Malformed;
          }
        } while (c.eat(','));
        if (!c.eat('}') || !got_a) return ParseStatus::Malformed;
      } else {
        if (!c.eat('[')) return ParseStatus::Malformed;
        do {
          if (!c.eat('{')) return ParseStatus::Malformed;
          std::int64_t t_ms = 0, px = -1, qty = -1;
          std::uint8_t flags = 0;
          bool have_side = false;
          do {
            if (!c.str(key) || !c.eat(':')) return ParseStatus::Malformed;
            if (key == "T") {
              if (!c.integer(t_ms)) return ParseStatus::Malformed;
            } else if (key == "S") {
              std::string_view side;
              if (!c.str(side)) return ParseStatus::Malformed;
              if (side == "Sell") flags |= kFlagAggressorSell;
              else if (side != "Buy") return ParseStatus::Malformed;
              have_side = true;
            } else if (key == "v") {
              if (!c.eat('"') || !decimal_until(c, '"', spec.qty_scale, qty)) return ParseStatus::Malformed;
            } else if (key == "p") {
              if (!c.eat('"') || !decimal_until(c, '"', spec.px_scale, px)) return ParseStatus::Malformed;
            } else if (key == "RPI") {
              if (!c.eof() && *c.p == 't') flags |= kFlagRpi;
              if (!c.skip_value()) return ParseStatus::Malformed;
            } else if (!c.skip_value()) {
              return ParseStatus::Malformed;
            }
          } while (c.eat(','));
          if (!c.eat('}') || !have_side || t_ms == 0 || t_ms > kMaxTimestampMs || px < 0 || qty < 0) return ParseStatus::Malformed;
          if (px > std::numeric_limits<Ticks>::max() || qty > std::numeric_limits<std::uint32_t>::max()) return ParseStatus::Overflow;
          m.h = {t_ms * kMilli, recv_ns, 0, 1, 0, MsgType::Trade, static_cast<InstrId>(instr), flags, 0};
          m.levels[0] = {static_cast<Ticks>(px), static_cast<std::uint32_t>(qty)};
          sink(static_cast<const MdMsg&>(m));
        } while (c.eat(','));
        if (!c.eat(']')) return ParseStatus::Malformed;
      }
    } else if (!c.skip_value()) {
      return ParseStatus::Malformed;
    }
  } while (c.eat(','));
  if (!c.eat('}')) return ParseStatus::Malformed;
  if (topic.empty()) return ParseStatus::Ignored;  // subscription acks, pongs
  if (!have_data || ts == 0 || ts > kMaxTimestampMs || cts > kMaxTimestampMs) return ParseStatus::Malformed;
  if (is_trade) return ParseStatus::Ok;

  m.h.exch_ns = (cts ? cts : ts) * kMilli;
  m.h.pub_ns = recv_ns ? recv_ns : ts * kMilli;
  m.h.seq = static_cast<std::uint64_t>(u);
  m.h.instr = static_cast<InstrId>(instr);
  m.h.flags = m.h.reserved = 0;
  if (type == "delta") m.h.type = MsgType::Delta;
  else if (type == "snapshot") m.h.type = MsgType::Snapshot;
  else return ParseStatus::Malformed;
  sink(static_cast<const MdMsg&>(m));
  return ParseStatus::Ok;
}

// Reference implementation (book messages only). Input must have SIMDJSON_PADDING readable bytes.
inline ParseStatus parse_bybit_simdjson(simdjson::ondemand::parser& parser, std::string_view json,
                                        std::size_t capacity, const InstrumentSpec& spec, MdMsg& m) {
  using namespace detail;
  simdjson::ondemand::document doc;
  if (parser.iterate(json.data(), json.size(), capacity).get(doc)) return ParseStatus::Malformed;
  std::string_view type;
  std::int64_t ts = 0, cts = 0;
  std::uint64_t u = 0;
  if (doc["type"].get_string().get(type) || doc["ts"].get_int64().get(ts)) return ParseStatus::Malformed;
  simdjson::ondemand::object data;
  if (doc["data"].get_object().get(data)) return ParseStatus::Malformed;
  auto side = [&](const char* k, std::size_t off, std::uint16_t& n) {
    n = 0;
    simdjson::ondemand::array arr;
    if (data[k].get_array().get(arr)) return false;
    for (auto lvl : arr) {
      std::int64_t v[2];
      int i = 0;
      simdjson::ondemand::array pair;
      if (lvl.get_array().get(pair)) return false;
      for (auto x : pair) {
        std::string_view s;
        if (i > 1 || x.get_string().get(s)) return false;
        Cursor c{s.data(), s.data() + s.size() + 1};
        if (!decimal_until(c, '"', i == 0 ? spec.px_scale : spec.qty_scale, v[i])) {
          std::string tmp(s);
          tmp += '"';
          Cursor c2{tmp.data(), tmp.data() + tmp.size()};
          if (!decimal_until(c2, '"', i == 0 ? spec.px_scale : spec.qty_scale, v[i])) return false;
        }
        ++i;
      }
      if (off + n >= kMaxMsgLevels) return false;
      m.levels[off + n++] = {static_cast<Ticks>(v[0]), static_cast<std::uint32_t>(v[1])};
    }
    return true;
  };
  if (!side("b", 0, m.h.n_bids) || !side("a", m.h.n_bids, m.h.n_asks)) return ParseStatus::Malformed;
  if (data["u"].get_uint64().get(u)) return ParseStatus::Malformed;
  if (doc["cts"].get_int64().get(cts)) cts = ts;
  m.h.exch_ns = cts * kMilli;
  m.h.pub_ns = ts * kMilli;
  m.h.seq = u;
  m.h.type = type == "delta" ? MsgType::Delta : MsgType::Snapshot;
  m.h.instr = 0;
  m.h.flags = m.h.reserved = 0;
  return ParseStatus::Ok;
}

}  // namespace hft

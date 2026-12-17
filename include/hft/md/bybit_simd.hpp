// Speculative SIMD decoder for order book messages.
//
// Venue messages are machine-generated: for a given symbol and topic every byte except the numbers is
// constant. The decoder compares those constant runs 32 bytes at a time and converts each number
// without per-character branches. ANY deviation (reordered key, long number, near the end of the
// buffer, trade or control message) abandons the attempt and re-parses from the start with
// parse_bybit_fast, so acceptance and results are exactly those of the strict scanner. The
// differential tests rely on that equivalence.
#pragma once
#include <immintrin.h>

#include <span>
#include <vector>

#include "hft/md/bybit_parser.hpp"

namespace hft {

class BybitDecoder {
 public:
  // book_topic e.g. "orderbook.200." ; specs are indexed by InstrId.
  BybitDecoder(std::span<const InstrumentSpec> specs, const std::string& book_topic) : specs_(specs.begin(), specs.end()) {
    for (const auto& s : specs_) {
      Templates t;
      t.ok = t.head.set("{\"topic\":\"" + book_topic + s.symbol + "\",\"type\":\"delta\",\"ts\":") &&
             t.mid.set(",\"data\":{\"s\":\"" + s.symbol + "\",\"b\":[") && s.px_scale.decimals <= 10 && s.qty_scale.decimals <= 10;
      t_.push_back(t);
    }
  }

  template <class Sink>
  ParseStatus decode(std::string_view json, Nanos recv_ns, MdMsg& m, Sink&& sink) {
    const int instr = speculate(json, recv_ns, m);
    if (instr >= 0) {
      ++speculative_hits_;
      sink(static_cast<const MdMsg&>(m));
      return ParseStatus::Ok;
    }
    ++fallbacks_;
    return parse_bybit_fast(json, specs_.data(), [this](std::string_view s) { return find(s); }, recv_ns, m, sink);
  }

  std::uint64_t speculative_hits() const { return speculative_hits_; }
  std::uint64_t fallbacks() const { return fallbacks_; }

 private:
  struct Pattern {
    alignas(32) char text[64] = {};
    alignas(32) unsigned char mask[64] = {};
    std::size_t len = 0;
    bool set(const std::string& s) {
      if (s.size() > 64) return false;
      len = s.size();
      for (std::size_t i = 0; i < len; ++i) { text[i] = s[i]; mask[i] = 0xFF; }
      return true;
    }
    // Requires 64 readable bytes at p.
    bool match(const char* p) const {
      const __m256i a = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)), _mm256_load_si256(reinterpret_cast<const __m256i*>(text)));
      const __m256i b = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32)), _mm256_load_si256(reinterpret_cast<const __m256i*>(text + 32)));
      const __m256i d = _mm256_or_si256(_mm256_and_si256(a, _mm256_load_si256(reinterpret_cast<const __m256i*>(mask))),
                                        _mm256_and_si256(b, _mm256_load_si256(reinterpret_cast<const __m256i*>(mask + 32))));
      return _mm256_testz_si256(d, d) != 0;
    }
  };
  struct Templates { Pattern head, mid; bool ok = false; };

  static constexpr std::int64_t kPow10[11] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000, 10000000000};

  // Last `n` of 16 bytes set.
  static __m128i tail_mask(std::size_t n) {
    alignas(32) static constexpr unsigned char w[32] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
      255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(w + n));
  }
  // Moves every byte n positions towards the end; n <= 16.
  static __m128i shift_right_bytes(__m128i x, std::size_t n) {
    alignas(32) static constexpr signed char idx[32] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    return _mm_shuffle_epi8(x, _mm_loadu_si128(reinterpret_cast<const __m128i*>(idx + 16 - n)));
  }
  // 16 right-aligned ASCII digits (already masked, '0' subtracted) to an integer.
  static std::int64_t convert(__m128i d) {
    const __m128i t1 = _mm_maddubs_epi16(d, _mm_set1_epi16(0x010A));
    const __m128i t2 = _mm_madd_epi16(t1, _mm_set1_epi32(0x00010064));
    const __m128i t3 = _mm_madd_epi16(_mm_packus_epi32(t2, t2), _mm_set1_epi32(0x00012710));
    const auto v = static_cast<std::uint64_t>(_mm_cvtsi128_si64(t3));
    return static_cast<std::int64_t>((v & 0xFFFFFFFFu) * 100000000u + (v >> 32));
  }
  static bool all_digits(__m128i minus_zero) {  // every byte in [0, 9]
    return _mm_movemask_epi8(_mm_cmpeq_epi8(_mm_min_epu8(minus_zero, _mm_set1_epi8(9)), minus_zero)) == 0xFFFF;
  }

  // Token [end-len, end) with 1 <= len <= 16. Requires 16 readable bytes before `end`.
  static bool number(const char* end, std::size_t len, const DecimalScale& sc, std::int64_t& out) {
    if (len - 1 > 15) return false;
    const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(end - 16));
    __m128i x = raw;
    std::size_t digits = len;
    int frac = 0;
    const unsigned dots = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(raw, _mm_set1_epi8('.')))) & (0xFFFFu << (16 - len)) & 0xFFFFu;
    if (dots) {
      if (dots & (dots - 1)) return false;
      const int pos = __builtin_ctz(dots);
      frac = 15 - pos;
      x = _mm_blendv_epi8(_mm_slli_si128(raw, 1), raw, tail_mask(static_cast<std::size_t>(frac)));
      --digits;
      if (digits == 0) return false;
    }
    if (frac > sc.decimals) {  // e.g. "44689.30" on a 0.1 tick: drop the surplus digits, which must be zeros
      const auto extra = static_cast<std::size_t>(frac - sc.decimals);
      const __m128i surplus = _mm_and_si128(_mm_xor_si128(x, _mm_set1_epi8('0')), tail_mask(extra));
      if (extra >= digits || !_mm_testz_si128(surplus, surplus)) return false;
      x = shift_right_bytes(x, extra);
      digits -= extra;
      frac = sc.decimals;
    }
    const __m128i d = _mm_and_si128(_mm_sub_epi8(x, _mm_set1_epi8('0')), tail_mask(digits));
    if (!all_digits(d)) return false;
    std::int64_t v = convert(d);
    if (digits > 15 && sc.decimals > frac) return false;
    v *= kPow10[sc.decimals - frac];
    if (sc.unit != 1) {
      if (v % sc.unit != 0) return false;
      v /= sc.unit;
    }
    out = v;
    return true;
  }

  static bool timestamp_ms(const char* p, std::int64_t& out) {  // exactly 13 digits at p
    const __m128i d = _mm_and_si128(_mm_sub_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p - 3)), _mm_set1_epi8('0')), tail_mask(13));
    if (!all_digits(d)) return false;
    out = convert(d);
    return true;
  }

  // `["px","qty"],["px","qty"]]` starting after the opening bracket of the list.
  static bool levels(const char*& p, const char* limit, const InstrumentSpec& s, Level* dst, std::size_t cap, std::uint16_t& n) {
    n = 0;
    if (*p == ']') { ++p; return true; }
    const __m256i quote = _mm256_set1_epi8('"');
    while (true) {
      if (p > limit || n >= cap) return false;
      auto q = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)), quote)));
      if (_mm_popcnt_u32(q) < 4) return false;
      const unsigned q1 = _tzcnt_u32(q); q = _blsr_u32(q);
      const unsigned q2 = _tzcnt_u32(q); q = _blsr_u32(q);
      const unsigned q3 = _tzcnt_u32(q); q = _blsr_u32(q);
      const unsigned q4 = _tzcnt_u32(q);
      if (q1 != 1 || p[0] != '[' || q3 != q2 + 2 || p[q2 + 1] != ',' || p[q4 + 1] != ']') return false;
      std::int64_t px, qty;
      if (!number(p + q2, q2 - 2, s.px_scale, px) || !number(p + q4, q4 - q3 - 1, s.qty_scale, qty)) return false;
      if (px > std::numeric_limits<Ticks>::max() || qty > std::numeric_limits<std::uint32_t>::max()) return false;
      dst[n++] = {static_cast<Ticks>(px), static_cast<std::uint32_t>(qty)};
      p += q4 + 2;
      const char c = *p++;
      if (c == ']') return true;
      if (c != ',') return false;
    }
  }

  int speculate(std::string_view json, Nanos recv_ns, MdMsg& m) const {
    while (!json.empty() && (json.back() == '\r' || json.back() == '\n')) json.remove_suffix(1);  // archive files use CRLF
    if (json.size() < 160) return -1;  // the head template reads 64 bytes, the timestamp 16 more
    const char* p = json.data();
    const char* const end = p + json.size();
    const char* const limit = end - 36;  // a level reads 32 bytes and peeks at most 2 past its own end
    int instr = -1;
    for (std::size_t i = 0; i < t_.size(); ++i) if (t_[i].ok && t_[i].head.match(p)) { instr = static_cast<int>(i); break; }
    if (instr < 0) return -1;
    const Templates& t = t_[static_cast<std::size_t>(instr)];
    const InstrumentSpec& s = specs_[static_cast<std::size_t>(instr)];
    std::int64_t ts, cts;
    p += t.head.len;
    if (!timestamp_ms(p, ts)) return -1;
    p += 13;
    if (end - p < 64 || !t.mid.match(p)) return -1;
    p += t.mid.len;
    std::uint16_t nb, na;
    if (!levels(p, limit, s, m.levels, kMaxMsgLevels, nb)) return -1;
    if (p > limit || std::memcmp(p, ",\"a\":[", 6) != 0) return -1;
    p += 6;
    if (!levels(p, limit, s, m.levels + nb, kMaxMsgLevels - nb, na)) return -1;
    // Tail: ,"u":N,"seq":N},"cts":T}   (at least 13+1 bytes follow the last number)
    if (end - p < 6 || std::memcmp(p, ",\"u\":", 5) != 0) return -1;
    detail::Cursor c{p + 5, end};
    std::int64_t u, seq;
    if (!c.integer(u) || end - c.p < 7 || std::memcmp(c.p, ",\"seq\":", 7) != 0) return -1;
    c.p += 7;
    if (!c.integer(seq) || end - c.p != 22 || std::memcmp(c.p, "},\"cts\":", 8) != 0 || end[-1] != '}') return -1;
    if (!timestamp_ms(c.p + 8, cts) || ts == 0 || cts == 0 || ts > kMaxTimestampMs || cts > kMaxTimestampMs) return -1;
    m.h = {cts * kMilli, recv_ns ? recv_ns : ts * kMilli, static_cast<std::uint64_t>(u), nb, na, MsgType::Delta, static_cast<InstrId>(instr), 0, 0};
    return instr;
  }

  int find(std::string_view sym) const {
    for (std::size_t i = 0; i < specs_.size(); ++i) if (specs_[i].symbol == sym) return static_cast<int>(i);
    return -1;
  }

  std::vector<InstrumentSpec> specs_;
  std::vector<Templates> t_;
  std::uint64_t speculative_hits_ = 0, fallbacks_ = 0;
};

}  // namespace hft

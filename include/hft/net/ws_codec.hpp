// RFC 6455 framing, independent of any socket so that it can be tested byte by byte.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>

namespace hft::net {

enum class WsOp : std::uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

inline constexpr std::size_t kWsMaxHeader = 14;

// XORs n bytes from src into dst with the 4-byte mask (as laid out in memory). In-place is fine.
inline void ws_mask_copy(char* dst, const char* src, std::size_t n, std::uint32_t mask) {
  const std::uint64_t m64 = (std::uint64_t{mask} << 32) | mask;
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    std::uint64_t v;
    std::memcpy(&v, src + i, 8);
    v ^= m64;
    std::memcpy(dst + i, &v, 8);
  }
  for (; i < n; ++i) dst[i] = static_cast<char>(src[i] ^ static_cast<char>(mask >> (8 * (i & 3))));
}

// Writes one complete masked client frame. `out` needs kWsMaxHeader + payload.size() bytes.
// Returns the frame size.
inline std::size_t ws_encode_client_frame(char* out, WsOp op, bool fin, std::string_view payload, std::uint32_t mask) {
  auto* o = reinterpret_cast<unsigned char*>(out);
  const std::uint64_t n = payload.size();
  std::size_t h = 2;
  o[0] = static_cast<unsigned char>((fin ? 0x80 : 0) | static_cast<unsigned char>(op));
  if (n < 126) {
    o[1] = static_cast<unsigned char>(0x80 | n);
  } else if (n <= 0xffff) {
    o[1] = 0x80 | 126;
    o[2] = static_cast<unsigned char>(n >> 8);
    o[3] = static_cast<unsigned char>(n);
    h = 4;
  } else {
    o[1] = 0x80 | 127;
    for (int i = 0; i < 8; ++i) o[2 + i] = static_cast<unsigned char>(n >> (56 - 8 * i));
    h = 10;
  }
  std::memcpy(out + h, &mask, 4);
  h += 4;
  ws_mask_copy(out + h, payload.data(), payload.size(), mask);
  return h + payload.size();
}

// Incremental decoder for server-to-client traffic. Bytes go into writable()/commit(); next()
// returns events. Unfragmented payloads are views into the receive buffer (no copy, no allocation)
// and stay valid until the following writable() call. kPadding readable bytes follow every payload,
// so JSON parsers that over-read can work in place.
//
// UTF-8 validity of text frames is not checked: every consumer here parses strict ASCII JSON and
// rejects anything else itself.
class WsDecoder {
 public:
  static constexpr std::size_t kPadding = 64;
  static constexpr std::size_t kMinRead = 16 * 1024;  // one TLS record

  enum class Event : std::uint8_t { NeedMore, Text, Binary, Ping, Pong, Close, ProtocolError, TooBig };

  explicit WsDecoder(std::size_t max_message)
      : max_message_(max_message),
        cap_(max_message + kWsMaxHeader + 2 * kMinRead),
        buf_(new char[cap_ + kPadding]),       // left uninitialised: untouched pages cost nothing
        frag_(new char[max_message + kPadding]) {}

  void reset() { rd_ = wr_ = frag_len_ = 0; in_fragment_ = failed_ = false; }

  std::span<char> writable() {
    if (rd_ == wr_) rd_ = wr_ = 0;
    else if (cap_ - wr_ < kMinRead) {
      std::memmove(buf_.get(), buf_.get() + rd_, wr_ - rd_);
      wr_ -= rd_;
      rd_ = 0;
    }
    return {buf_.get() + wr_, cap_ - wr_};
  }
  void commit(std::size_t n) { wr_ += n; }
  std::size_t buffered() const { return wr_ - rd_; }

  Event next(std::string_view& payload) {
    if (failed_) return Event::ProtocolError;
    while (true) {
      const std::size_t avail = wr_ - rd_;
      if (avail < 2) return Event::NeedMore;
      const auto* p = reinterpret_cast<const unsigned char*>(buf_.get() + rd_);
      const bool fin = p[0] & 0x80;
      const auto op = static_cast<WsOp>(p[0] & 0x0f);
      // RSV bits need a negotiated extension and servers must not mask: either is a broken peer.
      if ((p[0] & 0x70) || (p[1] & 0x80)) return fail(Event::ProtocolError);
      std::uint64_t len = p[1] & 0x7f;
      std::size_t h = 2;
      if (len == 126) {
        if (avail < 4) return Event::NeedMore;
        len = (std::uint64_t{p[2]} << 8) | p[3];
        if (len < 126) return fail(Event::ProtocolError);
        h = 4;
      } else if (len == 127) {
        if (avail < 10) return Event::NeedMore;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | p[2 + i];
        if (len <= 0xffff || (len >> 63)) return fail(Event::ProtocolError);
        h = 10;
      }
      const bool control = static_cast<std::uint8_t>(op) >= 8;
      if (control) {
        if (!fin || len > 125 || op > WsOp::Pong) return fail(Event::ProtocolError);
      } else {
        if (op > WsOp::Binary || (op == WsOp::Continuation) != in_fragment_) return fail(Event::ProtocolError);
        if (len > max_message_ || (in_fragment_ && len > max_message_ - frag_len_)) return fail(Event::TooBig);
      }
      if (avail - h < len) return Event::NeedMore;
      const char* body = buf_.get() + rd_ + h;
      const auto n = static_cast<std::size_t>(len);
      rd_ += h + n;
      if (control) {
        payload = {body, n};
        return op == WsOp::Close ? Event::Close : op == WsOp::Ping ? Event::Ping : Event::Pong;
      }
      if (op != WsOp::Continuation) {
        message_op_ = op;
        if (fin) {
          payload = {body, n};
          return op == WsOp::Text ? Event::Text : Event::Binary;
        }
        in_fragment_ = true;
        frag_len_ = 0;
      }
      std::memcpy(frag_.get() + frag_len_, body, n);
      frag_len_ += n;
      if (fin) {
        in_fragment_ = false;
        payload = {frag_.get(), frag_len_};
        return message_op_ == WsOp::Text ? Event::Text : Event::Binary;
      }
    }
  }

 private:
  Event fail(Event e) { failed_ = true; return e; }

  const std::size_t max_message_;
  const std::size_t cap_;
  std::unique_ptr<char[]> buf_, frag_;
  std::size_t rd_ = 0, wr_ = 0, frag_len_ = 0;
  WsOp message_op_ = WsOp::Text;
  bool in_fragment_ = false;
  bool failed_ = false;
};

}  // namespace hft::net

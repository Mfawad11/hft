// WebSocket client: connect, poll for messages, send. Single threaded; see BybitOrderGateway for how
// one writer and one reader thread share a connection under a lock.
//
// After connect() the receive and send paths do not allocate.
#pragma once
#include <algorithm>
#include <array>
#include <memory>
#include <string>

#include "hft/net/crypto.hpp"
#include "hft/net/stream.hpp"
#include "hft/net/ws_codec.hpp"

namespace hft::net {

namespace detail {
inline bool iequals(std::string_view a, std::string_view b) {
  return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
    auto low = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    return low(x) == low(y);
  });
}
inline std::string_view trim_ws(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}
// Value of a header in a raw "Name: value\r\n" block, empty if absent.
inline std::string_view header_value(std::string_view block, std::string_view name) {
  while (!block.empty()) {
    const auto eol = block.find("\r\n");
    const std::string_view line = block.substr(0, eol);
    if (const auto colon = line.find(':'); colon != std::string_view::npos && iequals(line.substr(0, colon), name))
      return trim_ws(line.substr(colon + 1));
    if (eol == std::string_view::npos) break;
    block.remove_prefix(eol + 2);
  }
  return {};
}
}  // namespace detail

struct WsOptions {
  int connect_timeout_ms = 5000;
  int write_timeout_ms = 200;
  std::size_t max_message = 1 << 20;  // a 1024-print trade message is about 200 KB
  std::size_t max_send = 64 * 1024;
  std::string user_agent = "hft-client/1.0";
  std::string ca_file;  // empty: system trust store
};

struct WsMessage {
  std::string_view payload;  // valid until the next poll()
  bool binary = false;
  Nanos recv_ns = 0;  // wall clock right after the read that completed the message
};

enum class WsPoll : std::uint8_t { Message, Timeout, Closed };

class WsClient {
 public:
  explicit WsClient(WsOptions o = {})
      : opt_(std::move(o)), dec_(opt_.max_message), tx_(new char[kWsMaxHeader + opt_.max_send]) {}

  void connect(const std::string& url) {
    const Url u = Url::parse(url);
    close_code_ = 0;
    error_.clear();
    dec_.reset();
    Stream s = Stream::connect(u, opt_.connect_timeout_ms, opt_.ca_file);
    unsigned char nonce[16];
    random_bytes(nonce, sizeof nonce);
    const std::string key = base64(nonce, sizeof nonce);
    const std::string req = "GET " + u.target + " HTTP/1.1\r\nHost: " + u.authority() +
                            "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                            "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: " + opt_.user_agent + "\r\n\r\n";
    const Nanos deadline = mono_now() + opt_.connect_timeout_ms * kMilli;
    if (!s.write_all(req.data(), req.size(), opt_.connect_timeout_ms)) throw NetError("handshake " + s.error());
    std::string resp;
    std::size_t end;
    while ((end = resp.find("\r\n\r\n")) == std::string::npos) {
      if (resp.size() > 16 * 1024) throw NetError("WebSocket handshake response too large");
      char chunk[4096];
      std::size_t n;
      const Io io = s.read_some(chunk, sizeof chunk, n);
      if (io == Io::Closed) throw NetError("connection closed during WebSocket handshake: " + s.error());
      if (io == Io::WouldBlock) {
        const int left = static_cast<int>((deadline - mono_now()) / kMilli);
        if (left <= 0 || !s.wait_readable(left)) throw NetError("WebSocket handshake timed out");
        continue;
      }
      resp.append(chunk, n);
    }
    check_upgrade(std::string_view(resp).substr(0, end + 2), key);
    // Frames may follow the header in the same read.
    const std::string_view rest = std::string_view(resp).substr(end + 4);
    if (!rest.empty()) {
      const auto w = dec_.writable();
      std::memcpy(w.data(), rest.data(), rest.size());  // at most one 4 KB chunk, always fits
      dec_.commit(rest.size());
    }
    last_rx_ns_ = wall_now();
    last_rx_mono_ = mono_now();
    refill_masks();
    stream_ = std::move(s);
  }

  // Returns the next data message, waiting up to timeout_ms (0 = do not wait). Answers pings and
  // completes the close handshake internally. Once Timeout is returned with timeout 0, nothing
  // is buffered, so the caller may sleep in poll(2) on fd().
  WsPoll poll(WsMessage& out, int timeout_ms) {
    const Nanos deadline = timeout_ms > 0 ? mono_now() + timeout_ms * kMilli : 0;
    while (stream_.is_open()) {
      std::string_view payload;
      switch (const auto ev = dec_.next(payload)) {
        case WsDecoder::Event::Text:
        case WsDecoder::Event::Binary:
          out = {payload, ev == WsDecoder::Event::Binary, last_rx_ns_};
          return WsPoll::Message;
        case WsDecoder::Event::Ping:
          if (!send(WsOp::Pong, payload)) return closed("pong failed: " + stream_.error());
          continue;
        case WsDecoder::Event::Pong: continue;
        case WsDecoder::Event::Close: {
          close_code_ = payload.size() >= 2 ? static_cast<std::uint16_t>((static_cast<unsigned char>(payload[0]) << 8) | static_cast<unsigned char>(payload[1])) : std::uint16_t{1005};
          std::string why = "server closed the WebSocket, code " + std::to_string(close_code_);
          if (payload.size() > 2) why += ": " + std::string(payload.substr(2));
          if (!closing_) send(WsOp::Close, payload.substr(0, std::min<std::size_t>(payload.size(), 2)));
          return closed(std::move(why));
        }
        case WsDecoder::Event::ProtocolError:
        case WsDecoder::Event::TooBig: {
          const bool big = ev == WsDecoder::Event::TooBig;
          send_close(big ? 1009 : 1002);
          return closed(big ? "message exceeds the size limit" : "WebSocket protocol violation by the server");
        }
        case WsDecoder::Event::NeedMore: break;
      }
      const auto w = dec_.writable();
      std::size_t n;
      const Io io = stream_.read_some(w.data(), w.size(), n);
      if (io == Io::Ok) {
        last_rx_ns_ = wall_now();  // first thing after the read
        last_rx_mono_ = mono_now();
        dec_.commit(n);
        continue;
      }
      if (io == Io::Closed) return closed(stream_.error());
      if (timeout_ms <= 0) return WsPoll::Timeout;
      const Nanos left = deadline - mono_now();
      if (left <= 0 || !stream_.wait_readable(static_cast<int>((left + kMilli - 1) / kMilli))) return WsPoll::Timeout;
    }
    return WsPoll::Closed;
  }

  // false: the message was not (completely) written and the connection is closed, so the peer cannot
  // have received it. true: handed to the kernel, nothing more.
  bool send_text(std::string_view payload) { return send(WsOp::Text, payload); }
  bool ping() { return send(WsOp::Ping, {}); }

  // Close handshake: sends Close and waits briefly for the server's answer.
  void close(std::uint16_t code = 1000, int timeout_ms = 500) {
    if (!stream_.is_open()) return;
    closing_ = true;
    if (send_close(code)) {
      WsMessage m;
      const Nanos deadline = mono_now() + timeout_ms * kMilli;
      while (stream_.is_open() && mono_now() < deadline)
        if (poll(m, static_cast<int>((deadline - mono_now()) / kMilli)) != WsPoll::Message) break;
    }
    closing_ = false;
    stream_.close();
  }
  // Immediate teardown without a handshake.
  void abort() { stream_.close(); }

  bool is_open() const { return stream_.is_open(); }
  int fd() const { return stream_.fd(); }
  Nanos last_rx_mono() const { return last_rx_mono_; }  // any received byte counts as a sign of life
  std::uint16_t close_code() const { return close_code_; }
  const std::string& error() const { return error_; }
  std::string tls_version() const { return stream_.tls_version(); }

 private:
  static void check_upgrade(std::string_view head, const std::string& key) {
    const auto eol = head.find("\r\n");
    const std::string_view status = head.substr(0, eol);
    if (!status.starts_with("HTTP/1.1 101")) throw NetError("WebSocket upgrade refused: " + std::string(status.substr(0, 120)));
    const std::string_view block = head.substr(eol + 2);
    if (!detail::iequals(detail::header_value(block, "Upgrade"), "websocket")) throw NetError("bad Upgrade header");
    if (detail::header_value(block, "Sec-WebSocket-Accept") != ws_accept_key(key)) throw NetError("bad Sec-WebSocket-Accept");
    if (!detail::header_value(block, "Sec-WebSocket-Extensions").empty()) throw NetError("server selected an extension we did not offer");
  }
  WsPoll closed(std::string why) {
    error_ = std::move(why);
    stream_.close();
    return WsPoll::Closed;
  }
  bool send_close(std::uint16_t code) {
    const char body[2] = {static_cast<char>(code >> 8), static_cast<char>(code)};
    return send(WsOp::Close, {body, 2});
  }
  bool send(WsOp op, std::string_view payload) {
    if (!stream_.is_open() || payload.size() > opt_.max_send) return false;
    if (mask_pos_ == masks_.size()) refill_masks();
    const std::size_t n = ws_encode_client_frame(tx_.get(), op, true, payload, masks_[mask_pos_++]);
    if (stream_.write_all(tx_.get(), n, opt_.write_timeout_ms)) return true;
    error_ = stream_.error();
    return false;
  }
  // The RFC wants unpredictable masks. Drawing them in batches keeps the generator off the send path.
  void refill_masks() {
    random_bytes(masks_.data(), sizeof masks_);
    mask_pos_ = 0;
  }

  WsOptions opt_;
  Stream stream_;
  WsDecoder dec_;
  std::unique_ptr<char[]> tx_;
  std::array<std::uint32_t, 256> masks_{};
  std::size_t mask_pos_ = masks_.size();
  Nanos last_rx_ns_ = 0, last_rx_mono_ = 0;
  std::uint16_t close_code_ = 0;
  bool closing_ = false;
  std::string error_;
};

}  // namespace hft::net

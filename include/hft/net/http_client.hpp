// Minimal HTTP/1.1 client over Stream with keep-alive. Used for REST calls that are never on the
// latency path: clock sync, instrument metadata, reconciliation, cancel-all.
#pragma once
#include <charconv>
#include <string>
#include <vector>

#include "hft/net/ws_client.hpp"

namespace hft::net {

struct HttpResponse {
  int status = 0;
  std::string headers;  // raw "Name: value\r\n" block
  std::string body;
  std::string_view header(std::string_view name) const { return detail::header_value(headers, name); }
};

// Incremental response parser: feed() arbitrary chunks until done().
class HttpResponseParser {
 public:
  static constexpr std::size_t kMaxHeader = 64 * 1024;
  static constexpr std::size_t kMaxBody = 16 * 1024 * 1024;

  // Throws NetError on malformed or oversized input.
  void feed(std::string_view chunk) {
    in_.append(chunk);
    while (step()) {}
  }
  // Connection closed by the peer: completes a body that is delimited by end of stream.
  void finish() {
    if (state_ == State::UntilClose) state_ = State::Done;
    if (state_ != State::Done) throw NetError("connection closed in the middle of an HTTP response");
  }
  bool done() const { return state_ == State::Done; }
  bool started() const { return !in_.empty() || state_ != State::Header; }
  bool keep_alive() const { return keep_alive_; }
  HttpResponse take() { return std::move(r_); }

 private:
  enum class State : std::uint8_t { Header, Length, ChunkSize, ChunkData, ChunkEnd, Trailer, UntilClose, Done };

  bool step() {
    switch (state_) {
      case State::Header: {
        const auto end = in_.find("\r\n\r\n");
        if (end == std::string::npos) {
          if (in_.size() > kMaxHeader) throw NetError("HTTP header too large");
          return false;
        }
        parse_header(std::string_view(in_).substr(0, end + 2));
        in_.erase(0, end + 4);
        return true;
      }
      case State::Length: {
        const std::size_t n = std::min(need_, in_.size());
        take_body(n);
        need_ -= n;
        if (need_ == 0) state_ = State::Done;
        return false;
      }
      case State::ChunkSize: {
        const auto eol = in_.find("\r\n");
        if (eol == std::string::npos) {
          if (in_.size() > 1024) throw NetError("bad HTTP chunk header");
          return false;
        }
        std::size_t n = 0;
        const auto [p, ec] = std::from_chars(in_.data(), in_.data() + eol, n, 16);
        if (ec != std::errc{} || p == in_.data() || (p != in_.data() + eol && *p != ';' && *p != ' ')) throw NetError("bad HTTP chunk size");
        in_.erase(0, eol + 2);
        need_ = n;
        state_ = n == 0 ? State::Trailer : State::ChunkData;
        return true;
      }
      case State::ChunkData: {
        const std::size_t n = std::min(need_, in_.size());
        take_body(n);
        need_ -= n;
        if (need_ != 0) return false;
        state_ = State::ChunkEnd;
        return true;
      }
      case State::ChunkEnd:
        if (in_.size() < 2) return false;
        if (in_.compare(0, 2, "\r\n") != 0) throw NetError("bad HTTP chunk terminator");
        in_.erase(0, 2);
        state_ = State::ChunkSize;
        return true;
      case State::Trailer: {
        const auto eol = in_.find("\r\n");
        if (eol == std::string::npos) return false;
        in_.erase(0, eol + 2);
        if (eol == 0) { state_ = State::Done; return false; }
        return true;
      }
      case State::UntilClose: take_body(in_.size()); return false;
      case State::Done: return false;
    }
    return false;
  }
  void parse_header(std::string_view head) {
    const auto eol = head.find("\r\n");
    const std::string_view line = head.substr(0, eol);
    if (!line.starts_with("HTTP/1.") || line.size() < 12) throw NetError("bad HTTP status line");
    const auto [p, ec] = std::from_chars(line.data() + 9, line.data() + 12, r_.status);
    if (ec != std::errc{} || p != line.data() + 12 || r_.status < 200) throw NetError("unexpected HTTP status line");
    r_.headers = std::string(head.substr(eol + 2));
    keep_alive_ = line.starts_with("HTTP/1.1") && !detail::iequals(r_.header("Connection"), "close");
    if (r_.status == 204 || r_.status == 304) { state_ = State::Done; return; }
    if (const auto te = r_.header("Transfer-Encoding"); !te.empty()) {
      if (!detail::iequals(te, "chunked")) throw NetError("unsupported transfer encoding");
      state_ = State::ChunkSize;
      return;
    }
    if (const auto cl = r_.header("Content-Length"); !cl.empty()) {
      const auto [q, ec2] = std::from_chars(cl.data(), cl.data() + cl.size(), need_);
      if (ec2 != std::errc{} || q != cl.data() + cl.size() || need_ > kMaxBody) throw NetError("bad Content-Length");
      state_ = need_ == 0 ? State::Done : State::Length;
      return;
    }
    keep_alive_ = false;
    state_ = State::UntilClose;
  }
  void take_body(std::size_t n) {
    if (r_.body.size() + n > kMaxBody) throw NetError("HTTP body too large");
    r_.body.append(in_, 0, n);
    in_.erase(0, n);
  }

  State state_ = State::Header;
  std::string in_;
  std::size_t need_ = 0;
  bool keep_alive_ = true;
  HttpResponse r_;
};

class HttpClient {
 public:
  using Headers = std::vector<std::pair<std::string, std::string>>;

  // base e.g. "https://api.bybit.com"; plain http only for loopback.
  explicit HttpClient(const std::string& base, int timeout_ms = 5000, std::string user_agent = "hft-client/1.0", std::string ca_file = {})
      : url_(Url::parse(base)), timeout_ms_(timeout_ms), user_agent_(std::move(user_agent)), ca_file_(std::move(ca_file)) {}

  HttpResponse get(const std::string& target, const Headers& h = {}) { return request("GET", target, {}, h); }
  HttpResponse post(const std::string& target, const std::string& json, const Headers& h = {}) { return request("POST", target, json, h); }

  // Opens the connection ahead of time so that the next request measures only a round trip.
  void warm_up() { if (!stream_.is_open()) stream_ = Stream::connect(url_, timeout_ms_, ca_file_); }
  const Url& url() const { return url_; }

 private:
  // A kept-alive connection may have been closed by the server in the meantime. In that case, and
  // only if no response byte arrived, the request is repeated once on a fresh connection. Every POST
  // this code base sends (cancel-all) is idempotent, so the repeat is safe.
  HttpResponse request(const char* method, const std::string& target, const std::string& body, const Headers& headers) {
    for (const auto& [k, v] : headers)
      if (k.find_first_of("\r\n") != std::string::npos || v.find_first_of("\r\n") != std::string::npos) throw NetError("line break in HTTP header");
    if (target.empty() || target.front() != '/' || target.find_first_of(" \r\n") != std::string::npos) throw NetError("bad HTTP target");
    std::string req = std::string(method) + " " + target + " HTTP/1.1\r\nHost: " + url_.authority() + "\r\nUser-Agent: " + user_agent_ + "\r\nAccept: application/json\r\n";
    for (const auto& [k, v] : headers) req += k + ": " + v + "\r\n";
    if (!body.empty()) req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    req += "\r\n" + body;
    const bool reused = stream_.is_open();
    warm_up();
    bool no_response = false;
    try {
      return exchange(req, no_response);
    } catch (const NetError&) {
      stream_.close();
      if (!reused || !no_response) throw;
    }
    warm_up();
    return exchange(req, no_response);
  }
  HttpResponse exchange(const std::string& req, bool& no_response) {
    no_response = true;
    if (!stream_.write_all(req.data(), req.size(), timeout_ms_)) throw NetError("HTTP " + stream_.error());
    HttpResponseParser parser;
    const Nanos deadline = mono_now() + timeout_ms_ * kMilli;
    char buf[16 * 1024];
    while (!parser.done()) {
      std::size_t n;
      const Io io = stream_.read_some(buf, sizeof buf, n);
      if (io == Io::Ok) {
        no_response = false;
        parser.feed({buf, n});
      } else if (io == Io::Closed) {
        if (!parser.started()) throw NetError("HTTP connection closed: " + stream_.error());
        parser.finish();
      } else {
        const Nanos left = deadline - mono_now();
        if (left <= 0 || !stream_.wait_readable(static_cast<int>((left + kMilli - 1) / kMilli))) {
          no_response = false;  // a timeout is not a stale connection: do not repeat
          throw NetError("HTTP response timed out");
        }
      }
    }
    if (!parser.keep_alive()) stream_.close();
    return parser.take();
  }

  Url url_;
  int timeout_ms_;
  std::string user_agent_, ca_file_;
  Stream stream_;
};

}  // namespace hft::net

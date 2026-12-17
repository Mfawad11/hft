// Non-blocking TCP stream with optional TLS. One object per connection, used by one thread at a time.
//
// Security posture: TLS 1.2 or newer, certificate chain and host name always verified (there is no
// switch to turn that off), SNI set. Plain-text connections are refused unless the resolved address
// is loopback, which is what local tests use.
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "hft/core/clock.hpp"

namespace hft::net {

class NetError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct Url {
  bool tls = true;
  std::string host;
  std::uint16_t port = 443;
  std::string target = "/";

  static Url parse(std::string_view s) {
    for (const char c : s)
      if (static_cast<unsigned char>(c) <= ' ' || c == 0x7f) throw NetError("URL contains whitespace or control characters");
    Url u;
    const auto sep = s.find("://");
    if (sep == std::string_view::npos) throw NetError("URL without scheme: " + std::string(s));
    const std::string_view scheme = s.substr(0, sep);
    if (scheme == "wss" || scheme == "https") u.tls = true;
    else if (scheme == "ws" || scheme == "http") u.tls = false;
    else throw NetError("unsupported URL scheme: " + std::string(scheme));
    u.port = u.tls ? 443 : 80;
    s.remove_prefix(sep + 3);
    const auto slash = s.find('/');
    std::string_view authority = s.substr(0, slash);
    if (slash != std::string_view::npos) u.target = std::string(s.substr(slash));
    if (authority.find('@') != std::string_view::npos) throw NetError("credentials in URLs are not allowed");
    std::string_view port;
    if (!authority.empty() && authority.front() == '[') {  // IPv6 literal
      const auto close = authority.find(']');
      if (close == std::string_view::npos) throw NetError("bad IPv6 literal in URL");
      u.host = std::string(authority.substr(1, close - 1));
      const std::string_view rest = authority.substr(close + 1);
      if (!rest.empty() && rest.front() != ':') throw NetError("bad authority in URL");
      if (!rest.empty()) port = rest.substr(1);
    } else if (const auto colon = authority.rfind(':'); colon != std::string_view::npos) {
      u.host = std::string(authority.substr(0, colon));
      port = authority.substr(colon + 1);
      if (port.empty()) throw NetError("empty port in URL");
    } else {
      u.host = std::string(authority);
    }
    if (u.host.empty()) throw NetError("URL without host");
    if (!port.empty()) {
      unsigned v = 0;
      for (const char c : port) {
        if (c < '0' || c > '9' || (v = v * 10 + static_cast<unsigned>(c - '0')) > 65535) throw NetError("bad port in URL");
      }
      if (v == 0) throw NetError("bad port in URL");
      u.port = static_cast<std::uint16_t>(v);
    }
    return u;
  }
  // Value for the HTTP Host header.
  std::string authority() const {
    std::string h = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    if (port != (tls ? 443 : 80)) h += ":" + std::to_string(port);
    return h;
  }
};

namespace detail {

inline bool is_loopback(const sockaddr* a) {
  if (a->sa_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in*>(a)->sin_addr.s_addr) >> 24) == 127;
  if (a->sa_family == AF_INET6) return IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<const sockaddr_in6*>(a)->sin6_addr);
  return false;
}

inline std::string openssl_error(const char* what) {
  std::string s = what;
  char buf[256];
  while (const unsigned long e = ERR_get_error()) {
    ERR_error_string_n(e, buf, sizeof buf);
    s += std::string(": ") + buf;
  }
  return s;
}

// One verified-TLS client context per CA bundle, shared by all connections (loading the system
// bundle takes milliseconds, so it must not happen on every reconnect).
inline std::shared_ptr<SSL_CTX> client_context(const std::string& ca_file) {
  static std::mutex mu;
  static std::map<std::string, std::shared_ptr<SSL_CTX>> cache;
  const std::lock_guard lock(mu);
  if (const auto it = cache.find(ca_file); it != cache.end()) return it->second;
  std::shared_ptr<SSL_CTX> ctx(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
  if (!ctx) throw NetError(openssl_error("SSL_CTX_new"));
  SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
  SSL_CTX_set_options(ctx.get(), SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
  SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  SSL_CTX_set_read_ahead(ctx.get(), 1);  // one recv per burst instead of two per TLS record
  SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
  const int ok = ca_file.empty() ? SSL_CTX_set_default_verify_paths(ctx.get())
                                 : SSL_CTX_load_verify_locations(ctx.get(), ca_file.c_str(), nullptr);
  if (ok != 1) throw NetError(openssl_error("cannot load CA certificates"));
  cache.emplace(ca_file, ctx);
  return ctx;
}

// OpenSSL writes with write(2), which raises SIGPIPE when the peer is gone. Turn that into EPIPE
// unless the host program installed its own handler.
inline void ignore_sigpipe_once() {
  static std::once_flag once;
  std::call_once(once, [] {
    struct sigaction cur {};
    if (::sigaction(SIGPIPE, nullptr, &cur) == 0 && cur.sa_handler == SIG_DFL) ::signal(SIGPIPE, SIG_IGN);
  });
}

}  // namespace detail

enum class Io : std::uint8_t { Ok, WouldBlock, Closed };

class Stream {
 public:
  Stream() = default;
  Stream(const Stream&) = delete;
  Stream& operator=(const Stream&) = delete;
  Stream(Stream&& o) noexcept { *this = std::move(o); }
  Stream& operator=(Stream&& o) noexcept {
    if (this != &o) {
      close();
      fd_ = std::exchange(o.fd_, -1);
      ssl_ = std::exchange(o.ssl_, nullptr);
      error_ = std::move(o.error_);
    }
    return *this;
  }
  ~Stream() { close(); }

  // Blocks up to timeout_ms for TCP and TLS set-up (name resolution has its own resolver timeout).
  // `ca_file` replaces the system trust store; empty = system. Throws NetError.
  static Stream connect(const Url& url, int timeout_ms, const std::string& ca_file = {}) {
    detail::ignore_sigpipe_once();
    addrinfo hints{}, *list = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    const std::string port = std::to_string(url.port);
    if (const int rc = ::getaddrinfo(url.host.c_str(), port.c_str(), &hints, &list); rc != 0)
      throw NetError("cannot resolve " + url.host + ": " + ::gai_strerror(rc));
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(list, ::freeaddrinfo);
    const Nanos deadline = mono_now() + timeout_ms * kMilli;
    std::string why = "no addresses";
    for (const addrinfo* a = list; a; a = a->ai_next) {
      if (!url.tls && !detail::is_loopback(a->ai_addr)) {
        why = "plain-text connections are only allowed to loopback addresses";
        continue;
      }
      Stream s;
      if (!s.tcp_connect(a, deadline)) { why = s.error_; continue; }
      if (url.tls) s.tls_connect(url.host, deadline, ca_file);  // a TLS failure is final: never shop for a laxer peer
      return s;
    }
    throw NetError("cannot connect to " + url.host + ":" + port + ": " + why);
  }

  // Never blocks. WouldBlock means no complete TLS record is buffered either, so it is then safe to
  // sleep in poll(2) on fd().
  Io read_some(char* p, std::size_t cap, std::size_t& n) {
    n = 0;
    if (fd_ < 0) return Io::Closed;
    if (ssl_) {
      ERR_clear_error();
      const int r = SSL_read_ex(ssl_, p, cap, &n);
      if (r == 1) return Io::Ok;
      const int sys = errno;
      switch (SSL_get_error(ssl_, r)) {
        case SSL_ERROR_WANT_READ:
        case SSL_ERROR_WANT_WRITE:  // key update with a full send buffer: the next call resumes it
          return Io::WouldBlock;
        case SSL_ERROR_ZERO_RETURN: error_ = "peer closed the TLS session"; return Io::Closed;
        case SSL_ERROR_SYSCALL: error_ = std::string("read: ") + (sys ? std::strerror(sys) : "unexpected end of stream"); return Io::Closed;
        default: error_ = detail::openssl_error("TLS read"); return Io::Closed;
      }
    }
    while (true) {
      const ssize_t r = ::recv(fd_, p, cap, 0);
      if (r > 0) { n = static_cast<std::size_t>(r); return Io::Ok; }
      if (r == 0) { error_ = "peer closed the connection"; return Io::Closed; }
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return Io::WouldBlock;
      error_ = std::string("read: ") + std::strerror(errno);
      return Io::Closed;
    }
  }

  // True when every byte was handed to the kernel. On false the stream is closed: a partially
  // written record or frame can then never be completed, so the peer cannot act on it.
  bool write_all(const char* p, std::size_t n, int timeout_ms) {
    if (fd_ < 0) return false;
    Nanos deadline = 0;
    while (n > 0) {
      std::size_t done = 0;
      short want = POLLOUT;
      if (ssl_) {
        ERR_clear_error();
        const int r = SSL_write_ex(ssl_, p, n, &done);
        if (r != 1) {
          const int sys = errno;
          const int e = SSL_get_error(ssl_, r);
          done = 0;
          if (e == SSL_ERROR_WANT_READ) want = POLLIN;
          else if (e != SSL_ERROR_WANT_WRITE) {
            fail(e == SSL_ERROR_SYSCALL && sys ? std::string("write: ") + std::strerror(sys) : detail::openssl_error("TLS write"));
            return false;
          }
        }
      } else {
        const ssize_t r = ::send(fd_, p, n, MSG_NOSIGNAL);
        if (r > 0) done = static_cast<std::size_t>(r);
        else if (errno == EINTR) continue;
        else if (errno != EAGAIN && errno != EWOULDBLOCK) { fail(std::string("write: ") + std::strerror(errno)); return false; }
      }
      p += done;
      n -= done;
      if (n == 0) return true;
      if (done == 0) {
        const Nanos now = mono_now();
        if (deadline == 0) deadline = now + timeout_ms * kMilli;
        if (now >= deadline || !wait(want, deadline)) { fail("write timed out"); return false; }
      }
    }
    return true;
  }

  // Waits for the socket to become readable; call only after read_some() returned WouldBlock.
  bool wait_readable(int timeout_ms) const { return wait(POLLIN, mono_now() + timeout_ms * kMilli); }

  int fd() const { return fd_; }
  bool is_open() const { return fd_ >= 0; }
  const std::string& error() const { return error_; }
  std::string tls_version() const { return ssl_ ? SSL_get_version(ssl_) : "none"; }

  void close() {
    if (ssl_) {
      if (SSL_is_init_finished(ssl_)) { ERR_clear_error(); SSL_shutdown(ssl_); }  // best effort close_notify
      SSL_free(ssl_);
      ssl_ = nullptr;
    }
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
  }

 private:
  void fail(std::string why) {
    error_ = std::move(why);
    close();
  }
  bool wait(short events, Nanos deadline) const {
    while (true) {
      const Nanos left = deadline - mono_now();
      pollfd p{fd_, events, 0};
      const int r = ::poll(&p, 1, left <= 0 ? 0 : static_cast<int>((left + kMilli - 1) / kMilli));
      if (r > 0) return true;  // includes POLLHUP/POLLERR: the following read or write reports the cause
      if (r == 0 && left <= 0) return false;
      if (r < 0 && errno != EINTR) return false;
    }
  }
  bool tcp_connect(const addrinfo* a, Nanos deadline) {
    fd_ = ::socket(a->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, a->ai_protocol);
    if (fd_ < 0) { error_ = std::string("socket: ") + std::strerror(errno); return false; }
    const int one = 1;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    // Unacknowledged data for this long means the path is dead; the default is about 15 minutes.
    const unsigned user_timeout_ms = 10'000;
    ::setsockopt(fd_, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout_ms, sizeof user_timeout_ms);
    if (::connect(fd_, a->ai_addr, a->ai_addrlen) != 0) {
      if (errno != EINPROGRESS) { fail(std::string("connect: ") + std::strerror(errno)); return false; }
      if (!wait(POLLOUT, deadline)) { fail("connect timed out"); return false; }
      int err = 0;
      socklen_t len = sizeof err;
      if (::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &len) != 0 || err != 0) {
        fail(std::string("connect: ") + std::strerror(err ? err : errno));
        return false;
      }
    }
    return true;
  }
  void tls_connect(const std::string& host, Nanos deadline, const std::string& ca_file) {
    const auto ctx = detail::client_context(ca_file);
    ssl_ = SSL_new(ctx.get());  // holds its own reference to the context
    if (!ssl_) throw NetError(detail::openssl_error("SSL_new"));
    X509_VERIFY_PARAM* vp = SSL_get0_param(ssl_);
    X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    unsigned char ip[16];
    const bool literal = ::inet_pton(AF_INET, host.c_str(), ip) == 1 || ::inet_pton(AF_INET6, host.c_str(), ip) == 1;
    const bool ok = literal ? X509_VERIFY_PARAM_set1_ip_asc(vp, host.c_str()) == 1
                            : SSL_set1_host(ssl_, host.c_str()) == 1 && SSL_set_tlsext_host_name(ssl_, host.c_str()) == 1;
    if (!ok || SSL_set_fd(ssl_, fd_) != 1) throw NetError(detail::openssl_error("TLS set-up"));
    while (true) {
      ERR_clear_error();
      const int r = SSL_connect(ssl_);
      if (r == 1) return;
      const int sys = errno;
      const int e = SSL_get_error(ssl_, r);
      if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) {
        std::string why = detail::openssl_error("TLS handshake failed");
        if (const long v = SSL_get_verify_result(ssl_); v != X509_V_OK) why += std::string(": ") + X509_verify_cert_error_string(v);
        else if (e == SSL_ERROR_SYSCALL) why += std::string(": ") + (sys ? std::strerror(sys) : "connection closed");
        throw NetError(why);
      }
      if (!wait(e == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT, deadline)) throw NetError("TLS handshake timed out");
    }
  }

  int fd_ = -1;
  SSL* ssl_ = nullptr;
  std::string error_;
};

}  // namespace hft::net

// Thin wrappers over OpenSSL primitives plus a container for secrets that wipes itself.
#pragma once
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hft::net {

// Secret bytes: move-only, zeroed on destruction, no stream operator, so a secret cannot be copied
// or logged by accident.
class SecretString {
 public:
  SecretString() = default;
  explicit SecretString(std::string_view s) : buf_(s.begin(), s.end()) {}
  SecretString(const SecretString&) = delete;
  SecretString& operator=(const SecretString&) = delete;
  SecretString(SecretString&& o) noexcept : buf_(std::move(o.buf_)) { o.buf_.clear(); }
  SecretString& operator=(SecretString&& o) noexcept {
    if (this != &o) {
      wipe();
      buf_ = std::move(o.buf_);
      o.buf_.clear();
    }
    return *this;
  }
  ~SecretString() { wipe(); }
  std::string_view view() const { return {buf_.data(), buf_.size()}; }
  bool empty() const { return buf_.empty(); }

 private:
  void wipe() {
    if (!buf_.empty()) OPENSSL_cleanse(buf_.data(), buf_.size());
    buf_.clear();
  }
  std::vector<char> buf_;
};

// Lower-case hex HMAC-SHA256, the signature format of the venue.
inline std::array<char, 64> hmac_sha256_hex(std::string_view key, std::string_view msg) {
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned len = 0;
  if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
            reinterpret_cast<const unsigned char*>(msg.data()), msg.size(), md, &len) ||
      len != 32)
    throw std::runtime_error("HMAC-SHA256 failed");
  constexpr char kHex[] = "0123456789abcdef";
  std::array<char, 64> out;
  for (unsigned i = 0; i < 32; ++i) {
    out[2 * i] = kHex[md[i] >> 4];
    out[2 * i + 1] = kHex[md[i] & 15];
  }
  return out;
}

inline std::string base64(const unsigned char* p, std::size_t n) {
  std::string out(4 * ((n + 2) / 3) + 1, '\0');  // EVP_EncodeBlock appends a NUL
  out.resize(static_cast<std::size_t>(EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), p, static_cast<int>(n))));
  return out;
}

inline void random_bytes(void* p, std::size_t n) {
  if (RAND_bytes(static_cast<unsigned char*>(p), static_cast<int>(n)) != 1) throw std::runtime_error("RAND_bytes failed");
}

// Sec-WebSocket-Accept for a given Sec-WebSocket-Key (RFC 6455 section 4.2.2).
inline std::string ws_accept_key(std::string_view client_key) {
  const std::string in = std::string(client_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  unsigned char md[EVP_MAX_MD_SIZE];
  unsigned len = 0;
  if (EVP_Digest(in.data(), in.size(), md, &len, EVP_sha1(), nullptr) != 1) throw std::runtime_error("SHA1 failed");
  return base64(md, len);
}

}  // namespace hft::net

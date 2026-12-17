// API credentials and other private files.
//
// Sources, in order: an explicit file (mode 0600 or stricter, owned by us, not a symlink), otherwise
// HFT_BYBIT_API_KEY / HFT_BYBIT_API_SECRET. Prefer the file: an environment block stays readable
// under /proc/<pid>/environ for the life of the process even after unsetenv().
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

#include "hft/net/crypto.hpp"

namespace hft::net {

// Reads a file that only its owner may access. Throws with the exact reason otherwise. The checks run
// on the opened descriptor, so the file cannot be swapped between check and read.
inline SecretString read_private_file(const std::string& path) {
  struct Fd {
    int v;
    ~Fd() { if (v >= 0) ::close(v); }
  } fd{::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
  if (fd.v < 0) throw std::runtime_error(path + ": " + (errno == ELOOP ? "is a symbolic link" : std::strerror(errno)));
  struct stat st {};
  if (::fstat(fd.v, &st) != 0) throw std::runtime_error(path + ": " + std::strerror(errno));
  if (!S_ISREG(st.st_mode)) throw std::runtime_error(path + ": not a regular file");
  if (st.st_uid != ::geteuid()) throw std::runtime_error(path + ": not owned by the current user");
  if (st.st_mode & 07177) throw std::runtime_error(path + ": permissions must be 0600 (chmod 600)");
  if (st.st_size > 64 * 1024) throw std::runtime_error(path + ": too large");
  std::array<char, 64 * 1024 + 1> buf;
  std::size_t n = 0;
  while (n < buf.size()) {
    const ssize_t r = ::read(fd.v, buf.data() + n, buf.size() - n);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) throw std::runtime_error(path + ": " + std::strerror(errno));
    if (r == 0) break;
    n += static_cast<std::size_t>(r);
  }
  SecretString out(std::string_view(buf.data(), n));
  OPENSSL_cleanse(buf.data(), n);
  return out;
}

// Value of "name = value" in a small text file; '#' starts a comment line. Views into `text`.
// Returns false if absent; throws if the key appears twice.
inline bool find_setting(std::string_view text, std::string_view name, std::string_view& value) {
  auto trim = [](std::string_view s) {
    const auto a = s.find_first_not_of(" \t\r");
    return a == std::string_view::npos ? std::string_view{} : s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
  };
  bool found = false;
  while (!text.empty()) {
    const auto eol = text.find('\n');
    const std::string_view line = trim(text.substr(0, eol));
    text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);
    const auto eq = line.find('=');
    if (line.empty() || line.front() == '#' || eq == std::string_view::npos || trim(line.substr(0, eq)) != name) continue;
    if (found) throw std::runtime_error("setting appears twice: " + std::string(name));
    found = true;
    value = trim(line.substr(eq + 1));
  }
  return found;
}

struct Credentials {
  SecretString key;
  SecretString secret;

  static Credentials from_file(const std::string& path) {
    const SecretString text = read_private_file(path);
    std::string_view k, s;
    if (!find_setting(text.view(), "api_key", k) || !find_setting(text.view(), "api_secret", s))
      throw std::runtime_error(path + ": needs api_key = ... and api_secret = ...");
    return make(k, s);
  }
  // Removes the variables afterwards so that child processes do not inherit them. Call at start-up,
  // before other threads exist.
  static Credentials from_environment() {
    const char* k = std::getenv("HFT_BYBIT_API_KEY");
    const char* s = std::getenv("HFT_BYBIT_API_SECRET");
    if (!k || !s) throw std::runtime_error("HFT_BYBIT_API_KEY and HFT_BYBIT_API_SECRET are not both set");
    Credentials c = make(k, s);
    ::unsetenv("HFT_BYBIT_API_KEY");
    ::unsetenv("HFT_BYBIT_API_SECRET");
    return c;
  }
  static Credentials load(const std::string& file) { return file.empty() ? from_environment() : from_file(file); }

  // Venue error texts can echo the signed string, which contains the key. Scrub before storing.
  std::string redact(std::string_view text) const {
    std::string out(text);
    for (const std::string_view v : {key.view(), secret.view()}) {
      if (v.empty()) continue;
      for (std::size_t p; (p = out.find(v)) != std::string::npos;) out.replace(p, v.size(), "<redacted>");
    }
    return out;
  }

 private:
  static Credentials make(std::string_view k, std::string_view s) {
    // The key is embedded in JSON and HTTP headers: restricting the alphabet rules out injection.
    for (const std::string_view v : {k, s}) {
      if (v.empty() || v.size() > 256) throw std::runtime_error("API credential is empty or too long");
      for (const char c : v)
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_'))
          throw std::runtime_error("API credential contains unexpected characters");
    }
    return {SecretString(k), SecretString(s)};
  }
};

}  // namespace hft::net

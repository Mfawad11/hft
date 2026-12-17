// Structured JSONL log for latency-sensitive threads. The producer copies a fixed-size record into a
// ring; a background thread formats and writes. Logging never blocks and never allocates on the
// producer side. When the ring is full the record is dropped, counted, and the loss is itself logged.
//
// One AsyncLog serves exactly one producer thread (the ring is single-producer). Give each thread its
// own instance and file.
//
// Redaction works on key names. It is a safety net, not a licence to log credentials: a secret inside
// the text of an innocently named field is not detected.
#pragma once
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>

#include "hft/core/spsc_ring.hpp"
#include "hft/core/types.hpp"

namespace hft {

enum class LogLevel : std::uint8_t { Debug, Info, Warn, Error };
constexpr const char* to_string(LogLevel l) {
  constexpr const char* n[] = {"debug", "info", "warn", "error"};
  return n[static_cast<int>(l)];
}

// Copies text into a fixed buffer; a cut is marked with a trailing '~' so it is visible in the log.
template <std::size_t N>
void copy_text(char (&dst)[N], std::string_view s) {
  const std::size_t n = std::min(s.size(), N - 1);
  std::memcpy(dst, s.data(), n);
  dst[n] = 0;
  if (n < s.size()) dst[n - 1] = '~';
}

struct LogField {
  enum class Kind : std::uint8_t { Int, Uint, Double, Bool, Text };
  char key[23];
  Kind kind;
  union {
    std::int64_t i;
    std::uint64_t u;
    double d;
    bool b;
    char text[40];
  };

  LogField() = default;
  LogField(std::string_view k, bool v) : kind(Kind::Bool) { copy_text(key, k); b = v; }
  LogField(std::string_view k, std::signed_integral auto v) : kind(Kind::Int) { copy_text(key, k); i = v; }
  LogField(std::string_view k, std::unsigned_integral auto v) : kind(Kind::Uint) { copy_text(key, k); u = v; }
  LogField(std::string_view k, double v) : kind(Kind::Double) { copy_text(key, k); d = v; }
  LogField(std::string_view k, std::string_view v) : kind(Kind::Text) { copy_text(key, k); copy_text(text, v); }
  LogField(std::string_view k, const char* v) : LogField(k, std::string_view(v)) {}
};

class AsyncLog {
 public:
  static constexpr std::size_t kMaxFields = 8;

  explicit AsyncLog(const std::string& path, LogLevel min_level = LogLevel::Info, std::size_t ring_capacity = 4096)
      : min_level_(min_level), ring_(ring_capacity), file_(std::fopen(path.c_str(), "ab")) {
    if (!file_) throw std::runtime_error("cannot open log: " + path);
    writer_ = std::jthread([this](std::stop_token st) { run(st); });
  }
  AsyncLog(const AsyncLog&) = delete;
  AsyncLog& operator=(const AsyncLog&) = delete;
  ~AsyncLog() {  // everything logged before destruction reaches the file
    writer_.request_stop();
    writer_.join();
    std::fclose(file_);
  }

  // Producer thread only. Returns false if the record was dropped. `now` is supplied by the caller, like
  // everywhere else in the trading path.
  bool log(LogLevel level, Nanos now, std::string_view event, std::initializer_list<LogField> fields = {}) {
    if (level < min_level_) return true;
    Record* r = ring_.try_claim();
    if (!r) {
      dropped_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    r->ts = now;
    r->level = level;
    copy_text(r->event, event);
    r->n_given = static_cast<std::uint8_t>(std::min<std::size_t>(fields.size(), 255));
    std::copy_n(fields.begin(), std::min(fields.size(), kMaxFields), r->fields);
    ring_.publish();
    return true;
  }
  bool info(Nanos now, std::string_view event, std::initializer_list<LogField> f = {}) { return log(LogLevel::Info, now, event, f); }
  bool warn(Nanos now, std::string_view event, std::initializer_list<LogField> f = {}) { return log(LogLevel::Warn, now, event, f); }
  bool error(Nanos now, std::string_view event, std::initializer_list<LogField> f = {}) { return log(LogLevel::Error, now, event, f); }

  std::uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
  std::uint64_t write_errors() const { return write_errors_.load(std::memory_order_relaxed); }

  static bool is_secret(std::string_view key) {
    std::string k(key);
    for (char& c : k) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    for (const std::string_view w : {"secret", "key", "token", "passw", "passphrase", "signature", "auth", "credential", "cookie"})
      if (k.find(w) != std::string::npos) return true;
    return false;
  }

 private:
  struct Record {
    Nanos ts;
    LogLevel level;
    std::uint8_t n_given;  // may exceed kMaxFields; the excess is reported
    char event[46];
    LogField fields[kMaxFields];
  };

  static void append(std::string& out, auto number) {
    char buf[32];
    const auto [end, ec] = std::to_chars(buf, buf + sizeof buf, number);
    out.append(buf, end);
  }
  static void quote(std::string& out, std::string_view s) {
    out += '"';
    for (const char c : s) {
      const auto u = static_cast<unsigned char>(c);
      if (c == '"' || c == '\\') {
        out += '\\';
        out += c;
      } else if (u < 0x20 || u >= 0x7f) {  // also keeps a UTF-8 sequence cut by truncation valid JSON
        char buf[8];
        std::snprintf(buf, sizeof buf, "\\u%04x", u);
        out += buf;
      } else {
        out += c;
      }
    }
    out += '"';
  }
  static void format(const Record& r, std::string& out) {
    out = "{\"ts_ns\":";
    append(out, r.ts);
    out += ",\"level\":";
    quote(out, to_string(r.level));
    out += ",\"event\":";
    quote(out, r.event);
    for (std::size_t k = 0; k < std::min<std::size_t>(r.n_given, kMaxFields); ++k) {
      const LogField& f = r.fields[k];
      out += ',';
      quote(out, f.key);
      out += ':';
      if (is_secret(f.key)) {
        out += "\"[redacted]\"";
        continue;
      }
      switch (f.kind) {
        case LogField::Kind::Int: append(out, f.i); break;
        case LogField::Kind::Uint: append(out, f.u); break;
        case LogField::Kind::Bool: out += f.b ? "true" : "false"; break;
        case LogField::Kind::Text: quote(out, f.text); break;
        case LogField::Kind::Double:  // JSON has no NaN; keep it visible as text
          if (std::isfinite(f.d)) append(out, f.d);
          else out += std::isnan(f.d) ? "\"nan\"" : f.d > 0 ? "\"inf\"" : "\"-inf\"";
          break;
      }
    }
    if (r.n_given > kMaxFields) {
      out += ",\"fields_cut\":";
      append(out, r.n_given - static_cast<int>(kMaxFields));
    }
    out += "}\n";
  }

  void write(const std::string& line) {
    if (std::fwrite(line.data(), 1, line.size(), file_) != line.size()) write_errors_.fetch_add(1, std::memory_order_relaxed);
  }
  void run(std::stop_token stop) {
    std::string line;
    std::uint64_t reported = 0;
    Nanos last_ts = 0;
    while (true) {
      const bool stopping = stop.stop_requested();  // read before draining, so nothing logged earlier is missed
      bool wrote = false;
      while (const Record* r = ring_.front()) {
        format(*r, line);
        last_ts = r->ts;
        ring_.pop();
        write(line);
        wrote = true;
      }
      if (const std::uint64_t d = dropped(); d != reported) {
        line = "{\"ts_ns\":";
        append(line, last_ts);
        line += ",\"level\":\"error\",\"event\":\"log_overflow\",\"dropped\":";
        append(line, d - reported);
        line += "}\n";
        write(line);
        reported = d;
        wrote = true;
      }
      if (wrote && std::fflush(file_) != 0) write_errors_.fetch_add(1, std::memory_order_relaxed);
      if (stopping) return;
      if (!wrote) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  const LogLevel min_level_;
  SpscRing<Record> ring_;
  std::FILE* file_;
  std::atomic<std::uint64_t> dropped_{0};
  std::atomic<std::uint64_t> write_errors_{0};
  std::jthread writer_;  // last member: starts after, and stops before, everything it uses
};

}  // namespace hft

// INI-style configuration: [section], key = value, '#' comments. Strict by design: a missing
// required key throws, and check_all_used() throws on keys nobody read, so a misspelled risk limit
// can never be silently ignored.
#pragma once
#include <charconv>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace hft {

class Config {
 public:
  // A file may start with "include = OTHER.ini" (before any section, path relative to the file): the
  // other file's keys are loaded first and this file's keys replace them. Within one file a key may
  // still appear only once. Inherited keys that a program does not read are not reported by
  // check_all_used (an ADA-only example need not delete the DOGE instrument); every key written in the
  // including file still is. Used by configs/examples/ so that limits are written in one place.
  static Config load(const std::string& path, int depth = 0) {
    if (depth > 4) throw std::runtime_error("config includes nested too deeply at " + path);
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open config: " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    std::string include;
    Config own = parse(ss.str(), &include);
    if (include.empty()) return own;
    const auto slash = path.find_last_of('/');
    Config base = load(include.front() == '/' || slash == std::string::npos ? include : path.substr(0, slash + 1) + include, depth + 1);
    for (const auto& [k, v] : base.kv_) base.inherited_.insert(k);
    for (const auto& [k, v] : own.kv_) {
      base.kv_[k] = v;
      base.inherited_.erase(k);
    }
    return base;
  }
  static Config parse(const std::string& text, std::string* include = nullptr) {
    Config c;
    std::istringstream in(text);
    std::string line, section;
    for (int n = 1; std::getline(in, line); ++n) {
      if (const auto h = line.find('#'); h != std::string::npos) line.resize(h);
      line = trim(line);
      if (line.empty()) continue;
      const std::string where = "config line " + std::to_string(n) + ": ";
      if (line.front() == '[') {
        if (line.back() != ']') throw std::runtime_error(where + "unterminated section");
        section = trim(line.substr(1, line.size() - 2));
        continue;
      }
      const auto eq = line.find('=');
      if (include && section.empty() && eq != std::string::npos && trim(line.substr(0, eq)) == "include") {
        if (!include->empty()) throw std::runtime_error(where + "only one include per file");
        *include = trim(line.substr(eq + 1));
        if (include->empty()) throw std::runtime_error(where + "include needs a file name");
        continue;
      }
      if (eq == std::string::npos || section.empty()) throw std::runtime_error(where + "expected key = value inside a section");
      const std::string key = section + "." + trim(line.substr(0, eq));
      if (!c.kv_.emplace(key, trim(line.substr(eq + 1))).second) throw std::runtime_error(where + "duplicate key " + key);
    }
    return c;
  }
  // Command-line override, e.g. set("fees.maker_bps", "2.0").
  void set(const std::string& dotted_key, const std::string& value) { kv_[dotted_key] = value; }

  bool has(const std::string& k) const { return kv_.count(k) != 0; }
  std::string str(const std::string& k) const {
    const auto it = kv_.find(k);
    if (it == kv_.end()) throw std::runtime_error("missing required config key: " + k);
    used_.insert(k);
    return it->second;
  }
  std::string str(const std::string& k, const std::string& dflt) const { return has(k) ? str(k) : dflt; }
  double num(const std::string& k) const {
    const std::string s = str(k);
    double v{};
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || !std::isfinite(v)) throw std::runtime_error("not a number: " + k + " = " + s);
    return v;
  }
  double num(const std::string& k, double dflt) const { return has(k) ? num(k) : dflt; }
  std::int64_t integer(const std::string& k) const {
    const double v = num(k);
    if (std::abs(v) > 9e15 || v != static_cast<double>(static_cast<std::int64_t>(v))) throw std::runtime_error("not an integer: " + k);
    return static_cast<std::int64_t>(v);
  }
  std::int64_t integer(const std::string& k, std::int64_t dflt) const { return has(k) ? integer(k) : dflt; }
  bool flag(const std::string& k) const {
    const std::string s = str(k);
    if (s == "true") return true;
    if (s == "false") return false;
    throw std::runtime_error("expected true/false: " + k + " = " + s);
  }
  bool flag(const std::string& k, bool dflt) const { return has(k) ? flag(k) : dflt; }
  std::vector<std::string> list(const std::string& k) const {
    std::vector<std::string> out;
    std::istringstream in(str(k));
    for (std::string item; std::getline(in, item, ',');) if (item = trim(item); !item.empty()) out.push_back(item);
    return out;
  }
  void check_all_used() const {
    std::string bad;
    for (const auto& [k, v] : kv_) if (!used_.count(k) && !inherited_.count(k)) bad += " " + k;
    if (!bad.empty()) throw std::runtime_error("unknown config keys:" + bad);
  }
  // Canonical dump (sorted) and FNV-1a hash of it, recorded with every run for provenance.
  std::string canonical() const {
    std::string s;
    for (const auto& [k, v] : kv_) s += k + "=" + v + "\n";
    return s;
  }
  std::uint64_t hash() const {
    std::uint64_t h = 1469598103934665603ull;
    for (const char c : canonical()) { h ^= static_cast<unsigned char>(c); h *= 1099511628211ull; }
    return h;
  }

 private:
  static std::string trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
  }
  std::map<std::string, std::string> kv_;
  mutable std::set<std::string> used_;
  std::set<std::string> inherited_;  // came from an included file and were not overridden
};

}  // namespace hft

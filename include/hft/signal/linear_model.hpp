// Linear model artifact (format: docs/contracts.md). Loading is strict: a model that does not mean
// exactly what its file says must not trade, so unknown keys, unknown features, duplicates, missing
// metadata, non-finite numbers and non-positive deviations are all errors.
#pragma once
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "hft/signal/feature_ids.hpp"

namespace hft {

class LinearModel {
 public:
  static LinearModel load(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open model: " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    try {
      return parse(ss.str());
    } catch (const std::exception& e) {
      throw std::runtime_error(path + ": " + e.what());
    }
  }

  static LinearModel parse(const std::string& text) {
    LinearModel m;
    std::map<std::string, std::string> meta;
    std::array<bool, kNumFeatures> seen{};
    std::istringstream in(text);
    std::string line;
    bool magic = false;
    for (int n = 1; std::getline(in, line); ++n) {
      const auto fail = [&](const std::string& why) { throw std::runtime_error("model line " + std::to_string(n) + ": " + why); };
      if (const auto h = line.find('#'); h != std::string::npos) line.resize(h);
      const std::vector<std::string> tok = split(line);
      if (tok.empty()) continue;
      if (!magic) {
        if (tok != std::vector<std::string>{"hft-linear-model", "1"}) fail("expected 'hft-linear-model 1'");
        magic = true;
      } else if (tok[0] == "feature") {
        if (tok.size() != 5) fail("expected 'feature NAME mean std coefficient'");
        const auto it = std::find(kFeatureNames.begin(), kFeatureNames.end(), tok[1]);
        if (it == kFeatureNames.end()) fail("unknown feature " + tok[1]);
        const auto id = static_cast<std::size_t>(it - kFeatureNames.begin());
        if (seen[id]) fail("duplicate feature " + tok[1]);
        seen[id] = true;
        const double mean = number(tok[2]), std = number(tok[3]), coef = number(tok[4]);
        if (!(std > 0)) fail("standard deviation must be positive");
        Term& t = m.terms_[m.n_++];
        t = {static_cast<std::uint32_t>(id), kFeatureParity[id] == Parity::Odd, mean, 1 / std, coef};
        if (!std::isfinite(t.inv_std)) fail("standard deviation too small");
      } else {
        if (tok.size() < 3 || tok[1] != "=") fail("expected 'key = value'");
        static const std::array<std::string, 7> known = {"name", "version", "target", "horizon_s", "trained_on", "clip_z", "intercept"};
        if (std::find(known.begin(), known.end(), tok[0]) == known.end()) fail("unknown key " + tok[0]);
        std::string value = tok[2];
        for (std::size_t i = 3; i < tok.size(); ++i) value += " " + tok[i];
        if (!meta.emplace(tok[0], value).second) fail("duplicate key " + tok[0]);
      }
    }
    if (!magic) throw std::runtime_error("model is empty");
    const auto need = [&](const char* key) {
      const auto it = meta.find(key);
      if (it == meta.end()) throw std::runtime_error(std::string("model: missing key ") + key);
      return it->second;
    };
    m.name_ = need("name");
    m.version_ = need("version");
    m.target_ = need("target");
    m.trained_on_ = need("trained_on");
    m.horizon_s_ = number(need("horizon_s"));
    m.clip_ = number(need("clip_z"));
    m.intercept_ = number(need("intercept"));
    if (m.target_ != "fill_markout_bps" && m.target_ != "return_bps") throw std::runtime_error("model: unknown target " + m.target_);
    if (!(m.horizon_s_ > 0)) throw std::runtime_error("model: horizon_s must be positive");
    if (!(m.clip_ > 0)) throw std::runtime_error("model: clip_z must be positive");
    if (m.n_ == 0) throw std::runtime_error("model: no features");
    return m;
  }

  // Prediction in bps in favour of `side`. `n_clipped` receives how many inputs lay outside the
  // clipping range, i.e. outside what the model saw in training. A NaN input yields NaN, which
  // callers must treat as "no prediction".
  double predict(const FeatureVector& f, Side side, int& n_clipped) const {
    const double mirror = side == Side::Buy ? 1.0 : -1.0;
    double y = intercept_;
    int clipped = 0;
    for (std::size_t i = 0; i < n_; ++i) {
      const Term& t = terms_[i];
      const double x = t.odd ? mirror * f.v[t.id] : f.v[t.id];
      double z = (x - t.mean) * t.inv_std;
      if (z > clip_) { z = clip_; ++clipped; }
      else if (z < -clip_) { z = -clip_; ++clipped; }
      y += t.coef * z;
    }
    n_clipped = clipped;
    return y;
  }
  double predict(const FeatureVector& f, Side side) const {
    int ignored;
    return predict(f, side, ignored);
  }

  const std::string& name() const { return name_; }
  const std::string& version() const { return version_; }
  const std::string& target() const { return target_; }
  const std::string& trained_on() const { return trained_on_; }
  double horizon_s() const { return horizon_s_; }
  std::size_t size() const { return n_; }

 private:
  struct Term {
    std::uint32_t id = 0;
    bool odd = false;
    double mean = 0, inv_std = 1, coef = 0;
  };
  LinearModel() = default;

  static std::vector<std::string> split(const std::string& s) {
    std::istringstream in(s);
    std::vector<std::string> out;
    for (std::string t; in >> t;) out.push_back(t);
    return out;
  }
  static double number(const std::string& s) {
    double v{};
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || !std::isfinite(v)) throw std::runtime_error("model: not a finite number: " + s);
    return v;
  }

  std::array<Term, kNumFeatures> terms_{};
  std::size_t n_ = 0;
  double intercept_ = 0, clip_ = 0, horizon_s_ = 0;
  std::string name_, version_, target_, trained_on_;
};

}  // namespace hft

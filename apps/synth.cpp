// Writes a synthetic dataset in the backtester's input format: one event log per instrument of the
// configuration, and a funding file per traded instrument (zero rates). For trying the programs without
// downloading the venue archives, for demos and for CI.
//
// usage: synth --config configs/backtest.ini --out data/synthetic --date 2026-01-01 [--hours 2] [--seed 1]
//              [--price SYMBOL=PRICE]...
//
// THE DATA IS INVENTED. Its only structure is what include/hft/sim/synthetic.hpp puts in (a lagged
// follower, a random walk), so no strategy result on it says anything about a real market.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

#include "hft/engine/engine.hpp"
#include "hft/sim/replay.hpp"
#include "hft/sim/synthetic.hpp"

using namespace hft;

int main(int argc, char** argv) try {
  std::string config_path, out, date;
  double hours = 2;
  std::uint64_t seed = 1;
  std::map<std::string, double> price = {{"ADAUSDT", 0.12}, {"DOGEUSDT", 0.09}, {"BTCUSDT", 45'000.0}};
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&] { if (++i >= argc) throw std::runtime_error(a + " needs a value"); return std::string(argv[i]); };
    if (a == "--config") config_path = value();
    else if (a == "--out") out = value();
    else if (a == "--date") date = value();
    else if (a == "--hours") hours = std::stod(value());
    else if (a == "--seed") seed = std::stoull(value());
    else if (a == "--price") {
      const std::string kv = value();
      const auto eq = kv.find('=');
      if (eq == std::string::npos) throw std::runtime_error("--price expects SYMBOL=PRICE");
      price[kv.substr(0, eq)] = std::stod(kv.substr(eq + 1));
    } else throw std::runtime_error("unknown argument " + a);
  }
  if (config_path.empty() || out.empty() || date.empty()) {
    std::cerr << "usage: synth --config FILE --out DIR --date YYYY-MM-DD [--hours 2] [--seed 1] [--price SYMBOL=PRICE]...\n";
    return 2;
  }
  if (!(hours > 0 && hours <= 24)) throw std::runtime_error("--hours must be in (0, 24]: one file per UTC day");

  const Config c = Config::load(config_path);
  const EngineConfig ec = EngineConfig::from_config(c);
  std::filesystem::create_directories(out);

  sim::SyntheticConfig s;
  s.start_ns = parse_utc(date + "T00:00:00Z");
  s.duration = static_cast<Nanos>(hours * 3600) * kSecond;
  s.seed = seed;
  std::vector<double> px;
  std::vector<std::string> paths;
  for (const auto& spec : ec.specs) {
    const auto it = price.find(spec.symbol);
    if (it == price.end()) throw std::runtime_error("no starting price for " + spec.symbol + ": pass --price " + spec.symbol + "=...");
    px.push_back(it->second);
    paths.push_back(out + "/" + spec.symbol + "_" + date + ".evt");
  }
  sim::write_synthetic(s, ec.specs, px, ec.leader, paths);
  for (std::size_t i = 0; i < ec.n_traded; ++i) {
    std::ofstream f(out + "/funding_" + ec.specs[i].symbol + ".csv");
    f << s.start_ns << ",0\n";
  }
  std::ofstream(out + "/README.txt") << "Synthetic data written by apps/synth.cpp (seed " << seed << "). Invented: never use it to judge a strategy.\n";
  for (const auto& p : paths) std::cout << p << "\n";
  return 0;
} catch (const std::exception& e) {
  std::cerr << "synth: " << e.what() << "\n";
  return 1;
}

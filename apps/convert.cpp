// Merges one symbol-day of Bybit order book JSON lines (stdin) and trades CSV (file) into a binary
// event log ordered by matching-engine time. Trades sort before a book update with an equal
// timestamp because the update already reflects them.
//
// usage: unzip -p ob.zip | convert SYMBOL TICK LOT trades.csv out.evt [--bbo-only]
//        convert SYMBOL TICK LOT trades.csv out.evt --trades-only       (no book input)
//        convert --extract-trades in.evt out.evt                        (drops the books of a log)
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "hft/md/book.hpp"
#include "hft/md/bybit_parser.hpp"
#include "hft/md/event_log.hpp"

using namespace hft;

namespace {
struct TradeRec { MsgHeader h; Level l; };

std::vector<std::string_view> split(std::string_view s) {
  std::vector<std::string_view> out;
  while (true) {
    const auto p = s.find(',');
    out.push_back(s.substr(0, p));
    if (p == std::string_view::npos) return out;
    s.remove_prefix(p + 1);
  }
}

std::int64_t parse_dec(std::string s, const DecimalScale& sc) {
  // The CSV prints some quantities in float notation; normalise before exact parsing.
  if (s.find('e') != std::string::npos) { char b[64]; std::snprintf(b, sizeof b, "%.*f", sc.decimals, std::stod(s)); s = b; }
  s += '"';
  detail::Cursor c{s.data(), s.data() + s.size()};
  std::int64_t v;
  if (!detail::decimal_until(c, '"', sc, v)) throw std::runtime_error("bad decimal in trades csv: " + s);
  return v;
}

std::vector<TradeRec> load_trades(const std::string& path, const InstrumentSpec& spec) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot open " + path);
  std::string line;
  std::getline(in, line);
  const auto head = split(line);
  auto col = [&](std::string_view n) -> int {
    for (std::size_t i = 0; i < head.size(); ++i) if (head[i] == n) return static_cast<int>(i);
    return -1;
  };
  const int c_ts = col("timestamp"), c_side = col("side"), c_sz = col("size"), c_px = col("price"), c_rpi = col("RPI");
  if (c_ts < 0 || c_side < 0 || c_sz < 0 || c_px < 0) throw std::runtime_error("unexpected trades header");
  const DecimalScale ms{3, 1};
  std::vector<TradeRec> v;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const auto f = split(line);
    TradeRec t{};
    const Nanos ts = parse_dec(std::string(f[c_ts]).substr(0, f[c_ts].find('.') == std::string_view::npos ? std::string::npos : f[c_ts].find('.') + 4), ms) * kMilli;
    std::uint8_t flags = f[c_side] == "Sell" ? kFlagAggressorSell : 0;
    if (c_rpi >= 0 && f[c_rpi] == "1") flags |= kFlagRpi;
    const auto qty = parse_dec(std::string(f[c_sz]), spec.qty_scale);
    if (qty > std::numeric_limits<std::uint32_t>::max()) throw std::runtime_error("trade qty overflow");
    t.h = {ts, ts, 0, 1, 0, MsgType::Trade, 0, flags, 0};
    t.l = {static_cast<Ticks>(parse_dec(std::string(f[c_px]), spec.px_scale)), static_cast<std::uint32_t>(qty)};
    v.push_back(t);
  }
  std::stable_sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.h.exch_ns < b.h.exch_ns; });
  return v;
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc == 4 && std::strcmp(argv[1], "--extract-trades") == 0) {
    EventLogReader in(argv[2]);
    EventLogWriter out(argv[3], InstrumentSpec::make(in.header().symbol, in.header().tick_size, in.header().lot_size));
    while (const MdMsg* m = in.next()) if (m->h.type == MsgType::Trade) out.write(*m);
    out.finalise();
    std::printf("{\"out\":\"%s\",\"records\":%lu}\n", argv[3], out.records());
    return 0;
  }
  if (argc < 6) { std::cerr << "usage: convert SYMBOL TICK LOT trades.csv out.evt [--bbo-only|--trades-only]\n"; return 2; }
  const auto spec = InstrumentSpec::make(argv[1], std::stod(argv[2]), std::stod(argv[3]));
  const std::string mode = argc > 6 ? argv[6] : "";
  if (!mode.empty() && mode != "--bbo-only" && mode != "--trades-only") throw std::runtime_error("unknown option " + mode);
  const bool bbo_only = mode == "--bbo-only", trades_only = mode == "--trades-only";
  const auto trades = load_trades(argv[4], spec);
  EventLogWriter out(argv[5], spec);
  std::size_t ti = 0;
  auto flush_trades = [&](Nanos upto) {
    for (; ti < trades.size() && trades[ti].h.exch_ns <= upto; ++ti) out.write_raw(&trades[ti], sizeof(TradeRec));
  };
  auto msg = std::make_unique<MdMsg>();
  auto bbo = std::make_unique<MdMsg>();
  L2Book book;
  std::uint64_t lines = 0, bad = 0, gaps = 0, clamped = 0;
  Nanos last = 0;
  std::string line;
  std::ios::sync_with_stdio(false);
  auto sink = [&](const MdMsg& m) {
    const BookStatus st = book.apply(m);
    if (st != BookStatus::Ok) ++gaps;
    MdMsg* w = msg.get();
    if (w->h.exch_ns < last) { w->h.exch_ns = last; ++clamped; }
    last = w->h.exch_ns;
    flush_trades(last);
    if (!bbo_only) { out.write(*w); return; }
    if (st != BookStatus::Ok) return;
    bbo->h = w->h;
    bbo->h.type = MsgType::Bbo;
    bbo->h.n_bids = bbo->h.n_asks = 1;
    const Level b = book.bid(), a = book.ask();
    if (bbo->levels[0].px == b.px && bbo->levels[0].qty == b.qty && bbo->levels[1].px == a.px && bbo->levels[1].qty == a.qty) return;
    bbo->levels[0] = b;
    bbo->levels[1] = a;
    out.write(*bbo);
  };
  auto resolve = [&](std::string_view s) { return s == spec.symbol ? 0 : -1; };
  while (!trades_only && std::getline(std::cin, line)) {
    ++lines;
    if (parse_bybit_fast(line, &spec, resolve, 0, *msg, sink) != ParseStatus::Ok) ++bad;
  }
  flush_trades(std::numeric_limits<Nanos>::max());
  if (trades.empty()) throw std::runtime_error("no trades");
  if (!trades_only && (lines == 0 || bad * 1000 > lines)) throw std::runtime_error("too many unparseable lines: " + std::to_string(bad) + "/" + std::to_string(lines));
  out.finalise();
  std::printf("{\"symbol\":\"%s\",\"out\":\"%s\",\"lines\":%lu,\"bad\":%lu,\"book_faults\":%lu,\"clamped_ts\":%lu,\"trades\":%zu,\"records\":%lu}\n",
              argv[1], argv[5], lines, bad, gaps, clamped, trades.size(), out.records());
  return 0;
} catch (const std::exception& e) {
  std::cerr << "convert: " << e.what() << "\n";
  return 1;
}

// Replays event logs and samples the feature vector on a regular local-time grid, for research.
//
//   feature_dump --symbol ADAUSDT --leader BTCUSDT --beta 1.0 --out ada.f64
//       [--grid-ms 1000] [--feed-latency-ms 0] [--warmup-s 600] [--leader-shift-s 0] data/events/*_2026-11-25.evt
//
// Files of both symbols may be given in any order; each symbol's days are chained by time. Messages
// are merged by local availability (pub_ns + feed latency, which for archived trades is execution
// time + latency). The row stamped t contains exactly what was known at t: every message available
// at or before t and none after. The exchange clock handed to the feature engine is the newest
// exchange timestamp seen so far, the same rule a live engine applies.
//
// Output: fixed little-endian rows
//   int64 ts_ns | float64 bid, ask, mid (price units; NaN while the book is invalid) | features | valid
// plus <out>.json with numpy-style column types. The grid has no holes: missing data gives valid = 0.
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "hft/md/event_log.hpp"
#include "hft/signal/feature_engine.hpp"

namespace hft::dump {

static_assert(std::endian::native == std::endian::little, "the row format is little endian");

struct Options {
  std::string symbol, leader, out;
  std::vector<std::string> files;
  Nanos grid = kSecond;
  Nanos feed_latency = 0;
  Nanos leader_shift = 0;
  FeatureConfig features;
};

struct Row {
  std::int64_t ts_ns;
  double bid, ask, mid;
  std::array<double, kNumFeatures> f;
  double valid;
};
static_assert(sizeof(Row) == 8 * (5 + kNumFeatures));

struct Summary { std::uint64_t rows = 0, valid_rows = 0, messages = 0, book_faults = 0; };

// The records of one kind (book or trades) of one symbol, chained over days. Within a file each kind
// is ordered by availability although the mix of both is not, hence one cursor per kind.
class Stream {
 public:
  // `shift` moves every timestamp later (placebo tests: the leader as it was `shift` earlier).
  Stream(std::vector<std::string> files, bool trades, Nanos latency, Nanos shift = 0)
      : files_(std::move(files)), trades_(trades), latency_(latency), shift_(shift) { advance(); }

  const MdMsg* peek() const { return msg_; }
  Nanos available() const { return available_; }
  // Invalidates the message returned by peek().
  void advance() {
    while (true) {
      if (!reader_) {
        if (file_ == files_.size()) { msg_ = nullptr; return; }
        reader_.emplace(files_[file_++]);
      }
      while ((msg_ = reader_->next())) {
        if ((msg_->h.type == MsgType::Trade) == trades_) {
          if (shift_) {
            std::memcpy(static_cast<void*>(copy_.get()), msg_, msg_->byte_size());
            copy_->h.exch_ns += shift_;
            copy_->h.pub_ns += shift_;
            msg_ = copy_.get();
          }
          available_ = std::max(available_, msg_->h.pub_ns + latency_);
          return;
        }
      }
      reader_.reset();
    }
  }

 private:
  std::vector<std::string> files_;
  bool trades_;
  Nanos latency_;
  Nanos shift_;
  std::unique_ptr<MdMsg> copy_ = std::make_unique<MdMsg>();
  std::size_t file_ = 0;
  std::optional<EventLogReader> reader_;
  const MdMsg* msg_ = nullptr;
  Nanos available_ = std::numeric_limits<Nanos>::min();
};

struct Feed {
  std::vector<std::string> files;  // in time order
  std::optional<InstrumentSpec> spec;
};

inline Feed select(const std::vector<std::string>& files, const std::string& symbol) {
  Feed feed;
  std::vector<std::pair<Nanos, std::string>> found;
  for (const std::string& path : files) {
    EventLogReader r(path);
    const LogFileHeader h = r.header();
    if (symbol != h.symbol) continue;
    const auto spec = InstrumentSpec::make(symbol, h.tick_size, h.lot_size);
    if (feed.spec && (feed.spec->tick_size != spec.tick_size || feed.spec->lot_size != spec.lot_size))
      throw std::runtime_error("tick or lot size changes between the files of " + symbol);
    feed.spec = spec;
    if (const MdMsg* m = r.next()) found.emplace_back(m->h.exch_ns, path);
  }
  if (found.empty()) throw std::runtime_error("no event log for " + symbol);
  std::sort(found.begin(), found.end());
  for (auto& [t, path] : found) feed.files.push_back(std::move(path));
  return feed;
}

inline void write_sidecar(const Options& o, const InstrumentSpec& spec, const Summary& s) {
  const std::string path = o.out + ".json";
  std::FILE* f = std::fopen(path.c_str(), "w");
  if (!f) throw std::runtime_error("cannot write " + path);
  std::fprintf(f, "{\n  \"symbol\": \"%s\", \"leader\": \"%s\", \"beta\": %.17g,\n", o.symbol.c_str(), o.leader.c_str(), o.features.beta);
  std::fprintf(f, "  \"tick_size\": %.17g, \"lot_size\": %.17g,\n", spec.tick_size, spec.lot_size);
  std::fprintf(f, "  \"grid_ms\": %.17g, \"feed_latency_ms\": %.17g, \"warmup_s\": %.17g,\n", static_cast<double>(o.grid) / kMilli,
               static_cast<double>(o.feed_latency) / kMilli, static_cast<double>(o.features.warmup) / kSecond);
  std::fprintf(f, "  \"leader_shift_s\": %.17g,\n", static_cast<double>(o.leader_shift) / kSecond);
  std::fprintf(f, "  \"rows\": %lu, \"valid_rows\": %lu, \"row_bytes\": %zu,\n", s.rows, s.valid_rows, sizeof(Row));
  std::fprintf(f, "  \"columns\": [[\"ts_ns\", \"<i8\"], [\"bid\", \"<f8\"], [\"ask\", \"<f8\"], [\"mid\", \"<f8\"]");
  for (const auto name : kFeatureNames) std::fprintf(f, ", [\"%.*s\", \"<f8\"]", static_cast<int>(name.size()), name.data());
  std::fprintf(f, ", [\"valid\", \"<f8\"]],\n  \"files\": [");
  for (std::size_t i = 0; i < o.files.size(); ++i) std::fprintf(f, "%s\"%s\"", i ? ", " : "", o.files[i].c_str());
  std::fprintf(f, "]\n}\n");
  if (std::fclose(f) != 0) throw std::runtime_error("write failed: " + path);
}

inline Summary run(const Options& o) {
  if (o.grid <= 0 || o.feed_latency < 0) throw std::runtime_error("grid must be positive and latency non-negative");
  const Feed own = select(o.files, o.symbol);
  Feed lead;
  if (!o.leader.empty()) lead = select(o.files, o.leader);
  auto engine = std::make_unique<FeatureEngine>(o.features, *own.spec, lead.spec ? &*lead.spec : nullptr);
  auto own_book = std::make_unique<L2Book>(), lead_book = std::make_unique<L2Book>();

  // Index order breaks ties: trades before the book update that already reflects them.
  std::array<Stream, 4> streams = {Stream(own.files, true, o.feed_latency), Stream(lead.files, true, o.feed_latency, o.leader_shift),
                                   Stream(own.files, false, o.feed_latency), Stream(lead.files, false, o.feed_latency, o.leader_shift)};
  const std::string tmp = o.out + ".tmp";
  std::unique_ptr<std::FILE, int (*)(std::FILE*)> out(std::fopen(tmp.c_str(), "wb"), &std::fclose);
  if (!out) throw std::runtime_error("cannot write " + tmp);

  Summary sum;
  Nanos exch_clock = 0, next_row = std::numeric_limits<Nanos>::min(), now = 0;
  const auto emit_before = [&](Nanos limit) {  // rows with stamp < limit
    for (; next_row < limit; next_row += o.grid) {
      const FeatureVector& f = engine->snapshot(exch_clock);
      Row r{next_row, NAN, NAN, NAN, f.v, f.valid ? 1.0 : 0.0};
      if (own_book->valid()) {
        r.bid = own.spec->price(own_book->bid().px);
        r.ask = own.spec->price(own_book->ask().px);
        r.mid = own.spec->price(own_book->mid());
      }
      if (std::fwrite(&r, sizeof r, 1, out.get()) != 1) throw std::runtime_error("write failed: " + tmp);
      ++sum.rows;
      sum.valid_rows += f.valid;
    }
  };
  while (true) {
    std::size_t pick = streams.size();
    for (std::size_t i = 0; i < streams.size(); ++i)
      if (streams[i].peek() && (pick == streams.size() || streams[i].available() < streams[pick].available())) pick = i;
    if (pick == streams.size()) break;
    const MdMsg& m = *streams[pick].peek();
    now = streams[pick].available();
    if (next_row == std::numeric_limits<Nanos>::min()) next_row = (now + o.grid - 1) / o.grid * o.grid;
    emit_before(now);
    exch_clock = std::max(exch_clock, m.h.exch_ns);
    const bool is_own = pick % 2 == 0;
    if (m.h.type == MsgType::Trade) {
      is_own ? engine->on_trade(m) : engine->on_leader_trade(m);
    } else if (m.h.type == MsgType::Disconnect) {
      (is_own ? own_book : lead_book)->invalidate();
      is_own ? engine->on_gap() : engine->on_leader_gap();
    } else {
      L2Book& book = is_own ? *own_book : *lead_book;
      if (book.apply(m) != BookStatus::Ok) ++sum.book_faults;
      is_own ? engine->on_book(book, m.h.exch_ns) : engine->on_leader_book(book);
    }
    ++sum.messages;
    streams[pick].advance();
  }
  emit_before(now + 1);
  if (std::fclose(out.release()) != 0 || std::rename(tmp.c_str(), o.out.c_str()) != 0) throw std::runtime_error("cannot finish " + o.out);
  write_sidecar(o, *own.spec, sum);
  return sum;
}

}  // namespace hft::dump

#ifndef HFT_FEATURE_DUMP_AS_LIBRARY
int main(int argc, char** argv) try {
  hft::dump::Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto value = [&]() -> std::string {
      if (++i >= argc) throw std::runtime_error("missing value for " + a);
      return argv[i];
    };
    const auto scaled = [&](double unit) { return static_cast<hft::Nanos>(std::stod(value()) * unit); };
    if (a == "--symbol") o.symbol = value();
    else if (a == "--leader") o.leader = value();
    else if (a == "--out") o.out = value();
    else if (a == "--beta") o.features.beta = std::stod(value());
    else if (a == "--grid-ms") o.grid = scaled(1e6);
    else if (a == "--feed-latency-ms") o.feed_latency = scaled(1e6);
    else if (a == "--leader-shift-s") o.leader_shift = scaled(1e9);
    else if (a == "--warmup-s") o.features.warmup = scaled(1e9);
    else if (a.starts_with("--")) throw std::runtime_error("unknown option " + a);
    else o.files.push_back(a);
  }
  if (o.symbol.empty() || o.out.empty() || o.files.empty()) {
    std::cerr << "usage: feature_dump --symbol SYM [--leader SYM --beta B] --out FILE [--grid-ms 1000] [--feed-latency-ms 0] [--warmup-s 600] LOG...\n";
    return 2;
  }
  const hft::dump::Summary s = hft::dump::run(o);
  std::printf("{\"out\":\"%s\",\"rows\":%lu,\"valid_rows\":%lu,\"messages\":%lu,\"book_faults\":%lu}\n", o.out.c_str(), s.rows,
              s.valid_rows, s.messages, s.book_faults);
  return 0;
} catch (const std::exception& e) {
  std::cerr << "feature_dump: " << e.what() << "\n";
  return 1;
}
#endif

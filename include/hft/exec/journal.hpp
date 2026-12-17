// Write-ahead journal: everything needed to rebuild orders, positions and PnL after a crash.
//
// File: a 128-byte header followed by 128-byte records numbered 1, 2, 3, ... Each record carries its
// number and a CRC-32C. The file is preallocated, so a full disk is reported when it is opened and
// never in mid-session; unused space is zero and an all-zero slot marks the end.
//
// Use: append the order BEFORE handing it to the gateway, and do not send if append() fails. Append a
// venue report before applying it. One thread appends.
//
// DURABILITY. append() copies the record into a shared file mapping.
//   Process crash (exception, SIGSEGV, SIGKILL, OOM kill): every append that returned survives, in all
//     modes, because the bytes already belong to the kernel's page cache. A record cut off by the crash
//     itself fails its CRC and is dropped; its order cannot have been sent, since append had not returned.
//   Kernel panic or power loss: only synced records survive.
//     None         no promise. Linux typically writes dirty pages back within about 30 s.
//     Background   a helper thread syncs every `sync_interval`. What can be lost is that interval plus
//                  the duration of one sync. The appending thread never waits for the device.
//     EveryRecord  append() returns after the device confirmed the record: nothing is lost (if the drive
//                  honours flushes), at the cost of a device flush, i.e. milliseconds, per record.
//     Pages reach the device in any order, so in the first two modes the unsynced part may come back
//     with a hole: later records present, earlier ones missing. recover() refuses such a file.
// After a refusal, and after any power loss, rebuild the position from the venue's account snapshot. It
// is authoritative in every case: a journal only says what we knew, not what happened afterwards.
#pragma once
#include <fcntl.h>
#include <nmmintrin.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>

#include "hft/core/clock.hpp"
#include "hft/core/config.hpp"
#include "hft/exec/ledger.hpp"
#include "hft/exec/order_manager.hpp"

namespace hft {

class JournalError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

enum class JournalType : std::uint8_t {
  Order = 1,   // about to be sent
  NotSent,     // the gateway refused to transmit the order above
  Cancel,      // about to be sent
  CancelAll,
  Exec,        // venue report, exactly as received (duplicates included)
  Funding,
  Adjust,      // position change outside the order flow: baseline or operator correction
  Adopted,     // reconcile started tracking a venue order
  Gone,        // reconcile concluded that an order is finished
};

// On-disk record, little endian. Meaning of the generic fields by type:
//   code:   Tif (Order) | ExecType (Exec)            qty:   order, last fill or position delta
//   exch_ns: venue time | decision_ns (Order)        value: fee (Exec) | rate (Funding)
struct JournalRecord {
  std::uint32_t crc = 0;  // CRC-32C of the 124 bytes that follow
  JournalType type{};
  InstrId instr = 0;
  std::uint8_t side = 0;
  std::uint8_t code = 0;
  std::uint64_t seq = 0;
  Nanos ts_ns = 0;  // local time
  OrderId id = 0;
  std::uint64_t exec_id = 0;
  Lots qty = 0;
  Lots cum_qty = 0;
  Lots leaves_qty = 0;
  double value = 0;
  double mark = 0;
  Nanos exch_ns = 0;
  Ticks px = 0;
  StrategyId strategy = 0;
  VenueReason reason = VenueReason::None;
  std::uint8_t maker = 0;
  std::uint8_t reduce_only = 0;
  std::uint8_t reserved[32] = {};
};
static_assert(sizeof(JournalRecord) == 128 && std::is_trivially_copyable_v<JournalRecord>);  // no implicit padding: the fields add up to 128

struct JournalHeader {
  std::uint32_t crc = 0;
  std::uint32_t version = 1;
  char magic[8] = {'H', 'F', 'T', 'J', 'R', 'N', 'L', 0};
  std::uint64_t record_size = sizeof(JournalRecord);
  Nanos created_ns = 0;
  std::uint64_t config_hash = 0;
  std::uint8_t reserved[88] = {};
};
static_assert(sizeof(JournalHeader) == sizeof(JournalRecord));

namespace detail {

// CRC-32C of everything after the leading 4-byte crc field of a 128-byte block.
inline std::uint32_t block_crc(const void* block) {
  const char* p = static_cast<const char*>(block) + 4;
  std::uint32_t w;
  std::memcpy(&w, p, 4);
  std::uint64_t c = _mm_crc32_u32(~0u, w);
  for (p += 4; p != static_cast<const char*>(block) + 128; p += 8) {
    std::uint64_t q;
    std::memcpy(&q, p, 8);
    c = _mm_crc32_u64(c, q);
  }
  return ~static_cast<std::uint32_t>(c);
}

inline bool all_zero(const char* p, std::size_t n) {
  return n == 0 || (p[0] == 0 && std::memcmp(p, p + 1, n - 1) == 0);
}

[[noreturn]] inline void journal_fail(const std::string& what, int err) {
  throw JournalError("journal: " + what + ": " + std::strerror(err));
}

class Fd {
 public:
  explicit Fd(int fd) : fd_(fd) {}
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  ~Fd() { if (fd_ >= 0) ::close(fd_); }
  int get() const { return fd_; }
 private:
  int fd_;
};

}  // namespace detail

struct JournalScan {
  std::uint64_t records = 0;  // intact records
  bool torn_tail = false;     // an incomplete final record was dropped
};

// Validates a journal image and calls visit(const JournalRecord&) for each intact record in order.
// Throws JournalError unless everything behind the last intact record is empty, apart from at most one
// damaged record directly after it. A later non-empty byte means records are missing in the middle.
template <class Fn>
JournalScan scan_journal(const char* base, std::size_t size, Fn&& visit) {
  JournalHeader h;
  if (size < sizeof h) throw JournalError("journal: file shorter than its header");
  std::memcpy(&h, base, sizeof h);
  if (std::memcmp(h.magic, JournalHeader{}.magic, sizeof h.magic) != 0 || h.crc != detail::block_crc(&h)) throw JournalError("journal: header missing or damaged");
  if (h.version != JournalHeader{}.version || h.record_size != sizeof(JournalRecord)) throw JournalError("journal: written by an incompatible version");

  JournalScan s;
  std::size_t off = sizeof h;
  for (; off + sizeof(JournalRecord) <= size; off += sizeof(JournalRecord)) {
    JournalRecord r;
    std::memcpy(&r, base + off, sizeof r);
    if (r.seq != s.records + 1 || r.crc != detail::block_crc(&r)) break;
    ++s.records;
    visit(static_cast<const JournalRecord&>(r));
  }
  const std::size_t slot = std::min(sizeof(JournalRecord), size - off);
  s.torn_tail = !detail::all_zero(base + off, slot);
  if (!detail::all_zero(base + off + slot, size - off - slot))
    throw JournalError("journal: data after damaged record " + std::to_string(s.records + 1) + "; records are missing, reconcile from the venue instead");
  return s;
}

namespace detail {
// scan_journal over a file, without modifying it.
template <class Fn>
JournalScan scan_journal_file(int fd, const std::string& path, Fn&& visit) {
  struct stat st {};
  if (::fstat(fd, &st) != 0) journal_fail("stat " + path, errno);
  const auto size = static_cast<std::size_t>(st.st_size);
  if (size < sizeof(JournalHeader)) throw JournalError("journal: file shorter than its header: " + path);
  void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
  if (map == MAP_FAILED) journal_fail("mmap " + path, errno);
  struct Unmap { void* p; std::size_t n; ~Unmap() { ::munmap(p, n); } } guard{map, size};
  return scan_journal(static_cast<const char*>(map), size, std::forward<Fn>(visit));
}
}  // namespace detail

enum class SyncMode : std::uint8_t { None, Background, EveryRecord };

struct JournalOptions {
  std::size_t capacity_records = std::size_t{1} << 20;  // 128 MiB; append() fails when it is used up
  SyncMode sync = SyncMode::Background;
  Nanos sync_interval = 100 * kMilli;
  std::uint64_t config_hash = 0;  // provenance only

  static JournalOptions from_config(const Config& c) {
    JournalOptions o;
    o.capacity_records = static_cast<std::size_t>(c.integer("journal.capacity_records", static_cast<std::int64_t>(o.capacity_records)));
    o.sync_interval = static_cast<Nanos>(c.num("journal.sync_interval_ms", static_cast<double>(o.sync_interval) / kMilli) * kMilli);
    const std::string mode = c.str("journal.sync", "background");
    if (mode == "none") o.sync = SyncMode::None;
    else if (mode == "background") o.sync = SyncMode::Background;
    else if (mode == "every_record") o.sync = SyncMode::EveryRecord;
    else throw std::runtime_error("journal.sync must be none, background or every_record: " + mode);
    if (o.capacity_records < 1 || o.capacity_records > (std::size_t{1} << 28) || o.sync_interval <= 0) throw std::runtime_error("journal: capacity or sync interval out of range");
    o.config_hash = c.hash();
    return o;
  }
};

class JournalWriter {
 public:
  enum class Open : std::uint8_t {
    CreateNew,  // refuses to touch an existing file: it may be the evidence of a crash
    Append,     // validates like recover(), drops a torn tail and continues the numbering
  };

  JournalWriter(const std::string& path, const JournalOptions& opt, Open how = Open::CreateNew)
      : opt_(opt), path_(path),
        fd_(::open(path.c_str(), how == Open::CreateNew ? (O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC) : (O_RDWR | O_CLOEXEC), 0600)) {
    if (fd_.get() < 0) detail::journal_fail("cannot open " + path, errno);
    // Validate before touching anything: a refused journal must stay exactly as the crash left it.
    JournalScan old;
    if (how == Open::Append) old = detail::scan_journal_file(fd_.get(), path, [](const JournalRecord&) {});
    capacity_ = old.records + opt.capacity_records;  // a restarted session gets full headroom of its own
    size_ = offset(capacity_);
    if (const int err = ::posix_fallocate(fd_.get(), 0, static_cast<off_t>(size_))) {
      if (how == Open::CreateNew) ::unlink(path.c_str());
      detail::journal_fail("cannot reserve " + std::to_string(size_) + " bytes for " + path, err);
    }
    void* p = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_.get(), 0);
    if (p == MAP_FAILED) detail::journal_fail("mmap " + path, errno);
    base_ = static_cast<char*>(p);
    try {
      if (how == Open::CreateNew) {
        JournalHeader h;
        h.created_ns = wall_now();
        h.config_hash = opt.config_hash;
        h.crc = detail::block_crc(&h);
        std::memcpy(base_, &h, sizeof h);
      } else {
        if (old.torn_tail) std::memset(base_ + offset(old.records), 0, sizeof(JournalRecord));
        written_.store(old.records, std::memory_order_relaxed);
        synced_ = old.records;
      }
      // Make the file itself (name, size, header) durable before anybody relies on it.
      if (::msync(base_, size_, MS_SYNC) != 0 || ::fsync(fd_.get()) != 0) detail::journal_fail("sync " + path, errno);
      sync_directory();
    } catch (...) {
      ::munmap(base_, size_);
      throw;
    }
    if (opt.sync == SyncMode::Background) flusher_ = std::jthread([this](std::stop_token stop) { flush_loop(stop); });
  }
  JournalWriter(const JournalWriter&) = delete;
  JournalWriter& operator=(const JournalWriter&) = delete;
  ~JournalWriter() {
    if (flusher_.joinable()) { flusher_.request_stop(); flusher_.join(); }
    sync();
    ::munmap(base_, size_);
    // Return the unused reservation. Failure only leaves zeros behind, which readers accept.
    if (::ftruncate(fd_.get(), static_cast<off_t>(offset(records()))) == 0) ::fsync(fd_.get());
  }

  // Every append returns false when the record was not stored: journal full or a sync failed earlier.
  // An order must then not be sent. A cancel should be sent regardless, as it only reduces risk.
  bool append_order(const OrderRequest& o, Nanos now) {
    JournalRecord r = event(JournalType::Order, o.id, o.instr, now);
    r.side = static_cast<std::uint8_t>(o.side);
    r.code = static_cast<std::uint8_t>(o.tif);
    r.qty = o.qty;
    r.px = o.px;
    r.exch_ns = o.decision_ns;
    r.strategy = o.strategy;
    r.reduce_only = o.reduce_only;
    return append(r);
  }
  bool append_not_sent(OrderId id, InstrId instr, Nanos now) { JournalRecord r = event(JournalType::NotSent, id, instr, now); return append(r); }
  bool append_cancel(OrderId id, InstrId instr, Nanos now) { JournalRecord r = event(JournalType::Cancel, id, instr, now); return append(r); }
  bool append_cancel_all(Nanos now) { JournalRecord r = event(JournalType::CancelAll, 0, 0, now); return append(r); }
  bool append_exec(const ExecReport& e) {
    JournalRecord r = event(JournalType::Exec, e.id, e.instr, e.recv_ns);
    r.side = static_cast<std::uint8_t>(e.side);
    r.code = static_cast<std::uint8_t>(e.type);
    r.exec_id = e.exec_id;
    r.qty = e.last_qty;
    r.cum_qty = e.cum_qty;
    r.leaves_qty = e.leaves_qty;
    r.value = e.fee;
    r.exch_ns = e.exch_ns;
    r.px = e.last_px;
    r.reason = e.reason;
    r.maker = e.maker;
    return append(r);
  }
  bool append_funding(InstrId instr, double rate, double mark_ticks, Nanos now) {
    JournalRecord r = event(JournalType::Funding, 0, instr, now);
    r.value = rate;
    r.mark = mark_ticks;
    return append(r);
  }
  bool append_adjust(InstrId instr, StrategyId owner, Lots delta, Ticks px, Nanos now) {
    JournalRecord r = event(JournalType::Adjust, 0, instr, now);
    r.strategy = owner;
    r.qty = delta;
    r.px = px;
    return append(r);
  }
  // Logs the order-set changes made by OrderManager::reconcile, so that recovery repeats them.
  bool append_reconcile(const ReconcileResult& res, const OrderManager& oms, Nanos now) {
    bool ok = true;
    for (std::size_t i = 0; i < res.n_items; ++i) {
      const auto action = res.items[i].action;
      if (action != ReconcileAction::Adopted && action != ReconcileAction::Gone) continue;
      const Order* o = oms.find(res.items[i].id);
      if (!o) continue;
      JournalRecord r = event(action == ReconcileAction::Adopted ? JournalType::Adopted : JournalType::Gone, o->req.id, o->req.instr, now);
      r.side = static_cast<std::uint8_t>(o->req.side);
      r.qty = o->req.qty;
      r.cum_qty = o->cum_qty;
      r.px = o->req.px;
      r.exch_ns = o->done_exch_ns;
      ok = append(r) && ok;
    }
    return ok;
  }

  // Blocks until every record appended before the call is on stable storage. Any thread.
  bool sync() {
    std::lock_guard lock(sync_mu_);
    const std::uint64_t n = written_.load(std::memory_order_acquire);
    if (n == synced_) return healthy();
    if (!sync_bytes(offset(synced_), offset(n))) return false;
    synced_ = n;
    return true;
  }

  std::uint64_t records() const { return written_.load(std::memory_order_acquire); }
  std::size_t capacity() const { return capacity_; }
  double fill_ratio() const { return static_cast<double>(records()) / static_cast<double>(capacity_); }  // alert before 1
  bool healthy() const { return !failed_.load(std::memory_order_relaxed); }
  const std::string& path() const { return path_; }

 private:
  static constexpr std::size_t kPage = 4096;
  static std::size_t offset(std::uint64_t records) { return sizeof(JournalHeader) + static_cast<std::size_t>(records) * sizeof(JournalRecord); }
  static JournalRecord event(JournalType t, OrderId id, InstrId instr, Nanos now) {
    JournalRecord r;
    r.type = t;
    r.id = id;
    r.instr = instr;
    r.ts_ns = now;
    return r;
  }
  bool append(JournalRecord& r) {
    const std::uint64_t n = written_.load(std::memory_order_relaxed);
    if (n == capacity_ || !healthy()) return false;
    r.seq = n + 1;
    r.crc = detail::block_crc(&r);
    std::memcpy(base_ + offset(n), &r, sizeof r);
    if (opt_.sync == SyncMode::EveryRecord && !sync_bytes(offset(n), offset(n + 1))) return false;
    written_.store(n + 1, std::memory_order_release);
    return true;
  }
  // A failed sync is final: the kernel may have dropped the dirty pages, so a retry proves nothing.
  bool sync_bytes(std::size_t from, std::size_t to) {
    from &= ~(kPage - 1);
    if (::msync(base_ + from, to - from, MS_SYNC) == 0) return true;
    failed_.store(true, std::memory_order_relaxed);
    return false;
  }
  void sync_directory() const {
    const auto slash = path_.rfind('/');
    const std::string dir = slash == std::string::npos ? "." : path_.substr(0, slash + 1);
    const detail::Fd d(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (d.get() < 0 || ::fsync(d.get()) != 0) detail::journal_fail("sync directory " + dir, errno);
  }
  void flush_loop(const std::stop_token& stop) {
    std::mutex m;
    std::condition_variable_any wake;
    std::unique_lock lock(m);
    while (!stop.stop_requested()) {
      wake.wait_for(lock, stop, std::chrono::nanoseconds(opt_.sync_interval), [] { return false; });
      sync();
    }
  }

  JournalOptions opt_;
  std::string path_;
  detail::Fd fd_;
  char* base_ = nullptr;
  std::size_t size_ = 0;
  std::size_t capacity_ = 0;
  alignas(64) std::atomic<std::uint64_t> written_{0};
  std::atomic<bool> failed_{false};
  alignas(64) std::mutex sync_mu_;
  std::uint64_t synced_ = 0;  // guarded by sync_mu_
  std::jthread flusher_;
};

struct RecoveryReport {
  std::uint64_t records = 0;
  bool torn_tail = false;
  Nanos last_ts_ns = 0;
  std::uint64_t fills = 0;       // unique fills booked
  std::size_t unresolved = 0;    // orders that may still be live: all Unknown until a snapshot decides
};

// Rebuilds order and PnL state from a journal into freshly constructed objects (same instruments and
// OmsConfig as the session that wrote it). Afterwards: feed missed executions, reconcile with a venue
// snapshot, and only then arm the risk engine. New order ids continue above every recovered one.
// Keep journalling into the SAME file (Open::Append): a new file would not contain the positions
// recovered here, and the next recovery would start from flat.
inline RecoveryReport recover(const std::string& path, OrderManager& oms, Ledger& ledger) {
  if (oms.open_count() != 0 || ledger.portfolio_fills() != 0) throw std::invalid_argument("recover: needs fresh state");
  const detail::Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
  if (fd.get() < 0) detail::journal_fail("cannot open " + path, errno);

  RecoveryReport rep;
  const auto replay = [&](const JournalRecord& r) {
    rep.last_ts_ns = std::max(rep.last_ts_ns, r.ts_ns);
    if (r.instr >= oms.instruments()) throw JournalError("journal: instrument index outside this configuration");
    Order* o = oms.find(r.id);
    switch (r.type) {
      case JournalType::Order: {
        const OrderRequest req{r.id, r.instr, static_cast<Side>(r.side), static_cast<Tif>(r.code), r.strategy, r.reduce_only != 0, r.px, r.qty, r.exch_ns};
        if (!oms.create(req, r.ts_ns)) throw JournalError("journal: cannot re-create order in record " + std::to_string(r.seq));
        return;
      }
      case JournalType::NotSent: if (o) oms.mark_not_sent(*o, r.ts_ns); return;
      case JournalType::Cancel: if (o) oms.mark_cancel_sent(*o, r.ts_ns); return;
      case JournalType::CancelAll: return;  // every order still open becomes Unknown below anyway
      case JournalType::Exec: {
        ExecReport e;
        e.id = r.id;
        e.exec_id = r.exec_id;
        e.instr = r.instr;
        e.side = static_cast<Side>(r.side);
        e.type = static_cast<ExecType>(r.code);
        e.reason = r.reason;
        e.maker = r.maker != 0;
        e.last_px = r.px;
        e.last_qty = r.qty;
        e.cum_qty = r.cum_qty;
        e.leaves_qty = r.leaves_qty;
        e.fee = r.value;
        e.exch_ns = r.exch_ns;
        e.recv_ns = r.ts_ns;
        const ApplyResult res = oms.on_exec(e);
        ledger.on_exec(e, res);
        rep.fills += res.fill_qty > 0;
        return;
      }
      case JournalType::Funding: ledger.on_funding(r.instr, r.value, r.mark); return;
      case JournalType::Adjust:
        ledger.adjust(r.instr, r.strategy, r.qty, r.px);
        oms.set_position(r.instr, oms.position(r.instr) + r.qty);
        return;
      case JournalType::Adopted:  // it may still be tracked here if the original had recycled its slot
        if (!o && !oms.adopt({r.id, r.instr, static_cast<Side>(r.side), r.px, r.qty, r.cum_qty}, r.ts_ns))
          throw JournalError("journal: cannot re-adopt order in record " + std::to_string(r.seq));
        return;
      case JournalType::Gone: if (o) oms.mark_gone(*o, r.exch_ns, r.ts_ns); return;
    }
    throw JournalError("journal: unknown record type in record " + std::to_string(r.seq));
  };
  const JournalScan s = detail::scan_journal_file(fd.get(), path, replay);
  rep.records = s.records;
  rep.torn_tail = s.torn_tail;
  oms.mark_all_unknown(rep.last_ts_ns);
  rep.unresolved = oms.open_count();
  return rep;
}

}  // namespace hft

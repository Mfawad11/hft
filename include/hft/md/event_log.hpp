// Binary event log: a 64-byte file header followed by MsgHeader+levels records in exchange-time
// order. Memory-mapped for replay. One file per symbol-day.
#pragma once
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <string>
#include <utility>

#include "hft/md/message.hpp"

namespace hft {

struct LogFileHeader {
  char magic[8] = {'H', 'F', 'T', 'L', 'O', 'G', '1', 0};
  char symbol[24] = {};
  double tick_size = 0;
  double lot_size = 0;
  std::uint64_t n_records = 0;
  std::uint64_t reserved = 0;
};
static_assert(sizeof(LogFileHeader) == 64);

class EventLogWriter {
 public:
  EventLogWriter(const std::string& path, const InstrumentSpec& spec) : path_(path) {
    f_ = std::fopen((path + ".tmp").c_str(), "wb");
    if (!f_) throw std::runtime_error("cannot open for write: " + path);
    std::setvbuf(f_, nullptr, _IOFBF, 1 << 20);
    std::snprintf(h_.symbol, sizeof h_.symbol, "%s", spec.symbol.c_str());
    h_.tick_size = spec.tick_size;
    h_.lot_size = spec.lot_size;
    put(&h_, sizeof h_);
  }
  EventLogWriter(const EventLogWriter&) = delete;
  EventLogWriter& operator=(const EventLogWriter&) = delete;
  ~EventLogWriter() { if (f_) std::fclose(f_); }  // not finalised: leaves only the .tmp file

  void write(const MdMsg& m) { put(&m, m.byte_size()); ++h_.n_records; }
  void write_raw(const void* p, std::size_t n) { put(p, n); ++h_.n_records; }

  // Atomic publish: readers never observe a truncated log under its final name.
  void finalise() {
    std::fseek(f_, 0, SEEK_SET);
    put(&h_, sizeof h_);
    if (std::fclose(f_) != 0) { f_ = nullptr; throw std::runtime_error("close failed: " + path_); }
    f_ = nullptr;
    if (std::rename((path_ + ".tmp").c_str(), path_.c_str()) != 0) throw std::runtime_error("rename failed: " + path_);
  }
  std::uint64_t records() const { return h_.n_records; }

 private:
  void put(const void* p, std::size_t n) {
    if (std::fwrite(p, 1, n, f_) != n) throw std::runtime_error("write failed: " + path_);
  }
  std::string path_;
  std::FILE* f_ = nullptr;
  LogFileHeader h_{};
};

class EventLogReader {
 public:
  explicit EventLogReader(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("cannot open event log: " + path);
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(LogFileHeader))) {
      ::close(fd);
      throw std::runtime_error("event log too small: " + path);
    }
    size_ = static_cast<std::size_t>(st.st_size);
    void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) throw std::runtime_error("mmap failed: " + path);
    base_ = static_cast<const char*>(p);
    ::madvise(p, size_, MADV_SEQUENTIAL);
    if (std::memcmp(header().magic, LogFileHeader{}.magic, 8) != 0) {
      ::munmap(p, size_);
      throw std::runtime_error("bad event log magic: " + path);
    }
    pos_ = sizeof(LogFileHeader);
  }
  EventLogReader(EventLogReader&& o) noexcept
      : base_(std::exchange(o.base_, nullptr)), size_(o.size_), pos_(o.pos_), read_(o.read_) {}
  EventLogReader(const EventLogReader&) = delete;
  EventLogReader& operator=(const EventLogReader&) = delete;
  ~EventLogReader() { if (base_) ::munmap(const_cast<char*>(base_), size_); }

  const LogFileHeader& header() const { return *reinterpret_cast<const LogFileHeader*>(base_); }

  // Next record or nullptr at end. Throws on a truncated record rather than reading past the map.
  const MdMsg* next() {
    if (pos_ == size_) {  // a file cut exactly between records is only detectable by its count
      if (read_ != header().n_records) throw std::runtime_error("event log ends early: record count mismatch");
      return nullptr;
    }
    if (pos_ + sizeof(MsgHeader) > size_) throw std::runtime_error("truncated event log header");
    const auto* m = reinterpret_cast<const MdMsg*>(base_ + pos_);
    const std::size_t n = m->byte_size();
    if (pos_ + n > size_) throw std::runtime_error("truncated event log record");
    pos_ += n;
    ++read_;
    return m;
  }
  void rewind() { pos_ = sizeof(LogFileHeader); read_ = 0; }

 private:
  const char* base_ = nullptr;
  std::size_t size_ = 0;
  std::size_t pos_ = 0;
  std::uint64_t read_ = 0;
};

}  // namespace hft

// Starts tests/python/mock_venue.py and stops it with the test. Not a test itself.
#pragma once
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "doctest.h"

#ifndef HFT_SOURCE_DIR
#define HFT_SOURCE_DIR "."
#endif

class MockVenue {
 public:
  explicit MockVenue(std::vector<std::string> extra = {}) {
    const std::string py = std::string(HFT_SOURCE_DIR) + "/.venv/bin/python", script = std::string(HFT_SOURCE_DIR) + "/tests/python/mock_venue.py";
    if (::access(py.c_str(), X_OK) != 0) return;
    int in[2], out[2];
    if (::pipe(in) != 0 || ::pipe(out) != 0) return;
    std::vector<std::string> args = {py, script};
    args.insert(args.end(), extra.begin(), extra.end());
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(in[0], 0);
      ::dup2(out[1], 1);
      for (const int fd : {in[0], in[1], out[0], out[1]}) ::close(fd);
      ::execv(argv[0], argv.data());
      ::_exit(127);
    }
    ::close(in[0]);
    ::close(out[1]);
    stdin_ = in[1];
    std::string line;
    for (char c; ::read(out[0], &c, 1) == 1 && c != '\n';) line += c;
    ::close(out[0]);
    if (std::sscanf(line.c_str(), "{\"ws\": %d, \"http\": %d}", &ws_, &http_) != 2) ws_ = http_ = 0;
  }
  MockVenue(const MockVenue&) = delete;
  MockVenue& operator=(const MockVenue&) = delete;
  ~MockVenue() {
    if (stdin_ >= 0) ::close(stdin_);  // the mock exits on end of input
    if (pid_ > 0) ::waitpid(pid_, nullptr, 0);
  }
  bool ok() const { return ws_ != 0; }
  std::string ws(const std::string& path, const std::string& scheme = "ws", const std::string& host = "127.0.0.1") const {
    return scheme + "://" + host + ":" + std::to_string(ws_) + path;
  }
  std::string http() const { return "http://127.0.0.1:" + std::to_string(http_); }

 private:
  pid_t pid_ = -1;
  int stdin_ = -1, ws_ = 0, http_ = 0;
};

// Skips loudly: a silently passing test would claim coverage that does not exist.
#define REQUIRE_MOCK(m)                                                                                   \
  if (!(m).ok()) {                                                                                        \
    std::puts("*** SKIPPED: mock venue needs .venv/bin/python with the websockets package ***");          \
    WARN_MESSAGE(false, "SKIPPED: mock venue not available");                                             \
    return;                                                                                               \
  }

inline bool eventually(const std::function<bool()>& f, int timeout_ms = 5000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < end) {
    if (f()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return f();
}

// Private scratch directory, removed at the end of the test.
struct TempDir {
  TempDir() {
    std::string t = (std::filesystem::temp_directory_path() / "hft_net_XXXXXX").string();
    path = ::mkdtemp(t.data());
  }
  ~TempDir() { std::filesystem::remove_all(path); }
  std::string file(const std::string& name, const std::string& content, int mode = 0600) const {
    const std::string p = path + "/" + name;
    std::ofstream(p) << content;
    std::filesystem::permissions(p, static_cast<std::filesystem::perms>(mode));
    return p;
  }
  std::string path;
};

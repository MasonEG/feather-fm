// Shared by the newer core tests. Everything happens in a mkdtemp directory, with HOME and the XDG variables pointing there.
#pragma once
#include "../src/core/internal_read.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
using namespace tk;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static std::mutex qm;
static std::condition_variable qcv;
static std::deque<Fn> queue;
static const std::thread::id ui = std::this_thread::get_id();

template <class P> [[maybe_unused]] static bool pump(P until, int ms = 10000) {  // stands in for the UI loop
  auto end = Clock::now() + std::chrono::milliseconds(ms);
  while (!until()) {
    std::unique_lock l(qm);
    if (!qcv.wait_until(l, end, [] { return !queue.empty(); })) return until();
    Fn f = std::move(queue.front());
    queue.pop_front();
    l.unlock();
    f();
  }
  return true;
}
[[maybe_unused]] static void idle(int ms) { pump([] { return false; }, ms); }
static void put(const std::string& p, const std::string& s = "") { std::ofstream(p, std::ios::binary) << s; }
[[maybe_unused]] static std::string get(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}
static std::string setup() {
  char t[] = "/tmp/feather-fm-test-XXXXXX";
  if (!mkdtemp(t)) std::exit(2);
  std::string d = t;
  for (auto s : {"/home", "/config", "/data", "/sys", "/w"}) fs::create_directory(d + s);
  setenv("HOME", (d + "/home").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (d + "/config").c_str(), 1);
  setenv("XDG_DATA_HOME", (d + "/data").c_str(), 1);
  setenv("XDG_CACHE_HOME", (d + "/home/.cache").c_str(), 1);
  setenv("XDG_DATA_DIRS", (d + "/sys").c_str(), 1);
  setenv("XDG_CONFIG_DIRS", (d + "/sys").c_str(), 1);
  setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent", 1);
  setenv("GIO_USE_VFS", "local", 1);
  setenv("GIO_USE_VOLUME_MONITOR", "unix", 1);
  set_poster([](Fn f) {
    { std::lock_guard l(qm); queue.push_back(std::move(f)); }
    qcv.notify_one();
  });
  return d;
}
static int finish(const std::string& d) {
  core_shutdown();
  queue.clear();
  fs::remove_all(d);
  std::puts(failures ? "FAILED" : "ok");
  return failures != 0;
}


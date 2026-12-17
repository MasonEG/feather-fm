// Runs only inside a mkdtemp directory with HOME and the XDG variables pointing there.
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

template <class P> static bool pump(P until, int ms = 10000) {  // stands in for the UI loop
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
  char t[] = "/tmp/feather-fs-test-XXXXXX";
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
  read_shutdown();
  queue.clear();
  fs::remove_all(d);
  std::puts(failures ? "FAILED" : "ok");
  return failures != 0;
}

struct Result { std::vector<Hit> hits; bool truncated = false; int batches = 0, dones = 0; };
static Result run(const std::string& root, SearchOpts o) {
  Result r;
  search(root, o, [&](std::vector<Hit> v) {
    CHECK(std::this_thread::get_id() == ui && !r.dones);
    r.batches++;
    for (auto& h : v) r.hits.push_back(h);
  }, [&](bool t) { r.truncated = t; r.dones++; });
  CHECK(pump([&] { return r.dones > 0; }, 30000));
  return r;
}
static std::set<std::string> names(const Result& r) {
  std::set<std::string> s;
  for (auto& h : r.hits) s.insert(h.entry.name);
  return s;
}
using Set = std::set<std::string>;

int main() {
  std::string d = setup(), w = d + "/w";
  fs::create_directories(w + "/sub/deep");
  fs::create_directories(w + "/.hid");
  put(w + "/Report.txt", "nothing here");
  put(w + "/sub/report10.pdf", "one\ntwo\n   the NEEDLE is here\r\n");
  put(w + "/sub/deep/\u00c9T\u00c9.txt", "caf\u00c9 au lait\n");
  put(w + "/.hid/report.hidden", "needle");
  put(w + "/bin.dat", std::string("needle\0needle", 13));
  put(w + "/bad\xff" "report", "");
  fs::create_directory_symlink("..", w + "/sub/loop_report");
  mkfifo((w + "/pipe").c_str(), 0600);

  auto r = run(w, {"REPORT"});
  CHECK((names(r) == Set{"Report.txt", "report10.pdf", "bad\xffreport", "loop_report"}));
  CHECK(!r.truncated && r.dones == 1);
  for (auto& h : r.hits) CHECK(h.path.rfind(w + "/", 0) == 0 && basename_of(h.path) == h.entry.name);
  SearchOpts hid{"report"};
  hid.hidden = true;
  CHECK(names(run(w, hid)).count("report.hidden"));
  CHECK((names(run(w, {"*.TXT"})) == Set{"Report.txt", "\u00c9T\u00c9.txt"}));
  CHECK((names(run(w, {"report??.*"})) == Set{"report10.pdf"}));
  CHECK((names(run(w, {"?t?.txt"})) == Set{"\u00c9T\u00c9.txt"}));
  CHECK((names(run(w, {"\u00e9t\u00e9"})) == Set{"\u00c9T\u00c9.txt"}));
  CHECK(run(w, {""}).hits.empty());
  CHECK(run(d + "/missing", {"x"}).hits.empty());
  CHECK((names(run(w, {"deep"})) == Set{"deep"}));

  r = run(w, {"needle", true});
  CHECK((names(r) == Set{"report10.pdf"}));
  CHECK(r.hits.size() == 1 && r.hits[0].snippet == "3: the NEEDLE is here" && r.hits[0].entry.size > 0);
  r = run(w, {"caf\u00e9", true});
  CHECK(r.hits.size() == 1 && r.hits[0].snippet == "1: caf\u00c9 au lait");
  r = run(w, {"t*o", true});
  CHECK(names(r).count("report10.pdf"));
  put(w + "/long.log", std::string(500000, 'a') + "ZEBRA" + std::string(3000000, 'b'));
  r = run(w, {"zebra", true});
  CHECK(r.hits.size() == 1 && r.hits[0].snippet.size() < 200 && r.hits[0].snippet.find("ZEBRA") != std::string::npos);

  fs::create_directory(w + "/many");
  for (int i = 0; i < 20000; i++) put(w + "/many/m" + std::to_string(i));
  SearchOpts lim{"m"};
  lim.limit = 100;
  r = run(w + "/many", lim);
  CHECK(r.truncated && r.hits.size() == 100);
  lim.limit = 20000;
  auto t = Clock::now();
  r = run(w + "/many", lim);
  double s = std::chrono::duration<double>(Clock::now() - t).count();
  CHECK(!r.truncated && r.hits.size() == 20000 && r.batches <= int(s * 10) + 3);
  std::printf("20000 hits in %.2fs, %d batches\n", s, r.batches);

  // Cancelled from inside the first batch: nothing more arrives.
  int calls = 0;
  bool done = false;
  CancelPtr c = search(w, {"m"}, [&](std::vector<Hit>) { calls++; c->flag = true; }, [&](bool) { done = true; });
  idle(500);
  CHECK(calls == 1 && !done);
  for (int i = 0; i < 10; i++) search(w, {"a", true}, [](std::vector<Hit>) {}, [](bool) {});
  return finish(d);
}

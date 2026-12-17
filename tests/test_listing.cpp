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
  read_shutdown();
  queue.clear();
  fs::remove_all(d);
  std::puts(failures ? "FAILED" : "ok");
  return failures != 0;
}

static Entry E(const char* n, Kind k = Kind::File, uint64_t size = 0) { Entry e; e.name = n; e.kind = k; e.size = size; e.mode = 0100644; return e; }

static Entries list(const std::string& p, std::string* err = nullptr) {
  Entries r;
  bool done = false;
  list_dir(p, [&](Entries e, std::string x) { CHECK(std::this_thread::get_id() == ui); r = e; done = true; if (err) *err = x; });
  CHECK(pump([&] { return done; }));
  return r;
}
static const Entry* find(const Entries& v, const std::string& n) {
  for (auto& e : *v) if (e.name == n) return &e;
  return nullptr;
}

static void ordering() {
  Sort name;
  auto lt = [&](const char* a, const char* b) { return entry_less(E(a), E(b), name) && !entry_less(E(b), E(a), name); };
  CHECK(lt("file2", "file10"));
  CHECK(lt("File2", "file10"));
  CHECK(lt("a", "B"));
  CHECK(lt("b", "C"));
  CHECK(lt("\u00e9cole", "fable"));
  CHECK(lt("99999999999999999999999998", "99999999999999999999999999"));
  CHECK(lt("a1", "a1b"));
  CHECK(entry_less(E("z", Kind::Dir), E("a"), name));
  Sort desc{SortKey::Name, true, true};
  CHECK(entry_less(E("z", Kind::Dir), E("a"), desc));
  CHECK(entry_less(E("b"), E("a"), desc));
  CHECK(entry_less(E("a", Kind::File, 5), E("b", Kind::File, 1), Sort{SortKey::Size, true, true}));

  // Strict weak (in fact total) order over awkward names for every key and direction.
  std::vector<Entry> v;
  for (auto n : {"", "0", "00", "a0", "a00", "a0b", "a1", "A1", "a01", "a10", "a2", "\xff", "\xfe", "a\xff", "\u00e9", "e", "E", "\u00c9",
                 ".x", "x.PDF", "x.pdf", "y.txt", "z.", "\u00e92", "e10", "-", "_", "1a", "1-", "\uac01", "\uac04"})
    for (int k = 0; k < 2; k++) {
      Entry e = E(n, k ? Kind::Dir : Kind::File, std::string(n).size() % 3);
      e.mtime = std::string(n).size() % 2;
      v.push_back(e);
    }
  for (int key = 0; key < 5; key++)
    for (int bits = 0; bits < 4; bits++) {
      Sort s{SortKey(key), bool(bits & 1), bool(bits & 2)};
      size_t n = v.size();
      std::vector<std::vector<bool>> m(n, std::vector<bool>(n));
      for (size_t i = 0; i < n; i++) for (size_t j = 0; j < n; j++) m[i][j] = entry_less(v[i], v[j], s);
      bool ok = true;
      for (size_t i = 0; i < n; i++) {
        ok &= !m[i][i];
        for (size_t j = 0; j < n; j++) {
          if (v[i].name != v[j].name) ok &= m[i][j] != m[j][i];
          for (size_t k = 0; k < n; k++) {
            if (m[i][j] && m[j][k]) ok &= m[i][k];
            if (!m[i][j] && !m[j][i] && !m[j][k] && !m[k][j]) ok &= !m[i][k] && !m[k][i];
          }
        }
      }
      CHECK(ok);
    }
}

static void utils() {
  CHECK(fmt_size(0) == "0" && fmt_size(1023) == "1023" && fmt_size(1536) == "1.5K" && fmt_size(1048575) == "1.0M");
  CHECK(fmt_size(~0ull) == "16.0E");
  CHECK(fmt_mode(S_IFDIR | 01755) == "drwxr-xr-t" && fmt_mode(S_IFREG | 04644) == "-rwSr--r--");
  CHECK(fmt_time(0).size() == 16);
  CHECK(join("/", "a") == "/a" && join("/a", "b") == "/a/b" && join("/a/", "b") == "/a/b");
  CHECK(parent("/a/b") == "/a" && parent("/a") == "/" && parent("/") == "/" && parent("/a/b/") == "/a");
  CHECK(basename_of("/a/b/") == "b" && basename_of("/") == "/");
  CHECK(expand_path("~", "/x") == home_dir() && expand_path("~/q/../r", "/x") == home_dir() + "/r");
  CHECK(expand_path("..", "/a/b") == "/a" && expand_path("../../../..", "/a") == "/" && expand_path("c/./d", "/a") == "/a/c/d");
  CHECK(expand_path("file:///tmp/a%20b", "/") == "/tmp/a b" && expand_path("sftp://h/p", "/x") == "sftp://h/p");
  CHECK(expand_path("", "/x") == "/x");
  std::string raw = "/a b/\xff#%";
  CHECK(uri_to_path(path_to_uri(raw)) == raw);
  CHECK(to_utf8_display("a\xff\u00e9\xc3") == "a\uFFFD\u00e9\uFFFD");
  CHECK(to_utf8_display("\xed\xa0\x80") == "\uFFFD\uFFFD\uFFFD");  // surrogate
  CHECK(owner_name(0) == "root" && group_name(0) == "root" && owner_name(3999999999u) == "3999999999");
  CHECK(type_label(E("a.pdf")) == "PDF" && type_label(E("a", Kind::Dir)) == "DIR" && type_label(E("a", Kind::Link)) == "LINK");
  CHECK(type_label(E(".bashrc")) == "FILE" && type_label(E("v1.2")) == "FILE" && type_label(E("a.7z")) == "7Z");
  CHECK(rd::net_mount_of("/mnt/nas/x", {"/mnt", "/mnt/nas"}) == "/mnt/nas" && rd::net_mount_of("/mnt2", {"/mnt"}).empty());
}

static void listing(const std::string& d) {
  std::string w = d + "/w/list";
  fs::create_directory(w);
  put(w + "/f", "12345");
  fs::create_directory(w + "/dir");
  fs::create_symlink("dir", w + "/ld");
  fs::create_symlink("f", w + "/lf");
  fs::create_symlink("nowhere", w + "/lb");
  fs::create_symlink("loop", w + "/loop");
  put(w + "/bad\xff\xfe", "x");
  mkfifo((w + "/pipe").c_str(), 0600);
  std::string err = "?";
  auto v = list(w + "/", &err);
  CHECK(err.empty() && v->size() == 8);
  auto f = find(v, "f");
  CHECK(f && f->size == 5 && f->kind == Kind::File && f->mtime > 1600000000 && f->uid == getuid());
  auto ld = find(v, "ld"), lf = find(v, "lf"), lb = find(v, "lb"), lo = find(v, "loop"), p = find(v, "pipe");
  CHECK(ld && ld->kind == Kind::Link && ld->is_dir());
  CHECK(lf && lf->kind == Kind::Link && !lf->is_dir() && lf->size == 5);
  CHECK(lb && lb->kind == Kind::BrokenLink && lo && lo->kind == Kind::BrokenLink);
  CHECK(p && p->kind == Kind::Other && find(v, "bad\xff\xfe"));
  CHECK(find(v, "dir")->is_dir());

  v = list(w + "/missing", &err);
  CHECK(v && v->empty() && !err.empty());
  list(w + "/f", &err);
  CHECK(!err.empty());
  if (getuid() != 0) {
    chmod((w + "/dir").c_str(), 0);
    list(w + "/dir", &err);
    CHECK(!err.empty());
    chmod((w + "/dir").c_str(), 0700);
    put(w + "/dir/x");
    chmod((w + "/dir").c_str(), 0400);  // names readable, attributes not
    v = list(w + "/dir", &err);
    CHECK(err.empty() && v->size() == 1);
    chmod((w + "/dir").c_str(), 0700);
  }

  // Cancel after the result was already posted: still no callback.
  bool called = false;
  auto c = list_dir(w, [&](Entries, std::string) { called = true; });
  for (int i = 0; i < 500; i++) {
    { std::lock_guard l(qm); if (!queue.empty()) break; }
    usleep(10000);
  }
  c->flag = true;
  idle(100);
  CHECK(!called);

  // The callback object itself must die on this thread.
  struct Probe { ~Probe() { if (std::this_thread::get_id() != ui) std::abort(); } };
  for (int i = 0; i < 50; i++) {
    auto pr = std::make_shared<Probe>();
    auto cc = list_dir(w, [pr](Entries, std::string) {});
    if (i % 2) cc->flag = true;
  }
  idle(200);
}

static void big(const std::string& d) {
  std::string w = d + "/w/big";
  fs::create_directory(w);
  const int n = 100000;
  int dfd = open(w.c_str(), O_RDONLY | O_DIRECTORY);
  for (int i = 0; i < n; i++) close(openat(dfd, ("file" + std::to_string(i)).c_str(), O_CREAT | O_WRONLY, 0644));
  close(dfd);
  auto t = Clock::now();
  auto v = list(w);
  double s = std::chrono::duration<double>(Clock::now() - t).count();
  CHECK(v->size() == size_t(n));
  t = Clock::now();
  std::sort(v->begin(), v->end(), [](auto& a, auto& b) { return entry_less(a, b, {}); });
  double so = std::chrono::duration<double>(Clock::now() - t).count();
  CHECK((*v)[10].name == "file10" && v->back().name == "file99999");
  std::printf("100k entries: list %.3fs, sort %.3fs, sizeof(Entry)=%zu\n", s, so, sizeof(Entry));
  CHECK(s < 3);  // generous: sanitizer builds
  auto c = list_dir(w, [](Entries, std::string) { CHECK(false); });
  c->flag = true;
  idle(300);
}

static void stuck_workers(const std::string& d) {
  auto release = std::make_shared<std::atomic<bool>>(false);
  for (int i = 0; i < 5; i++) rd::submit(rd::Lane::Quick, "/", [release] { while (!*release) usleep(5000); });
  bool done = false;
  auto t = Clock::now();
  list_dir(d, [&](Entries, std::string) { done = true; });
  CHECK(pump([&] { return done; }, 5000));
  std::printf("listing with 5 stuck workers: %.2fs\n", std::chrono::duration<double>(Clock::now() - t).count());
  *release = true;
}

static void watching(const std::string& d) {
  std::string w = d + "/w/watch";
  fs::create_directory(w);
  idle(50);
  int a = 0, b = 0;
  auto wa = watch_dir(w, [&] { CHECK(std::this_thread::get_id() == ui); a++; });
  auto wb = watch_dir(w, [&] { b++; });
  idle(500);
  a = b = 0;
  for (int i = 0; i < 50; i++) put(w + "/n" + std::to_string(i), "x");
  auto t = Clock::now();
  CHECK(pump([&] { return a && b; }, 3000));
  CHECK(Clock::now() - t > std::chrono::milliseconds(80));
  idle(400);
  CHECK(a <= 3);  // coalesced
  // Destroy one with its callback already queued; the other keeps working.
  put(w + "/again");
  usleep(400000);
  wa.reset();
  a = b = 0;
  idle(300);
  CHECK(a == 0 && b == 1);
  // Destroying the watch inside its own callback.
  std::unique_ptr<Watch> self;
  bool hit = false;
  self = watch_dir(w, [&] { hit = true; self.reset(); });
  idle(300);
  put(w + "/third");
  CHECK(pump([&] { return hit; }, 3000));
  // Deleting the folder notifies, and so does recreating plus changing it.
  b = 0;
  fs::remove_all(w);
  CHECK(pump([&] { return b > 0; }, 3000));
  for (int i = 0; i < 200; i++) { auto x = watch_dir(d + "/w", [] {}); }
  auto missing = watch_dir(d + "/nope", [] {});
  idle(300);
}

int main() {
  std::string d = setup();
  ordering();
  utils();
  listing(d);
  big(d);
  stuck_workers(d);
  watching(d);
  // Shutdown with work outstanding.
  for (int i = 0; i < 20; i++) list_dir(d + "/w/big", [](Entries, std::string) {});
  auto w = watch_dir(d, [] {});
  return finish(d);
}

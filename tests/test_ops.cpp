// Also provides the harness for test_trash/test_archive/test_undo (they define TK_HARNESS_ONLY and include this file).
#include "../src/core/internal_ops.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/resource.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>
namespace fs = std::filesystem;
using namespace tk;
using S = std::string;

// GLib 2.80 leaks two strings when g_file_trash() fails.
extern "C" const char* __lsan_default_suppressions() { return "leak:libgio-2.0.so\n"; }
extern "C" const char* __lsan_default_options() { return "print_suppressions=0"; }

static int fails = 0;
#define CHECK(x) do { if (!(x)) { fails++; fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #x); } } while (0)
static S T;                                                // private temp dir; everything happens below it
static std::mutex qm; static std::condition_variable qc; static std::deque<Fn> q;
static std::function<ConflictAnswer(const ConflictInfo&)> on_conflict;
static int asked = 0; static std::vector<OpStatus> prog;

static bool pump(std::function<bool()> until, int ms = 20000) {
  auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (!until()) {
    std::unique_lock l(qm);
    if (!qc.wait_until(l, end, [] { return !q.empty(); })) return false;
    Fn f = std::move(q.front()); q.pop_front(); l.unlock(); f();
  }
  return true;
}
struct R { OpStatus st; bool done = false; uint64_t id = 0; };
template <class F> static OpStatus run(F start) {
  auto r = std::make_shared<R>();
  start([r](const OpStatus& s) { r->st = s; r->done = true; });
  if (!pump([&] { return r->done; })) { fprintf(stderr, "operation timed out\n"); _exit(3); }
  return r->st;
}
static void show(const OpStatus& s) { for (auto& e : s.errors) fprintf(stderr, "   %s\n", e.c_str()); }
static bool good(const OpStatus& s) { if (s.state != OpState::Done) show(s); return s.state == OpState::Done && s.errors.empty(); }
static void put(const S& p, const S& t) { fs::create_directories(fs::path(p).parent_path()); std::ofstream(p, std::ios::binary) << t; }
static S get(const S& p) { std::ifstream f(p, std::ios::binary); if (!f) return "<missing>"; std::stringstream s; s << f.rdbuf(); return s.str(); }
static bool there(const S& p) { struct stat st; return lstat(p.c_str(), &st) == 0; }
static struct stat ls(const S& p) { struct stat st{}; lstat(p.c_str(), &st); return st; }
static size_t count(const S& d) { size_t n = 0; std::error_code e; for (auto& x : fs::directory_iterator(d, e)) { (void)x; n++; } return n; }
static bool no_temp(const S& d) { for (auto& x : fs::recursive_directory_iterator(d)) if (x.path().filename().string().rfind(".feather-fm-", 0) == 0) return false; return true; }
static S dir(const S& n) { S p = T + "/" + n; fs::create_directories(p); return p; }
static S trash_dir() { return T + "/data/Trash"; }

static void harness_init() {
  const char* base = getenv("TMPDIR"); S t = S(base && *base ? base : "/tmp") + "/feather-fm-test-XXXXXX";
  if (!mkdtemp(t.data())) { perror("mkdtemp"); _exit(2); }
  char* rp = realpath(t.c_str(), nullptr); T = rp; free(rp);
  fs::create_directories(T + "/home"); fs::create_directories(T + "/data");
  setenv("HOME", (T + "/home").c_str(), 1); setenv("XDG_DATA_HOME", (T + "/data").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (T + "/config").c_str(), 1); setenv("XDG_CACHE_HOME", (T + "/cache").c_str(), 1);
  setenv("GIO_USE_VFS", "local", 1); setenv("GIO_USE_VOLUME_MONITOR", "unix", 1);
  opsi::g_home_trash_only = true;
  auto roots = opsi::trash_roots(false);                   // never go near the real trash
  if (roots.size() != 1 || roots[0].dir != trash_dir()) { fprintf(stderr, "trash resolves outside the test dir, aborting\n"); _exit(2); }
  set_poster([](Fn f) { std::lock_guard l(qm); q.push_back(std::move(f)); qc.notify_all(); });
  OpHooks h;
  h.progress = [](const OpStatus& s) { prog.push_back(s); };
  h.conflict = [](ConflictInfo i, std::function<void(ConflictAnswer)> reply) { asked++; if (on_conflict) reply(on_conflict(i)); else reply({Conflict::Skip, false}); };
  ops_set_hooks(h);
}
static int harness_end(const char* name) {
  core_shutdown();
  { std::lock_guard l(qm); q.clear(); }
  opsi::Fd d(::open(T.c_str(), O_RDONLY | O_DIRECTORY));
  std::error_code e; 
  for (auto& x : fs::recursive_directory_iterator(T, fs::directory_options::skip_permission_denied, e)) if (x.is_directory() && !x.is_symlink()) chmod(x.path().c_str(), 0700);
  if (T.find("/feather-fm-test-") != S::npos) fs::remove_all(T, e);
  fprintf(stderr, "%s: %s\n", name, fails ? "FAILED" : "ok");
  return fails ? 1 : 0;
}
static void answer(Conflict c, bool all = false) { asked = 0; on_conflict = [=](const ConflictInfo&) { return ConflictAnswer{c, all}; }; }

#ifndef TK_HARNESS_ONLY
static S big(size_t n) { S s(n, 0); uint32_t x = 1; for (auto& c : s) { x = x * 1664525 + 1013904223; c = char(x >> 24); } return s; }

static void t_copy() {
  S a = dir("copy/a"), b = dir("copy/b");
  S data = big(3000000);
  put(a + "/f.bin", data); put(a + "/empty", "");
  chmod((a + "/f.bin").c_str(), 0640);
  timespec ts[2] = {{1000, 0}, {1234567, 890000000}}; utimensat(AT_FDCWD, (a + "/f.bin").c_str(), ts, 0);
  bool xa = setxattr((a + "/f.bin").c_str(), "user.t", "v", 1, 0) == 0;
  put(a + "/d/sub/x.txt", "x"); fs::create_symlink("/etc/passwd", a + "/d/link"); fs::create_symlink("nowhere", a + "/d/broken");
  mkfifo((a + "/d/pipe").c_str(), 0600); chmod((a + "/d/sub").c_str(), 0555);
  auto s = run([&](OpDone d) { op_copy({a + "/f.bin", a + "/empty", a + "/d/"}, b, d); });
  CHECK(good(s)); CHECK(s.results.size() == 3); CHECK(s.bytes_done == s.bytes_total); CHECK(s.files_done == s.files_total);
  CHECK(get(b + "/f.bin") == data); CHECK(get(b + "/empty").empty());
  auto st = ls(b + "/f.bin"); CHECK((st.st_mode & 07777) == 0640); CHECK(st.st_mtim.tv_sec == 1234567 && st.st_mtim.tv_nsec == 890000000);
  char v[4]; if (xa) CHECK(getxattr((b + "/f.bin").c_str(), "user.t", v, 4) == 1);
  CHECK(fs::read_symlink(b + "/d/link") == "/etc/passwd"); CHECK(fs::read_symlink(b + "/d/broken") == "nowhere");
  CHECK(S_ISFIFO(ls(b + "/d/pipe").st_mode)); CHECK((ls(b + "/d/sub").st_mode & 0777) == 0555); CHECK(get(b + "/d/sub/x.txt") == "x");
  CHECK(no_temp(b)); CHECK(get(a + "/f.bin") == data);
  // same folder: numbered copies
  for (int i = 0; i < 3; i++) CHECK(good(run([&](OpDone d) { op_copy({a + "/f.bin"}, a, d); })));
  CHECK(there(a + "/f (copy).bin") && there(a + "/f (copy 2).bin") && there(a + "/f (copy 3).bin"));
  CHECK(good(run([&](OpDone d) { op_copy({a + "/d"}, a, d); }))); CHECK(there(a + "/d (copy)/sub/x.txt"));
  // sparse files stay sparse
  { int fd = open((a + "/sparse").c_str(), O_CREAT | O_RDWR, 0600); CHECK(pwrite(fd, "end", 3, 200 << 20) == 3); CHECK(ftruncate(fd, 300 << 20) == 0); close(fd); }
  CHECK(good(run([&](OpDone d) { op_copy({a + "/sparse"}, b, d); })));
  CHECK(ls(b + "/sparse").st_size == 300 << 20); CHECK(ls(b + "/sparse").st_blocks < 10000);
  { int fd = open((b + "/sparse").c_str(), O_RDONLY); char e[4] = {}; CHECK(pread(fd, e, 3, 200 << 20) == 3 && !strcmp(e, "end")); close(fd); }
  // files that report size 0
  CHECK(good(run([&](OpDone d) { op_copy({"/proc/version"}, b, d); }))); CHECK(get(b + "/version") == get("/proc/version"));
  // missing source and unreadable file do not stop the rest
  put(a + "/secret", "s"); chmod((a + "/secret").c_str(), 0);
  s = run([&](OpDone d) { op_copy({a + "/nope", a + "/secret", a + "/empty"}, dir("copy/c"), d); });
  CHECK(s.state == OpState::Failed); CHECK(s.errors.size() == 2); CHECK(there(T + "/copy/c/empty")); CHECK(count(T + "/copy/c") == 1);
  using opsi::copy_name;
  CHECK(copy_name("a.tar.gz", false, 1) == "a (copy).tar.gz"); CHECK(copy_name("a (copy).txt", false, 2) == "a (copy 2).txt");
  CHECK(copy_name(".bashrc", false, 1) == ".bashrc (copy)"); CHECK(copy_name("v1.2", true, 1) == "v1.2 (copy)"); CHECK(copy_name(S(250, 'a') + ".txt", false, 1).size() <= 255);
}
static void t_conflicts() {
  S a = dir("conf/a"), b = dir("conf/b");
  put(a + "/f", "new"); put(b + "/f", "old");
  auto cp = [&](bool mv = false) { return run([&](OpDone d) { mv ? op_move({a + "/f"}, b, d) : op_copy({a + "/f"}, b, d); }); };
  answer(Conflict::Skip); CHECK(good(cp())); CHECK(asked == 1); CHECK(get(b + "/f") == "old");
  answer(Conflict::KeepBoth); CHECK(good(cp())); CHECK(get(b + "/f (copy)") == "new"); CHECK(get(b + "/f") == "old");
  answer(Conflict::CancelAll); CHECK(cp().state == OpState::Cancelled); CHECK(get(b + "/f") == "old");
  answer(Conflict::Replace); CHECK(good(cp())); CHECK(get(b + "/f") == "new"); CHECK(get(trash_dir() + "/files/f") == "old");
  // the destination is a link: replaced, never written through
  put(T + "/conf/victim", "victim"); fs::remove(b + "/f"); fs::create_symlink(T + "/conf/victim", b + "/f");
  CHECK(good(cp())); CHECK(get(T + "/conf/victim") == "victim"); CHECK(S_ISREG(ls(b + "/f").st_mode));
  // hard link of the same file: no truncation, no question
  fs::remove(b + "/f"); fs::create_hard_link(a + "/f", b + "/f"); asked = 0; CHECK(good(cp())); CHECK(asked == 0); CHECK(get(a + "/f") == "new");
  // the same folder through a link
  fs::create_directory_symlink(a, T + "/conf/alias");
  CHECK(good(run([&](OpDone d) { op_move({a + "/f"}, T + "/conf/alias", d); }))); CHECK(get(a + "/f") == "new"); CHECK(count(a) == 1);
  // merge with apply to all
  S m = dir("conf/m"), n = dir("conf/n");
  for (auto k : {"1", "2", "3"}) { put(m + "/d/" + k, "new"); put(n + "/d/" + k, "old"); }
  put(m + "/d/in/fresh", "new"); put(m + "/d/in2/q", "new"); put(n + "/d/in/kept", "old"); put(n + "/d/only", "old");
  int dirs = 0, files = 0;
  on_conflict = [&](const ConflictInfo& i) { if (i.src_entry.kind == Kind::Dir) { dirs++; return ConflictAnswer{Conflict::Merge, true}; } files++; return ConflictAnswer{Conflict::Skip, true}; };
  CHECK(good(run([&](OpDone d) { op_copy({m + "/d"}, n, d); })));
  CHECK(dirs == 1 && files == 1); CHECK(get(n + "/d/1") == "old" && get(n + "/d/3") == "old" && get(n + "/d/in/fresh") == "new" && get(n + "/d/only") == "old" && get(n + "/d/in2/q") == "new");
  // merging move keeps what was skipped
  CHECK(good(run([&](OpDone d) { op_move({m + "/d"}, n, d); }))); CHECK(get(m + "/d/1") == "new"); CHECK(!there(m + "/d/in2") || there(m + "/d/in2/q"));
  // replace a folder that contains the source
  S o = dir("conf/o"); put(o + "/x/x/data", "d"); answer(Conflict::Replace);
  auto s = run([&](OpDone d) { op_move({o + "/x/x"}, o, d); }); CHECK(s.state == OpState::Failed); CHECK(get(o + "/x/x/data") == "d");
  on_conflict = nullptr; CHECK(no_temp(T + "/conf"));
}
static void t_into_self() {
  S a = dir("self/a"); put(a + "/b/f", "f"); fs::create_directory_symlink(a + "/b", T + "/self/ln");
  for (S to : {a, a + "/b", T + "/self/ln"}) for (bool mv : {false, true}) {
    auto s = run([&](OpDone d) { mv ? op_move({a}, to, d) : op_copy({a}, to, d); }); CHECK(s.state == OpState::Failed);
  }
  CHECK(count(a) == 1 && count(a + "/b") == 1); CHECK(get(a + "/b/f") == "f");
}
static void t_move() {
  S a = dir("move/a"), b = dir("move/b"); put(a + "/f", "1"); put(a + "/d/g", "2"); put(b + "/f", "old");
  uint64_t ino = ls(a + "/d").st_ino; answer(Conflict::Replace);
  CHECK(good(run([&](OpDone d) { op_move({a + "/f", a + "/d"}, b, d); })));
  CHECK(get(b + "/f") == "1" && get(b + "/d/g") == "2" && ls(b + "/d").st_ino == ino); CHECK(count(a) == 0); on_conflict = nullptr;
  auto s = run([&](OpDone d) { op_move({T + "/home"}, b, d); }); CHECK(s.state == OpState::Failed); CHECK(there(T + "/home"));
}
static void t_cross() {                                    // /dev/shm is another filesystem, without a usable trash
  S o = "/dev/shm/feather-fm-test-XXXXXX";
  if (!mkdtemp(o.data())) { fprintf(stderr, "no /dev/shm, cross device tests skipped\n"); return; }
  if (ls(o).st_dev == ls(T).st_dev) { rmdir(o.c_str()); fprintf(stderr, "cross device tests skipped\n"); return; }
  S a = dir("cross/a"); S data = big(2000000); put(a + "/d/f", data); put(a + "/d/s/g", "g"); fs::create_symlink("f", a + "/d/l"); chmod((a + "/d/s").c_str(), 0750);
  CHECK(good(run([&](OpDone d) { op_move({a + "/d"}, o, d); }))); CHECK(get(o + "/d/f") == data && get(o + "/d/s/g") == "g" && !there(a + "/d")); CHECK((ls(o + "/d/s").st_mode & 0777) == 0750);
  CHECK(can_undo()); CHECK(good(run([&](OpDone d) { undo(d); }))); CHECK(get(a + "/d/f") == data); CHECK(!there(o + "/d"));
  // one unreadable file: the whole item stays
  put(a + "/d/secret", "s"); chmod((a + "/d/secret").c_str(), 0);
  auto s = run([&](OpDone d) { op_move({a + "/d"}, o, d); }); CHECK(s.state == OpState::Failed); CHECK(get(a + "/d/f") == data); CHECK(count(o) == 0);
  // trash is unavailable there: error, never deletion
  put(o + "/keep", "k"); s = run([&](OpDone d) { op_trash({o + "/keep"}, d); }); CHECK(s.state == OpState::Failed); CHECK(get(o + "/keep") == "k");
  // replacing without a trash: files atomically, folders refused
  put(a + "/keep", "new"); answer(Conflict::Replace); CHECK(good(run([&](OpDone d) { op_copy({a + "/keep"}, o, d); }))); CHECK(get(o + "/keep") == "new");
  put(a + "/dd/x", "new"); put(o + "/dd/y", "old"); s = run([&](OpDone d) { op_copy({a + "/dd"}, o, d); }); CHECK(s.state == OpState::Failed); CHECK(get(o + "/dd/y") == "old" && !there(o + "/dd/x")); CHECK(no_temp(o));
  s = run([&](OpDone d) { op_move({a + "/dd"}, o, d); }); CHECK(s.state == OpState::Failed); CHECK(get(a + "/dd/x") == "new"); on_conflict = nullptr;
  // undo of a copy cannot trash there either: the copy stays
  CHECK(good(run([&](OpDone d) { op_mkfile(o, "made", d); }))); s = run([&](OpDone d) { undo(d); }); CHECK(s.state == OpState::Failed); CHECK(there(o + "/made"));
  std::error_code e; fs::remove_all(o, e);
}
static void t_cancel() {
  S a = dir("cancel/a"), b = dir("cancel/b"); put(a + "/d/one", "1");
  for (int i = 0; i < 300; i++) put(a + "/d/n" + std::to_string(i), big(200000));
  put(b + "/d/one", "old"); answer(Conflict::Replace);
  auto r = std::make_shared<R>();
  r->id = op_copy({a + "/d"}, b, [r](const OpStatus& s) { r->st = s; r->done = true; });
  pump([&] { return asked > 0; });
  for (bool partial = false; !partial && !ops_active().empty();) { std::error_code e; for (auto& x : fs::directory_iterator(b, e)) partial |= x.path().filename().string().rfind(".feather-fm-", 0) == 0 && count(x.path()) > 5; }
  op_cancel(r->id); CHECK(pump([&] { return r->done; }));
  if (r->st.state != OpState::Cancelled) fprintf(stderr, "note: copy finished before the cancel\n"); else { CHECK(get(b + "/d/one") == "old"); CHECK(count(b + "/d") == 1); }
  CHECK(no_temp(b)); CHECK(count(b) == 1);
  // pause holds the op, resume finishes it
  r = std::make_shared<R>(); on_conflict = nullptr;
  r->id = op_copy({a + "/d"}, dir("cancel/p"), [r](const OpStatus& s) { r->st = s; r->done = true; }); op_pause(r->id, true);
  CHECK(pump([&] { for (auto& s : ops_active()) if (s.id == r->id && s.state == OpState::Paused) return true; return false; }));
  CHECK(!pump([&] { return r->done; }, 200));
  op_pause(r->id, false); CHECK(pump([&] { return r->done; })); CHECK(good(r->st)); CHECK(count(T + "/cancel/p/d") == 301);
  // cancel while paused
  r = std::make_shared<R>(); r->id = op_copy({a + "/d"}, dir("cancel/q"), [r](const OpStatus& s) { r->st = s; r->done = true; }); op_pause(r->id, true);
  op_cancel(r->id); CHECK(pump([&] { return r->done; })); CHECK(r->st.state == OpState::Cancelled); CHECK(count(T + "/cancel/q") == 0);
  // throttling: at most ~10/s plus state changes
  size_t n = prog.size(); auto t0 = std::chrono::steady_clock::now();
  run([&](OpDone d) { op_copy({a + "/d"}, dir("cancel/r"), d); });
  double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); CHECK(double(prog.size() - n) <= sec * 10 + 3);
  CHECK(prog.back().state == OpState::Done); CHECK(ops_active().empty());
}
static void t_write_error() {                              // a write failing half way
  S a = dir("werr/a"), b = dir("werr/b"); put(a + "/f", big(4000000)); put(b + "/f", "old"); answer(Conflict::Replace);
  signal(SIGXFSZ, SIG_IGN); rlimit o, l; getrlimit(RLIMIT_FSIZE, &o); l = o; l.rlim_cur = 1000000; setrlimit(RLIMIT_FSIZE, &l);
  auto s = run([&](OpDone d) { op_copy({a + "/f"}, b, d); });
  auto z = run([&](OpDone d) { op_compress({a + "/f"}, b + "/f.zip", d); });
  setrlimit(RLIMIT_FSIZE, &o);
  CHECK(s.state == OpState::Failed); CHECK(z.state == OpState::Failed); CHECK(get(b + "/f") == "old"); CHECK(count(b) == 1); on_conflict = nullptr;
}
static void t_delete() {
  S a = dir("del"); put(a + "/keep/x", "x"); put(a + "/d/e/f", "f"); fs::create_directory_symlink(a + "/keep", a + "/d/link"); fs::create_directory_symlink(a + "/keep", a + "/top");
  CHECK(good(run([&](OpDone d) { op_delete_permanently({a + "/d", a + "/top/"}, d); }))); CHECK(!there(a + "/d") && !there(a + "/top")); CHECK(get(a + "/keep/x") == "x");
  // only harmless, guarded paths here: the temp home and its parents
  for (S p : {T + "/home", T + "/home/", T + "/home/.", T + "/home/..", T, S("relative"), S("")}) {
    auto s = run([&](OpDone d) { op_delete_permanently({p}, d); }); CHECK(s.state == OpState::Failed);
    s = run([&](OpDone d) { op_trash({p}, d); }); CHECK(s.state == OpState::Failed);
  }
  CHECK(there(T + "/home")); CHECK(get(a + "/keep/x") == "x");
  struct stat root; stat("/", &root); CHECK(opsi::is_protected(root));
  S tr, why; CHECK(!opsi::trash_path("/", tr, why));
}
static void t_rename() {
  S a = dir("ren"); for (S k : {"a", "b", "c", "d"}) put(a + "/" + k, k);
  auto rn = [&](std::vector<std::pair<S, S>> v) { for (auto& p : v) p.first = a + "/" + p.first; return run([&](OpDone d) { op_rename(v, d); }); };
  CHECK(good(rn({{"a", "b"}, {"b", "c"}, {"c", "a"}}))); CHECK(get(a + "/b") == "a" && get(a + "/c") == "b" && get(a + "/a") == "c");
  CHECK(good(run([&](OpDone d) { undo(d); }))); CHECK(get(a + "/a") == "a" && get(a + "/b") == "b" && get(a + "/c") == "c");
  CHECK(good(run([&](OpDone d) { redo(d); }))); CHECK(get(a + "/b") == "a"); CHECK(good(run([&](OpDone d) { undo(d); })));
  for (auto v : std::vector<std::vector<std::pair<S, S>>>{{{"a", "x"}, {"b", "d"}}, {{"a", "x"}, {"b", "x"}}, {{"a", "x"}, {"b", "y/z"}}, {{"a", "x"}, {"b", ""}}, {{"a", "x"}, {"b", ".."}}, {{"a", "x"}, {"zz", "y"}}, {{"a", "x"}, {"a", "y"}}, {{"a", S(300, 'x')}}}) {
    CHECK(rn(v).state == OpState::Failed); CHECK(get(a + "/a") == "a" && get(a + "/b") == "b" && get(a + "/d") == "d" && count(a) == 4);
  }
  CHECK(good(rn({{"a", "A"}}))); CHECK(good(rn({{"A", "a"}}))); CHECK(good(rn({{"a", "a"}})));
  fs::create_directory(a + "/ro"); put(a + "/ro/q", "q"); chmod((a + "/ro").c_str(), 0555);      // second rename fails: first is rolled back
  CHECK(rn({{"a", "x"}, {"ro/q", "r"}}).state == OpState::Failed); CHECK(get(a + "/a") == "a"); CHECK(get(a + "/ro/q") == "q"); CHECK(no_temp(a)); chmod((a + "/ro").c_str(), 0755);
}
static void t_misc() {
  S a = dir("misc");
  CHECK(good(run([&](OpDone d) { op_mkdir(a, "new", d); }))); CHECK(fs::is_directory(a + "/new")); CHECK(run([&](OpDone d) { op_mkdir(a, "new", d); }).state == OpState::Failed);
  CHECK(good(run([&](OpDone d) { op_mkfile(a, "file", d); }))); put(a + "/file", "content"); CHECK(run([&](OpDone d) { op_mkfile(a, "file", d); }).state == OpState::Failed); CHECK(get(a + "/file") == "content");
  for (S n : {"../x", "", ".", "a/b"}) CHECK(run([&](OpDone d) { op_mkfile(a, n, d); }).state == OpState::Failed);
  CHECK(good(run([&](OpDone d) { op_link({a + "/file"}, a, d); }))); CHECK(fs::read_symlink(a + "/file (link)") == a + "/file");
  put(a + "/t/s/run", "r"); put(a + "/t/s/doc", "d"); chmod((a + "/t/s/run").c_str(), 0700); chmod((a + "/t/s/doc").c_str(), 0600); put(a + "/outside", "o"); chmod((a + "/outside").c_str(), 0600); fs::create_symlink(a + "/outside", a + "/t/out");
  CHECK(good(run([&](OpDone d) { op_chmod({a + "/t"}, 0755, true, d); }))); auto m = [&](const S& p) { return ls(a + p).st_mode & 07777; };
  CHECK(m("/t") == 0755 && m("/t/s/run") == 0755 && m("/t/s/doc") == 0644 && m("/outside") == 0600);
  CHECK(good(run([&](OpDone d) { op_chmod({a + "/t"}, 0600, true, d); }))); CHECK(m("/t/s") == 0700 && m("/t/s/doc") == 0600);
  CHECK(good(run([&](OpDone d) { undo(d); }))); CHECK(m("/t/s/run") == 0755 && m("/t") == 0755);
  CHECK(good(run([&](OpDone d) { op_chmod({a + "/file"}, 04711, false, d); }))); CHECK(m("/file") == 04711);
  CHECK(run([&](OpDone d) { op_chmod({a + "/t/out"}, 0777, false, d); }).state == OpState::Failed); CHECK(m("/outside") == 0600);
  bool fin = false; TreeSize z; tree_size({a + "/t", a + "/file"}, [&](TreeSize t, bool f) { z = t; fin = f; }); CHECK(pump([&] { return fin; }));
  CHECK(z.dirs == 2 && z.files == 4); CHECK(z.bytes == 2 + 7 + (a + "/outside").size());
  auto c = tree_size({"/usr"}, [&](TreeSize, bool) { CHECK(!"callback after cancel"); }); c->flag = true; pump([] { return false; }, 100);
}
static void t_parallel_and_shutdown() {
  S a = dir("par/a"); for (int i = 0; i < 40; i++) put(a + "/d/" + std::to_string(i), big(100000));
  int done = 0; std::vector<S> outs;
  for (int i = 0; i < 12; i++) { outs.push_back(dir("par/o" + std::to_string(i))); op_copy({a + "/d"}, outs.back(), [&](const OpStatus& s) { CHECK(good(s)); done++; }); }
  size_t running = 0; for (auto& s : ops_active()) running += s.state == OpState::Running; CHECK(running <= 2);
  CHECK(pump([&] { return done == 12; })); for (auto& o : outs) CHECK(count(o + "/d") == 40);
  // same destination from two ops at once: both survive
  done = 0; S t = dir("par/t"); on_conflict = [](const ConflictInfo&) { return ConflictAnswer{Conflict::KeepBoth, false}; };
  for (int i = 0; i < 2; i++) op_copy({a + "/d"}, t, [&](const OpStatus& s) { CHECK(good(s)); done++; });
  CHECK(pump([&] { return done == 2; })); CHECK(count(t) == 2); CHECK(no_temp(t));
  // shutdown while waiting for an answer that never comes, while paused, and with a full queue
  put(T + "/par/w/f", "old"); put(T + "/par/src/f", "new"); std::vector<std::function<void(ConflictAnswer)>> kept; bool waiting = false;
  OpHooks h; h.conflict = [&](ConflictInfo, std::function<void(ConflictAnswer)> r) { kept.push_back(r); waiting = true; }; ops_set_hooks(h);
  bool cancelled = false; auto w = op_copy({T + "/par/src/f"}, T + "/par/w", [&](const OpStatus& s) { cancelled = s.state == OpState::Cancelled; });
  CHECK(pump([&] { return waiting; })); op_cancel(w); CHECK(pump([&] { return cancelled; })); kept[0]({Conflict::Replace, true}); CHECK(get(T + "/par/w/f") == "old");
  waiting = false; op_copy({T + "/par/src/f"}, T + "/par/w"); CHECK(pump([&] { return waiting; }));
  op_pause(op_copy({a + "/d"}, dir("par/x")), true); for (int i = 0; i < 6; i++) op_copy({a + "/d"}, dir("par/y"));
  tree_size({"/usr"}, nullptr); list_trash(nullptr);
  auto t0 = std::chrono::steady_clock::now(); core_shutdown(); CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
  CHECK(ops_active().empty()); CHECK(get(T + "/par/w/f") == "old"); CHECK(no_temp(T + "/par")); CHECK(!can_undo());
  bool late = false; op_mkdir(a, "late", [&](const OpStatus& s) { late = s.state == OpState::Cancelled; }); CHECK(pump([&] { return late; })); CHECK(!there(a + "/late"));
}
int main() {
  harness_init();
  t_copy(); t_conflicts(); t_into_self(); t_move(); t_cross(); t_cancel(); t_write_error(); t_delete(); t_rename(); t_misc(); t_parallel_and_shutdown();
  return harness_end("test_ops");
}
#endif

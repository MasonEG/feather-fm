#include "internal_ops.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <linux/fs.h>
#include <pwd.h>
#include <random>
#include <set>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>

namespace tk { void read_shutdown(); }   // core/internal_read.h

namespace tk::opsi {
using Clock = std::chrono::steady_clock;

// ===================================================================== scheduler
struct Op : std::enable_shared_from_this<Op> {
  uint64_t id = 0; Spec spec;
  std::atomic<bool> cancel{false};
  bool slot = false, started = false;       // guarded by G::m
  std::mutex m; std::condition_variable cv;
  // guarded by m
  OpStatus st; bool paused = false;
  uint64_t ask_id = 0; std::optional<ConflictAnswer> answer;
  Clock::time_point last_emit{}, rate_t{}; uint64_t rate_b = 0;
  std::atomic<bool> in_flight{false};       // a progress post the ui has not consumed yet
};
using OpPtr = std::shared_ptr<Op>;

namespace {
struct G {
  std::mutex m;
  std::shared_ptr<const OpHooks> hooks = std::make_shared<OpHooks>();
  std::deque<OpPtr> queue; std::vector<OpPtr> active;      // active includes queued ones
  std::vector<std::thread> finished; std::map<uint64_t, std::thread> threads;
  struct Bg { std::thread t; CancelPtr c; std::shared_ptr<std::atomic<bool>> over; };
  std::vector<Bg> bg;
  int slow = 0, quick = 0; bool serial = false, down = false;
  uint64_t next = 1;
  std::condition_variable exited;
};
G& g() { static G* s = new G; return *s; }                 // leaked: workers may outlive static destructors
constexpr int kMaxSlow = 2, kMaxQuick = 4;

// must: state changes and the final status are never coalesced away
void post_progress(const OpPtr& op, const OpStatus& st, bool must) {
  if (op->in_flight.exchange(true) && !must) return;
  post([op, st] {
    op->in_flight = false;
    std::shared_ptr<const OpHooks> h;
    { std::lock_guard l(g().m); h = g().hooks; }
    if (h->progress) h->progress(st);
  });
}
void emit(Op& op, std::unique_lock<std::mutex>& l, bool force) {   // l holds op.m
  auto now = Clock::now();
  auto dt = std::chrono::duration<double>(now - op.last_emit).count();
  if (!force && dt < 0.1) return;
  double rt = std::chrono::duration<double>(now - op.rate_t).count();
  if (rt >= 0.1) {
    double r = double(op.st.bytes_done - std::min(op.rate_b, op.st.bytes_done)) / rt;
    op.st.bytes_per_sec = op.st.bytes_per_sec > 0 ? op.st.bytes_per_sec * 0.8 + r * 0.2 : r;
    op.rate_t = now; op.rate_b = op.st.bytes_done;
  }
  op.last_emit = now;
  OpStatus s = op.st;
  l.unlock(); post_progress(op.shared_from_this(), s, force); l.lock();
}
void schedule();
void set_slot(Op& op, bool on) {
  {
    std::lock_guard l(g().m);
    if (op.slot == on) return;
    op.slot = on; (op.spec.quick ? g().quick : g().slow) += on ? 1 : -1;
  }
  if (!on) schedule();                      // a paused or waiting op lets the next one run
}
void finish(const OpPtr& op, std::vector<Step> steps, OpState state) {
  Record r; r.kind = op->spec.kind; r.label = op->spec.mode == Mode::Normal ? op->spec.label : op->spec.rec.label;
  r.steps = std::move(steps);
  OpStatus s;
  { std::lock_guard l(op->m); op->st.state = state; op->st.bytes_per_sec = 0; op->st.current.clear(); s = op->st; }
  undo_push(op->spec.mode, std::move(r));
  {
    std::lock_guard l(g().m);
    std::erase(g().active, op);
    if (op->slot) { op->slot = false; (op->spec.quick ? g().quick : g().slow)--; }
    if (op->started && op->spec.mode != Mode::Normal) g().serial = false;
  }
  post_progress(op, s, true);
  if (op->spec.done) post([d = std::move(op->spec.done), s] { d(s); });   // ui callbacks die on the ui thread
}
void worker(OpPtr op) {
  Ctx c(*op);
  OpState state = OpState::Done;
  try {
    { std::unique_lock l(op->m); op->st.state = OpState::Running; op->rate_t = Clock::now(); emit(*op, l, true); }
    if (op->spec.mode == Mode::Normal) c.check();   // undo bodies check themselves and keep what was not executed
    op->spec.run(c);
  } catch (const Cancelled&) { state = OpState::Cancelled;
  } catch (const Fatal& f) { std::lock_guard l(op->m); op->st.errors.push_back(f.what);
  } catch (const std::exception& e) { std::lock_guard l(op->m); op->st.errors.push_back(std::string("internal error: ") + e.what()); }
  if (state == OpState::Done && c.errors()) state = OpState::Failed;
  op->spec.run = nullptr;
  finish(op, std::move(c.steps), state);
  schedule();
  std::lock_guard l(g().m);
  if (auto it = g().threads.find(op->id); it != g().threads.end()) { g().finished.push_back(std::move(it->second)); g().threads.erase(it); }
  g().exited.notify_all();
}
void schedule() {
  std::vector<std::thread> dead; std::vector<OpPtr> failed;
  {
    std::lock_guard l(g().m);
    dead.swap(g().finished);
    if (!g().down) for (auto it = g().queue.begin(); it != g().queue.end();) {
      OpPtr op = *it; bool ser = op->spec.mode != Mode::Normal;
      if ((op->spec.quick ? g().quick >= kMaxQuick : g().slow >= kMaxSlow) || (ser && g().serial)) { ++it; continue; }
      it = g().queue.erase(it);
      op->slot = op->started = true; (op->spec.quick ? g().quick : g().slow)++; if (ser) g().serial = true;
      try { g().threads.emplace(op->id, std::thread(worker, op)); }
      catch (const std::system_error&) { failed.push_back(op); }
    }
  }
  for (auto& t : dead) t.join();            // these have nothing left to do but return
  for (auto& op : failed) {
    { std::lock_guard l(op->m); op->st.errors.push_back("cannot start a worker thread"); }
    finish(op, {}, OpState::Failed);
  }
}
}  // namespace

uint64_t submit(Spec sp) {
  auto op = std::make_shared<Op>();
  op->spec = std::move(sp);
  op->st.kind = op->spec.kind; op->st.title = op->spec.title; op->st.state = OpState::Queued;
  bool down;
  {
    std::lock_guard l(g().m);
    op->id = op->st.id = g().next++;
    down = g().down;
    if (!down) { g().queue.push_back(op); g().active.push_back(op); }
  }
  if (down) finish(op, {}, OpState::Cancelled); else schedule();
  return op->id;
}

void spawn_bg(std::function<void(Cancel&)> fn) {
  std::vector<G::Bg> dead;
  {
    std::lock_guard l(g().m);
    if (g().down) return;
    for (size_t i = 0; i < g().bg.size();)
      if (*g().bg[i].over) { dead.push_back(std::move(g().bg[i])); g().bg.erase(g().bg.begin() + long(i)); } else i++;
    G::Bg b; b.c = std::make_shared<Cancel>(); b.over = std::make_shared<std::atomic<bool>>(false);
    b.t = std::thread([fn = std::move(fn), c = b.c, o = b.over]() mutable { fn(*c); fn = nullptr; *o = true; });
    g().bg.push_back(std::move(b));
  }
  for (auto& d : dead) d.t.join();
}

// ===================================================================== Ctx
bool Ctx::cancelled() const { return op.cancel.load(std::memory_order_relaxed); }
void Ctx::check() {
  if (cancelled()) throw Cancelled{};
  std::unique_lock l(op.m);
  if (!op.paused) return;
  op.st.state = OpState::Paused; op.st.bytes_per_sec = 0; emit(op, l, true);
  l.unlock(); set_slot(op, false); l.lock();
  op.cv.wait(l, [&] { return !op.paused || op.cancel; });
  l.unlock(); set_slot(op, true); l.lock();
  if (op.cancel) throw Cancelled{};
  op.st.state = OpState::Running; op.rate_t = Clock::now(); op.rate_b = op.st.bytes_done; emit(op, l, true);
}
void Ctx::current(const std::string& p) { std::unique_lock l(op.m); op.st.current = p; emit(op, l, false); }
void Ctx::total(uint64_t b, uint64_t f) { std::unique_lock l(op.m); op.st.bytes_total += b; op.st.files_total += f; emit(op, l, false); }
void Ctx::bytes(uint64_t n) { std::unique_lock l(op.m); op.st.bytes_done += n; emit(op, l, false); }
void Ctx::bytes_abs(uint64_t n) { std::unique_lock l(op.m); op.st.bytes_done = n; emit(op, l, false); }
void Ctx::file() { std::unique_lock l(op.m); op.st.files_done++; emit(op, l, false); }
void Ctx::err(const std::string& p, const std::string& m) {
  std::lock_guard l(op.m);
  if (op.st.errors.size() < 1000) op.st.errors.push_back(p + ": " + m);
  else if (op.st.errors.size() == 1000) op.st.errors.push_back("further errors omitted");
}
void Ctx::err(const std::string& p, int e) {
  if (e == ENOSPC || e == EDQUOT || e == EROFS) throw Fatal{p + ": " + kerr(e)};
  err(p, kerr(e));
}
void Ctx::result(const std::string& p) { std::lock_guard l(op.m); op.st.results.push_back(p); }
size_t Ctx::errors() const { std::lock_guard l(op.m); return op.st.errors.size(); }

Conflict Ctx::ask(const std::string& src, const std::string& dst, const struct stat& s, const struct stat& d) {
  bool dirs = S_ISDIR(s.st_mode) && S_ISDIR(d.st_mode);
  auto& remembered = dirs ? all_dirs : all_files;
  if (remembered) return remembered->action;
  check();
  ConflictInfo info{src, dst, entry_from(basename_of(src), s), entry_from(basename_of(dst), d)};
  OpPtr self = op.shared_from_this();
  uint64_t token;
  { std::unique_lock l(op.m); token = ++op.ask_id; op.answer.reset(); op.st.state = OpState::Waiting; emit(op, l, true); }
  set_slot(op, false);
  struct Reply {                            // answers Skip if the ui drops the callback without replying
    OpPtr op; uint64_t token;
    void give(ConflictAnswer a) { std::lock_guard l(op->m); if (op->ask_id == token && !op->answer) { op->answer = a; op->cv.notify_all(); } }
    ~Reply() { give({}); }
  };
  auto reply = std::make_shared<Reply>(); reply->op = self; reply->token = token;
  post([self, reply, info] {
    if (self->cancel) return;
    std::shared_ptr<const OpHooks> h;
    { std::lock_guard l(g().m); h = g().hooks; }
    if (h->conflict) h->conflict(info, [reply](ConflictAnswer a) { reply->give(a); });
  });
  reply.reset();
  ConflictAnswer a;
  {
    std::unique_lock l(op.m);
    op.cv.wait(l, [&] { return op.answer || op.cancel; });
    if (op.answer) a = *op.answer;
    op.ask_id++;                            // late answers are ignored
  }
  set_slot(op, true);
  if (cancelled()) throw Cancelled{};
  if (a.action == Conflict::CancelAll) { op.cancel = true; throw Cancelled{}; }
  { std::unique_lock l(op.m); op.st.state = OpState::Running; op.rate_t = Clock::now(); op.rate_b = op.st.bytes_done; emit(op, l, true); }
  if (a.apply_to_all) remembered = a;
  return a.action;
}

// ===================================================================== small helpers
void Fd::reset() { if (fd >= 0) ::close(fd); fd = -1; }
int Fd::close_checked() { int r = ::close(fd); fd = -1; return r && errno != EINTR ? errno : 0; }
std::string kerr(int e) { char b[128]; return strerror_r(e, b, sizeof b); }
std::string norm(const std::string& p) {
  if (p.empty() || p[0] != '/' || p.find('\0') != std::string::npos) return "";
  std::string r = p;
  while (r.size() > 1 && r.back() == '/') r.pop_back();
  std::string b = r.substr(r.rfind('/') + 1);
  if (b == "." || b == "..") return "";
  return r;
}
bool valid_name(const std::string& n, std::string& why) {
  if (n.empty()) why = "the name is empty";
  else if (n == "." || n == "..") why = "this name is reserved";
  else if (n.find('/') != std::string::npos || n.find('\0') != std::string::npos) why = "a name cannot contain \"/\"";
  else if (n.size() > NAME_MAX) why = "the name is too long";
  else return true;
  return false;
}
Fd open_dir(const std::string& p) { return Fd(::open(p.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)); }
Fd open_dir_at(int d, const std::string& n) { return Fd(::openat(d, n.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)); }
static bool lstat_at(int d, const std::string& n, struct stat& st) { return ::fstatat(d, n.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0; }
static int64_t ns(const timespec& t) { return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec; }

int list_names(int dfd, std::vector<std::string>& out) {
  int f = ::openat(dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (f < 0) return errno;
  DIR* d = fdopendir(f);
  if (!d) { int e = errno; ::close(f); return e; }
  for (;;) {
    errno = 0;
    dirent* e = readdir(d);
    if (!e) { int r = errno; closedir(d); return r; }
    if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) out.emplace_back(e->d_name);
  }
}
int rename_noreplace(int ofd, const std::string& o, int nfd, const std::string& n) {
  if (renameat2(ofd, o.c_str(), nfd, n.c_str(), RENAME_NOREPLACE) == 0) return 0;
  int e = errno;
  if (e != EINVAL && e != ENOSYS && e != ENOTTY && e != EOPNOTSUPP) return e;
  struct stat s, d;                         // filesystem without RENAME_NOREPLACE
  if (!lstat_at(ofd, o, s)) return errno;
  if (!S_ISDIR(s.st_mode)) {
    if (linkat(ofd, o.c_str(), nfd, n.c_str(), 0) == 0) return unlinkat(ofd, o.c_str(), 0) == 0 ? 0 : errno;
    if (errno == EEXIST || errno == EXDEV) return errno;
  }
  if (lstat_at(nfd, n, d)) return EEXIST;
  if (errno != ENOENT) return errno;
  return renameat(ofd, o.c_str(), nfd, n.c_str()) == 0 ? 0 : errno;
}
std::string temp_name() {
  thread_local std::mt19937_64 r{(uint64_t(std::random_device{}()) << 32) ^ std::random_device{}()};
  char b[48]; snprintf(b, sizeof b, ".feather-fs-%016llx.part", static_cast<unsigned long long>(r()));
  return b;
}
std::string copy_name(const std::string& name, bool is_dir, int n, const char* word) {
  std::string base = name, ext;
  if (!is_dir) {
    size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0 && dot + 1 < name.size() && name.size() - dot <= 16) {
      size_t t = name.rfind(".tar.");
      if (t != std::string::npos && t > 0 && t + 4 == dot) dot = t;
      base = name.substr(0, dot); ext = name.substr(dot);
    }
  }
  std::string w = std::string(" (") + word;      // "x (copy)" continues as "x (copy 2)"
  if (size_t p = base.rfind(w); p != std::string::npos && p > 0 && base.back() == ')') {
    std::string mid = base.substr(p + w.size(), base.size() - p - w.size() - 1);
    if (mid.empty() || (mid[0] == ' ' && mid.size() > 1 && mid.find_first_not_of("0123456789", 1) == std::string::npos)) base.resize(p);
  }
  std::string suf = w + (n > 1 ? " " + std::to_string(n) : "") + ")" + ext;
  if (base.size() + suf.size() > NAME_MAX) {
    size_t k = NAME_MAX - suf.size();
    while (k > 0 && (static_cast<unsigned char>(base[k]) & 0xC0) == 0x80) k--;
    base.resize(k);
  }
  return base + suf;
}
std::string unique_name(int dfd, const std::string& name, bool is_dir, const char* word) {
  struct stat st;
  for (int i = 1;; i++) {
    std::string n = copy_name(name, is_dir, i, word);
    if (!lstat_at(dfd, n, st)) return n;         // ENOENT, or an error the actual creation will report
  }
}
Entry entry_from(const std::string& name, const struct stat& st) {
  Entry e; e.name = name; e.size = uint64_t(st.st_size); e.mtime = st.st_mtim.tv_sec; e.mode = st.st_mode; e.uid = st.st_uid; e.gid = st.st_gid;
  e.kind = S_ISREG(st.st_mode) ? Kind::File : S_ISDIR(st.st_mode) ? Kind::Dir : S_ISLNK(st.st_mode) ? Kind::Link : Kind::Other;
  return e;
}
bool is_protected(const struct stat& st) {
  if (!S_ISDIR(st.st_mode)) return false;
  static const std::set<std::pair<uint64_t, uint64_t>>* ids = [] {
    auto* s = new std::set<std::pair<uint64_t, uint64_t>>;
    std::vector<std::string> homes{"/"};
    if (const char* h = g_get_home_dir()) homes.push_back(h);
    char b[4096]; passwd pw, *r = nullptr;
    if (getpwuid_r(getuid(), &pw, b, sizeof b, &r) == 0 && r && r->pw_dir) homes.push_back(r->pw_dir);
    for (auto& h : homes) {
      Fd f(::open(h.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)); struct stat st;
      while (f && fstat(f, &st) == 0 && s->insert({st.st_dev, st.st_ino}).second)
        f = Fd(::openat(f, "..", O_PATH | O_DIRECTORY | O_CLOEXEC));
    }
    return s;
  }();
  return ids->count({st.st_dev, st.st_ino}) > 0;
}
bool is_mount_root(int dfd, const std::string& name) {
  struct statx x;
  return statx(dfd, name.c_str(), AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_INO, &x) == 0 &&
         (x.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT) && (x.stx_attributes & STATX_ATTR_MOUNT_ROOT);
}
std::string items_label(const std::vector<std::string>& v) {
  return v.size() == 1 ? "\"" + to_utf8_display(basename_of(v[0])) + "\"" : std::to_string(v.size()) + " items";
}
// Is the directory dfd equal to, or somewhere below, the directory st?
static bool inside(int dfd, const struct stat& st) {
  Fd f(::openat(dfd, ".", O_PATH | O_DIRECTORY | O_CLOEXEC));
  struct stat cur, prev{};
  for (bool first = true; f && fstat(f, &cur) == 0; first = false) {
    if (cur.st_dev == st.st_dev && cur.st_ino == st.st_ino) return true;
    if (!first && cur.st_dev == prev.st_dev && cur.st_ino == prev.st_ino) return false;
    prev = cur;
    f = Fd(::openat(f, "..", O_PATH | O_DIRECTORY | O_CLOEXEC));
  }
  return false;
}

static uint64_t mix(uint64_t h, uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2); h *= 0xff51afd7ed558ccdULL; return h ^ (h >> 33); }
static uint64_t fp_at(int dfd, const std::string& name, uint64_t h, bool& ok) {
  struct stat st;
  if (!lstat_at(dfd, name, st)) { ok = false; return 0; }
  h = mix(mix(h, st.st_mode & S_IFMT), st.st_ino);
  if (!S_ISDIR(st.st_mode)) return mix(mix(h, uint64_t(st.st_size)), uint64_t(ns(st.st_mtim)));
  Fd d = open_dir_at(dfd, name); std::vector<std::string> names;
  if (!d || list_names(d, names)) { ok = false; return 0; }
  uint64_t sum = 0;                         // order independent
  for (auto& n : names) sum += fp_at(d, n, mix(h, std::hash<std::string>{}(n)), ok);
  return mix(h, sum);
}
uint64_t tree_fp(const std::string& path, bool& ok) { ok = true; return fp_at(AT_FDCWD, path, 1, ok); }

void scan(Ctx& c, int dfd, const std::string& name) {
  struct stat st;
  c.check();
  if (!lstat_at(dfd, name, st)) return;
  c.total(S_ISREG(st.st_mode) ? uint64_t(st.st_size) : 0, 1);
  if (!S_ISDIR(st.st_mode)) return;
  Fd d = open_dir_at(dfd, name); std::vector<std::string> names;
  if (!d || list_names(d, names)) return;
  for (auto& n : names) scan(c, d, n);
}

// ===================================================================== delete
bool remove_tree(Ctx* c, int dfd, const std::string& name, const std::string& path, bool force) {
  if (c) { c->check(); c->current(path); }
  auto fail = [&](int e) { if (c) c->err(path, kerr(e)); return false; };   // deletes never need space: not Fatal
  struct stat st;
  if (!lstat_at(dfd, name, st)) return errno == ENOENT ? true : fail(errno);
  if (!S_ISDIR(st.st_mode)) {
    if (unlinkat(dfd, name.c_str(), 0)) return fail(errno);
    if (c) c->file();
    return true;
  }
  if (is_protected(st)) { if (c) c->err(path, "refusing to delete this folder"); return false; }
  if (is_mount_root(dfd, name)) { if (c) c->err(path, "is a mount point; not deleted"); return false; }
  if (force && (st.st_mode & 0700) != 0700) (void)!fchmodat(dfd, name.c_str(), (st.st_mode & 07777) | 0700, AT_SYMLINK_NOFOLLOW);
  bool ok = true;
  {
    Fd d = open_dir_at(dfd, name);
    struct stat now;
    if (!d) return fail(errno);
    if (fstat(d, &now) || now.st_dev != st.st_dev || now.st_ino != st.st_ino) return fail(ESTALE);
    std::vector<std::string> names;
    if (int e = list_names(d, names)) return fail(e);
    for (auto& n : names) ok &= remove_tree(c, d, n, join(path, n), force);
  }
  if (!ok) return false;
  if (unlinkat(dfd, name.c_str(), AT_REMOVEDIR)) return fail(errno);
  if (c) c->file();
  return true;
}

// ===================================================================== copy
static void copy_xattrs(int in, int out) {  // best effort: user attributes and ACLs
  ssize_t n = flistxattr(in, nullptr, 0);
  if (n <= 0) return;
  std::vector<char> names(size_t(n) + 64), val;
  n = flistxattr(in, names.data(), names.size());
  for (ssize_t i = 0; i < n; i += ssize_t(strlen(&names[size_t(i)])) + 1) {
    const char* k = &names[size_t(i)];
    if (strncmp(k, "user.", 5) && strncmp(k, "system.posix_acl_", 17)) continue;
    ssize_t s = fgetxattr(in, k, nullptr, 0);
    if (s < 0) continue;
    val.resize(size_t(s) + 1);
    s = fgetxattr(in, k, val.data(), val.size());
    if (s >= 0) (void)!fsetxattr(out, k, val.data(), size_t(s), 0);
  }
}
static int copy_meta(int in, int out, const struct stat& st, bool move) {
  if (move) (void)!fchown(out, geteuid() == 0 ? st.st_uid : uid_t(-1), st.st_gid);
  struct stat o;
  mode_t m = st.st_mode & 07777;
  if (fstat(out, &o)) return errno;
  if (o.st_uid != st.st_uid) m &= ~mode_t(S_ISUID);
  if (o.st_gid != st.st_gid) m &= ~mode_t(S_ISGID);
  if (fchmod(out, m) && errno != EPERM && errno != EOPNOTSUPP && errno != ENOSYS) return errno;   // vfat, gvfs
  copy_xattrs(in, out);
  timespec ts[2] = {st.st_atim, st.st_mtim};
  (void)!futimens(out, ts);
  return 0;
}
// Copies [off, end) and returns 0 or errno; off is advanced. Stops early at EOF.
static int copy_range(Ctx& c, int in, int out, off_t& off, off_t end, bool& cfr) {
  constexpr size_t kBuf = 256 * 1024;
  while (off < end) {
    c.check();
    if (cfr) {
      loff_t i = off, o = off;
      ssize_t n = copy_file_range(in, &i, out, &o, size_t(std::min<off_t>(end - off, 8 << 20)), 0);
      if (n > 0) { off += n; c.bytes(uint64_t(n)); continue; }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == ENOSPC || errno == EDQUOT || errno == EIO)) return errno;
      cfr = false;                          // unsupported, or 0: let read() decide whether this is EOF
    }
    char* b = c.buffer(kBuf);
    ssize_t n = pread(in, b, size_t(std::min<off_t>(end - off, kBuf)), off);
    if (n < 0) { if (errno == EINTR) continue; return errno; }
    if (n == 0) return 0;
    for (ssize_t w = 0; w < n;) {
      ssize_t k = pwrite(out, b + w, size_t(n - w), off + w);
      if (k < 0) { if (errno == EINTR) continue; return errno; }
      if (k == 0) return EIO;
      w += k;
    }
    off += n; c.bytes(uint64_t(n));
  }
  return 0;
}
// Creates dname (must not exist) from a regular file. On failure nothing is left behind.
static bool copy_file(Ctx& c, const Loc& s, const struct stat& lst, int ddfd, const std::string& dname, bool move, Manifest* mf, bool sync) {
  Fd in(::openat(s.dfd, s.name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC));
  if (!in) { c.err(s.path, kerr(errno)); return false; }
  struct stat st;
  if (fstat(in, &st) || !S_ISREG(st.st_mode) || st.st_ino != lst.st_ino || st.st_dev != lst.st_dev) { c.err(s.path, "changed while being read"); return false; }
  Fd out(::openat(ddfd, dname.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  if (!out) { c.err(s.path, errno); return false; }
  TempGuard guard(ddfd, dname);
  off_t end = 0; int e = 0;
  if (st.st_size > 0 && ioctl(out, FICLONE, int(in)) == 0) {
    struct stat o;
    if (fstat(out, &o)) e = errno; else { end = o.st_size; c.bytes(uint64_t(end)); }
  } else {
    bool cfr = true, sparse = true; off_t off = 0;
    while (!e && off < st.st_size) {
      off_t data = off, hole = st.st_size;
      if (sparse) {
        data = lseek(in, off, SEEK_DATA);
        if (data < 0 && errno == ENXIO) {
          struct stat now; off_t stop = fstat(in, &now) == 0 ? std::min(now.st_size, st.st_size) : off;
          if (stop > off) c.bytes(uint64_t(stop - off));
          off = end = std::max(off, stop); break;
        }
        if (data < 0) { sparse = false; data = off; }
        else if ((hole = lseek(in, data, SEEK_HOLE)) < 0) { sparse = false; hole = st.st_size; }
        hole = std::min(hole, st.st_size);
        if (data >= st.st_size) { off = end = st.st_size; break; }
      }
      if (data > off) c.bytes(uint64_t(data - off));
      off_t p = data;
      e = copy_range(c, in, out, p, hole, cfr);
      off = end = p;
      if (!e && p < hole) break;            // truncated under us
    }
    if (!e && end >= st.st_size) {          // data appended meanwhile, and /proc style files with st_size 0
      bool no = false;
      e = copy_range(c, in, out, end, std::max<off_t>(st.st_size, 1) + (off_t(1) << 40), no);
    }
    if (!e && ftruncate(out, end)) e = errno;
  }
  struct stat after, o;
  if (!e && fstat(in, &after)) e = errno;
  if (!e && fstat(out, &o)) e = errno;
  if (!e && o.st_size != end) e = EIO;
  if (!e && move && (after.st_size != end || ns(after.st_mtim) != ns(st.st_mtim))) { c.err(s.path, "changed while being moved; the original was kept"); return false; }
  if (!e && (e = copy_meta(in, out, st, move)) == 0 && sync && fsync(out)) e = errno;
  if (int ce = out.close_checked(); !e) e = ce;
  if (e) { c.err(s.path, e); return false; }
  if (mf) mf->m[{st.st_dev, st.st_ino}] = {ns(st.st_mtim), uint64_t(st.st_size), false};
  guard.armed = false;
  c.file();
  return true;
}
// Copies anything to the fresh name dname. true only when the whole tree was copied. *made tells whether dname now exists.
static bool copy_tree(Ctx& c, const Loc& s, int ddfd, const std::string& dname, bool move, Manifest* mf, bool sync, bool* made) {
  c.check(); c.current(s.path);
  struct stat st;
  *made = false;
  if (!lstat_at(s.dfd, s.name, st)) { c.err(s.path, kerr(errno)); return false; }
  if (S_ISREG(st.st_mode)) return *made = copy_file(c, s, st, ddfd, dname, move, mf, sync);
  if (!S_ISDIR(st.st_mode)) {
    int e = 0;
    if (S_ISLNK(st.st_mode)) {
      std::vector<char> t(size_t(std::max<off_t>(st.st_size, 4096)) + 1);
      ssize_t n = readlinkat(s.dfd, s.name.c_str(), t.data(), t.size());
      if (n < 0) e = errno;
      else if (size_t(n) >= t.size()) e = ENAMETOOLONG;
      else { t[size_t(n)] = 0; if (symlinkat(t.data(), ddfd, dname.c_str())) e = errno; }
    } else if (S_ISSOCK(st.st_mode)) { c.err(s.path, "is a socket and cannot be copied"); return false;
    } else if (mknodat(ddfd, dname.c_str(), (st.st_mode & S_IFMT) | 0600, st.st_rdev)) e = errno;
    if (e) { c.err(s.path, e); return false; }
    *made = true;
    if (move) (void)!fchownat(ddfd, dname.c_str(), geteuid() == 0 ? st.st_uid : uid_t(-1), st.st_gid, AT_SYMLINK_NOFOLLOW);
    if (!S_ISLNK(st.st_mode)) (void)!fchmodat(ddfd, dname.c_str(), st.st_mode & 0777, 0);
    timespec ts[2] = {st.st_atim, st.st_mtim};
    (void)!utimensat(ddfd, dname.c_str(), ts, AT_SYMLINK_NOFOLLOW);
    if (mf) mf->m[{st.st_dev, st.st_ino}] = {ns(st.st_mtim), uint64_t(st.st_size), false};
    c.file();
    return true;
  }
  if (st.st_dev == c.stage_dev && st.st_ino == c.stage_ino) return true;       // our own unfinished copy
  if (move && is_mount_root(s.dfd, s.name)) { c.err(s.path, "is a mount point and cannot be moved"); return false; }
  Fd sd = open_dir_at(s.dfd, s.name);
  std::vector<std::string> names;
  if (!sd) { c.err(s.path, kerr(errno)); return false; }
  if (int e = list_names(sd, names)) { c.err(s.path, kerr(e)); return false; }
  if (mkdirat(ddfd, dname.c_str(), 0700)) { c.err(s.path, errno); return false; }
  *made = true;
  Fd dd = open_dir_at(ddfd, dname);
  if (!dd) { *made = false; c.err(s.path, errno); return false; }
  if (!c.stage_ino) { struct stat x; if (!fstat(dd, &x)) { c.stage_dev = x.st_dev; c.stage_ino = x.st_ino; } }
  bool ok = true;
  for (auto& n : names) {
    bool m;
    ok &= copy_tree(c, {sd, n, join(s.path, n)}, dd, n, move, mf, false, &m);
    if (!ok && move) return false;          // a move is all or nothing: the caller discards this copy
  }
  if (int e = copy_meta(sd, dd, st, move)) { c.err(s.path, e); ok = false; }
  if (mf) mf->m[{st.st_dev, st.st_ino}] = {0, 0, true};
  c.file();
  return ok;
}

// ===================================================================== commit / transfer
Step trash_step(const std::string& path) {
  Step u; u.type = Step::Trash; u.a = path;
  bool ok; u.fp = tree_fp(path, ok); if (!ok) u.fp = 0;      // 0 never matches: undo will refuse
  return u;
}
static Step move_step(const std::string& from, const std::string& to) {
  Step u; u.type = Step::Move; u.a = from; u.b = to; struct stat st;
  if (lstat_at(AT_FDCWD, from, st)) { u.dev = st.st_dev; u.ino = st.st_ino; }
  return u;
}
std::string commit(Ctx& c, int dfd, const std::string& tmp, const std::string& want, const std::string& dir, bool replace) {
  std::string name = want;
  struct stat nst, old;
  if (!lstat_at(dfd, tmp, nst)) { c.err(join(dir, want), kerr(errno)); return ""; }
  for (int tries = 0; tries < 1000; tries++) {
    if (replace && lstat_at(dfd, name, old)) {
      std::string path = join(dir, name), trashed, why;
      if (trash_path(path, trashed, why)) {                 // the new object is complete by now
        int e = rename_noreplace(dfd, tmp, dfd, name);
        if (!e) {
          if (!trashed.empty()) { Step r; r.type = Step::Restore; r.a = trashed; r.b = path; r.dev = old.st_dev; r.ino = old.st_ino; c.steps.push_back(r); }
          return name;
        }
        if (trashed.empty() || !trash_untrash(trashed, path)) c.err(path, "could not be replaced; the previous version is in the trash");
        c.err(path, kerr(e)); return "";
      }
      if (S_ISDIR(old.st_mode) || S_ISDIR(nst.st_mode)) { c.err(path, "cannot replace it because it cannot be moved to the trash first (" + why + ")"); return ""; }
      if (renameat(dfd, tmp.c_str(), dfd, name.c_str()) == 0) return name;     // atomic; not undoable
      c.err(path, kerr(errno)); return "";
    }
    int e = rename_noreplace(dfd, tmp, dfd, name);
    if (!e) return name;
    if (e != EEXIST) { c.err(join(dir, name), kerr(e)); return ""; }
    replace = false;                        // somebody else took the name: keep both
    name = unique_name(dfd, want, S_ISDIR(nst.st_mode));
  }
  c.err(join(dir, want), "no free name found");
  return "";
}

static Res merge(Ctx& c, const Loc& s, const struct stat& sst, const Loc& d, bool move) {
  Fd sd = open_dir_at(s.dfd, s.name), dd = open_dir_at(d.dfd, d.name);
  std::vector<std::string> names;
  if (!sd || !dd) { c.err(sd ? d.path : s.path, kerr(errno)); return Res::Failed; }
  if (int e = list_names(sd, names)) { c.err(s.path, kerr(e)); return Res::Failed; }
  Res r = Res::Done;
  for (auto& n : names) {
    Res k = transfer(c, {sd, n, join(s.path, n)}, {dd, n, join(d.path, n)}, move, nullptr);
    if (k == Res::Failed || (k == Res::Skipped && r == Res::Done)) r = k;
  }
  if (move && unlinkat(s.dfd, s.name.c_str(), AT_REMOVEDIR) == 0) {
    if (!c.restoring) { Step u; u.type = Step::MkDir; u.a = s.path; u.mode = sst.st_mode & 07777; c.steps.push_back(u); }
  } else if (move && errno != ENOTEMPTY && errno != EEXIST) { c.err(s.path, kerr(errno)); r = Res::Failed; }
  c.file();
  return r;
}

// Deletes the source of a cross device move, but only objects that were copied and have not changed since.
static bool remove_copied(Ctx& c, int dfd, const std::string& n, const std::string& path, const Manifest& mf) {
  struct stat x;
  if (!lstat_at(dfd, n, x)) return errno == ENOENT;
  auto it = mf.m.find({x.st_dev, x.st_ino});
  if (it == mf.m.end() || (!it->second.dir && (it->second.ns != ns(x.st_mtim) || it->second.size != uint64_t(x.st_size)))) {
    c.err(path, "changed during the move; the original was kept"); return false;
  }
  auto fail = [&](int e) { c.err(path, "copied, but the original could not be removed: " + kerr(e)); return false; };
  if (S_ISDIR(x.st_mode)) {
    Fd f = open_dir_at(dfd, n); std::vector<std::string> names; bool ok = true;
    if (!f) return fail(errno);
    if (int e = list_names(f, names)) return fail(e);
    for (auto& k : names) ok &= remove_copied(c, f, k, join(path, k), mf);
    if (!ok) return false;
  }
  return unlinkat(dfd, n.c_str(), S_ISDIR(x.st_mode) ? AT_REMOVEDIR : 0) == 0 || fail(errno);
}

Res transfer(Ctx& c, const Loc& s, const Loc& d, bool move, std::string* final_path) {
  c.check(); c.current(s.path);
  struct stat st, dst, sp, dp;
  if (!lstat_at(s.dfd, s.name, st)) { c.err(s.path, kerr(errno)); return Res::Failed; }
  if (fstatat(s.dfd, "", &sp, AT_EMPTY_PATH) || fstatat(d.dfd, "", &dp, AT_EMPTY_PATH)) { c.err(s.path, kerr(errno)); return Res::Failed; }
  bool dir = S_ISDIR(st.st_mode);
  if (move && is_protected(st)) { c.err(s.path, "refusing to move this folder"); return Res::Failed; }
  if (dir && inside(d.dfd, st)) { c.err(s.path, std::string("cannot ") + (move ? "move" : "copy") + " a folder into itself"); return Res::Failed; }
  std::string want = d.name;
  std::string ddir = parent(d.path);
  bool replace = false;
  auto choose = [&]() -> std::optional<Res> {            // nullopt: go ahead with want/replace
    if (!lstat_at(d.dfd, want, dst)) return std::nullopt;
    bool same = dst.st_dev == st.st_dev && dst.st_ino == st.st_ino;
    bool same_dir = sp.st_dev == dp.st_dev && sp.st_ino == dp.st_ino;
    if (same && (dir || same_dir || st.st_nlink == 1) && !move) { want = unique_name(d.dfd, d.name, dir); return std::nullopt; }
    if (same) { if (final_path) *final_path = d.path; return Res::Skipped; }   // same object already there
    if (c.no_conflict) { c.err(join(ddir, want), "already exists; left untouched"); return Res::Failed; }
    switch (c.ask(s.path, join(ddir, want), st, dst)) {
      case Conflict::Merge:
        if (dir && S_ISDIR(dst.st_mode)) { if (final_path) *final_path = d.path; return merge(c, s, st, d, move); }
        c.err(s.path, "only folders can be merged; skipped"); return Res::Failed;
      case Conflict::KeepBoth: want = unique_name(d.dfd, d.name, dir); return std::nullopt;
      case Conflict::Replace:
        if (S_ISDIR(dst.st_mode) && inside(s.dfd, dst)) { c.err(s.path, "cannot replace a folder with something inside it"); return Res::Failed; }
        replace = true; return std::nullopt;
      default: return Res::Skipped;
    }
  };
  if (auto r = choose()) return *r;

  auto moved = [&](const std::string& name) {
    std::string p = join(ddir, name);
    c.steps.push_back(c.restoring ? trash_step(p) : move_step(p, s.path));
    if (final_path) *final_path = p;
    return Res::Done;
  };
  bool cross = st.st_dev != dp.st_dev;
  if (move && !cross) {
    for (int tries = 0; !replace && tries < 1000; tries++) {
      int e = rename_noreplace(s.dfd, s.name, d.dfd, want);
      if (!e) { c.file(); return moved(want); }
      if (e == EXDEV) { cross = true; break; }
      if (e != EEXIST) { c.err(s.path, kerr(e)); return Res::Failed; }
      if (auto r = choose()) return *r;
    }
    if (!cross) {                           // replace: prove the source can be moved before touching the old object
      std::string tmp = temp_name();
      int e = rename_noreplace(s.dfd, s.name, d.dfd, tmp);
      if (!e) {
        std::string got;
        auto put_back = [&] { if (int b = rename_noreplace(d.dfd, tmp, s.dfd, s.name)) c.err(s.path, "could not be put back (" + kerr(b) + "); it is now " + join(ddir, tmp)); };
        try { got = commit(c, d.dfd, tmp, want, ddir, true); } catch (...) { put_back(); throw; }
        if (got.empty()) { put_back(); return Res::Failed; }
        c.file(); return moved(got);
      }
      if (e != EXDEV) { c.err(s.path, kerr(e)); return Res::Failed; }
    }
  }
  // copy into a hidden temp object, then rename into place
  Manifest mf; std::string tmp = temp_name(); bool made = false;
  c.stage_dev = c.stage_ino = 0;
  TempGuard guard(d.dfd, tmp);
  if (move) scan(c, s.dfd, s.name);
  bool ok = copy_tree(c, s, d.dfd, tmp, move, move ? &mf : nullptr, replace && !move, &made);
  if (!made || (move && !ok)) return Res::Failed;
  if (move) {                               // the data must be on disk before the original goes away
    Fd f(::openat(d.dfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!f || syncfs(f)) { c.err(s.path, errno); return Res::Failed; }
  }
  c.check();
  std::string got = commit(c, d.dfd, tmp, want, ddir, replace);
  if (got.empty()) return Res::Failed;
  guard.armed = false;
  std::string p = join(ddir, got);
  if (final_path) *final_path = p;
  if (move) {
    // Past this point the copy is complete, so finish the delete even when a cancel arrives.
    if (remove_copied(c, s.dfd, s.name, s.path, mf)) return moved(got);
    // Parts of the original remain, so neither side can be discarded safely: this item is not undoable.
    return Res::Failed;
  }
  c.steps.push_back(trash_step(p));
  return ok ? Res::Done : Res::Failed;
}

// ===================================================================== rename
bool rename_batch(Ctx& c, std::vector<RenameItem> items) {
  struct It { RenameItem r; int dfd; struct stat st; std::string path, cur; bool temp = false; };
  std::map<std::string, Fd> dirs; std::vector<It> v;
  std::set<std::string> src_paths; bool ok = true;
  auto bad = [&](const std::string& p, const std::string& m) { c.err(p, m); ok = false; };
  for (auto& r : items) {
    std::string path = join(r.dir, r.from), why;
    if (!dirs.count(r.dir)) dirs[r.dir] = open_dir(r.dir);
    int dfd = dirs[r.dir];
    if (dfd < 0) { bad(r.dir, "cannot open the folder"); continue; }
    It it{r, dfd, {}, path, r.from};
    if (!valid_name(r.to, why)) { bad(path, why); continue; }
    if (!lstat_at(dfd, r.from, it.st)) { bad(path, kerr(errno)); continue; }
    if (r.ino && (it.st.st_ino != r.ino || it.st.st_dev != r.dev)) { bad(path, "is no longer the same file; left untouched"); continue; }
    if (is_protected(it.st)) { bad(path, "refusing to rename this folder"); continue; }
    if (!src_paths.insert(path).second) { bad(path, "is listed twice"); continue; }
    v.push_back(std::move(it));
  }
  std::set<std::tuple<uint64_t, uint64_t, std::string>> froms, tos;
  auto key = [](const It& i, const std::string& n) { struct stat d; fstat(i.dfd, &d); return std::tuple<uint64_t, uint64_t, std::string>(d.st_dev, d.st_ino, n); };
  for (auto& i : v) {
    if (!froms.insert(key(i, i.r.from)).second) bad(i.path, "is listed twice");
    if (!tos.insert(key(i, i.r.to)).second) bad(i.path, "two items would be called \"" + i.r.to + "\"");
    for (std::string p = parent(i.path); p.size() > 1; p = parent(p))
      if (src_paths.count(p)) { bad(i.path, "a folder and its contents cannot be renamed together"); break; }
  }
  bool indirect = false;                    // some target is currently occupied by another member (swap, chain, case change)
  for (auto& i : v) {
    if (i.r.to == i.r.from) continue;
    struct stat t;
    if (!lstat_at(i.dfd, i.r.to, t)) { if (errno != ENOENT) bad(i.path, kerr(errno)); continue; }
    if (froms.count(key(i, i.r.to))) { indirect = true; continue; }
    if (t.st_ino == i.st.st_ino && t.st_dev == i.st.st_dev && strcasecmp(i.r.to.c_str(), i.r.from.c_str()) == 0 && (S_ISDIR(t.st_mode) || t.st_nlink == 1)) { indirect = true; continue; }
    bad(join(i.r.dir, i.r.to), "already exists");
  }
  if (!ok) return false;
  std::erase_if(v, [&](const It& i) { return i.r.to == i.r.from; });
  auto mv = [](It& i, const std::string& to) { int e = rename_noreplace(i.dfd, i.cur, i.dfd, to); if (!e) i.cur = to; return e; };
  auto rollback = [&] {
    for (auto& i : v) if (i.cur == i.r.to) { std::string t = temp_name(); if (mv(i, t) == 0) {} }
    for (auto& i : v) if (i.cur != i.r.from) if (int e = mv(i, i.r.from)) c.err(i.path, "could not be renamed back (" + kerr(e) + "); it is now " + join(i.r.dir, i.cur));
  };
  auto run = [&](bool to_temp) {
    for (auto& i : v) {
      if (c.cancelled()) { rollback(); throw Cancelled{}; }
      if (int e = mv(i, to_temp ? temp_name() : i.r.to)) { c.err(i.path, e == EEXIST ? "\"" + i.r.to + "\" already exists" : kerr(e)); rollback(); return false; }
      if (!to_temp) c.file();
    }
    return true;
  };
  if ((indirect && !run(true)) || !run(false)) return false;
  Step u; u.type = Step::Rename;
  for (auto& i : v) u.names.push_back({i.r.dir, i.r.to, i.r.from, i.st.st_dev, i.st.st_ino});
  for (auto& i : v) c.result(join(i.r.dir, i.r.to));
  if (!u.names.empty()) c.steps.push_back(std::move(u));
  return true;
}

// ===================================================================== chmod
static int chmod_fd(int pfd, mode_t m) { return ::chmod(("/proc/self/fd/" + std::to_string(pfd)).c_str(), m) ? errno : 0; }
static void push_chmod(Ctx& c, const std::string& path, const struct stat& st, mode_t now) {
  Step u; u.type = Step::Chmod; u.a = path; u.dev = st.st_dev; u.ino = st.st_ino; u.mode = st.st_mode & 07777; u.expect = now; c.steps.push_back(std::move(u));
}
static void chmod_tree(Ctx& c, int dfd, const std::string& name, const std::string& path, mode_t mode, bool rec, bool top) {
  c.check(); c.current(path);
  Fd p(::openat(dfd, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC)); struct stat st;
  if (!p || fstat(p, &st)) { c.err(path, kerr(errno)); return; }
  if (S_ISLNK(st.st_mode)) { if (top) c.err(path, "is a symbolic link and has no permissions of its own"); return; }
  bool dir = S_ISDIR(st.st_mode);
  if (rec && dir) {
    if (is_mount_root(dfd, name) && !top) return;
    struct stat r; if (stat("/", &r) == 0 && r.st_dev == st.st_dev && r.st_ino == st.st_ino) { c.err(path, "refusing to change the whole system"); return; }
  }
  mode_t m = mode & 07777;
  if (rec) {                                // x on folders wherever r is given; on files only where they were executable
    if (dir) m = (m & 0777) | ((m & 0444) >> 2) | (st.st_mode & 07000) | (m & 07000);
    else { m = (m & 0777) | (st.st_mode & 07000); if (!(st.st_mode & 0111)) m &= ~mode_t(0111); }
  }
  bool done = false;
  auto apply = [&] {
    if (done) return true;
    done = true;
    if ((st.st_mode & 07777) == m) return true;
    if (int e = chmod_fd(p, m)) { c.err(path, kerr(e)); return false; }
    struct stat n; push_chmod(c, path, st, fstat(p, &n) == 0 ? n.st_mode & 07777 : m);
    return true;
  };
  if (rec && dir) {
    Fd d = open_dir_at(dfd, name);
    if (!d || (st.st_mode & 0100) == 0) { if (!apply()) return; d = open_dir_at(dfd, name); }
    std::vector<std::string> names;
    int e = d ? list_names(d, names) : errno;
    if (e) c.err(path, kerr(e));
    for (auto& n : names) chmod_tree(c, d, n, join(path, n), mode, true, false);
  }
  apply(); c.file();
}
bool chmod_exact(Ctx& c, const Step& s) {
  Fd p(::open(s.a.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC)); struct stat st;
  if (!p || fstat(p, &st)) { c.err(s.a, kerr(errno)); return false; }
  if (st.st_ino != s.ino || st.st_dev != s.dev) { c.err(s.a, "is no longer the same file; left untouched"); return false; }
  if ((st.st_mode & 07777) != s.expect) { c.err(s.a, "permissions have changed since; left untouched"); return false; }
  if (int e = chmod_fd(p, s.mode)) { c.err(s.a, kerr(e)); return false; }
  struct stat n; push_chmod(c, s.a, st, fstat(p, &n) == 0 ? n.st_mode & 07777 : s.mode);
  return true;
}

// ===================================================================== op bodies
static void transfer_all(Ctx& c, const std::vector<std::string>& src, const std::string& to, bool move) {
  std::string dst_dir = norm(to);
  Fd dd = open_dir(dst_dir); struct stat dst;
  if (!dd || fstat(dd, &dst)) { c.err(dst_dir, kerr(errno)); return; }
  for (auto& raw : src) {                   // size up front; parents are reopened per item to keep few fds open
    std::string p = norm(raw); struct stat st;
    if (p.empty() || p == "/") continue;
    if (!lstat_at(AT_FDCWD, p, st)) continue;
    if (move) { if (st.st_dev == dst.st_dev) c.total(0, 1); }          // cross device moves are sized when they start
    else { Fd pd = open_dir(parent(p)); if (pd) scan(c, pd, basename_of(p)); }
  }
  for (auto& raw : src) {
    c.check();
    std::string p = norm(raw);
    if (p.empty() || p == "/") { c.err(raw, "cannot be copied or moved"); continue; }
    Fd pd = open_dir(parent(p));
    if (!pd) { c.err(p, kerr(errno)); continue; }
    std::string n = basename_of(p), out;
    Res r = transfer(c, {pd, n, p}, {dd, n, join(dst_dir, n)}, move, &out);
    if (!out.empty() && r != Res::Skipped) c.result(out);
    if (move) forget_trashinfo(p);          // dragged out of the trash
  }
}
static void create(Ctx& c, const std::string& in, const std::string& name, bool mk) {
  std::string dir = norm(in), why, path = join(dir, name);
  if (!valid_name(name, why)) { c.err(path, why); return; }
  Fd d = open_dir(dir);
  if (!d) { c.err(dir, kerr(errno)); return; }
  if (mk) { if (mkdirat(d, name.c_str(), 0777)) { c.err(path, errno); return; } }
  else {
    Fd f(::openat(d, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
    if (!f) { c.err(path, errno); return; }
  }
  c.file(); c.result(path); c.steps.push_back(trash_step(path));
}
static void link_all(Ctx& c, const std::vector<std::string>& src, const std::string& to) {
  std::string dst_dir = norm(to);
  Fd d = open_dir(dst_dir);
  if (!d) { c.err(dst_dir, kerr(errno)); return; }
  c.total(0, src.size());
  for (auto& raw : src) {
    c.check();
    std::string p = norm(raw); struct stat st;
    if (p.empty() || p == "/") { c.err(raw, "cannot link to this"); continue; }
    if (!lstat_at(AT_FDCWD, p, st)) { c.err(p, kerr(errno)); continue; }
    std::string n = basename_of(p), name = n;
    int e;
    while ((e = symlinkat(p.c_str(), d, name.c_str()) ? errno : 0) == EEXIST) name = unique_name(d, n, S_ISDIR(st.st_mode), "link");
    if (e) { c.err(p, e); continue; }
    std::string out = join(dst_dir, name);
    c.file(); c.result(out); c.steps.push_back(trash_step(out));
  }
}
static void delete_all(Ctx& c, const std::vector<std::string>& src) {
  std::vector<std::string> ok;
  for (auto& raw : src) {
    std::string p = norm(raw); struct stat st;
    if (p.empty() || p == "/") { c.err(raw, "refusing to delete this"); continue; }
    if (!lstat_at(AT_FDCWD, p, st)) { c.err(p, kerr(errno)); continue; }
    if (is_protected(st)) { c.err(p, "refusing to delete this folder"); continue; }
    Fd pd = open_dir(parent(p));
    if (pd) scan(c, pd, basename_of(p));
    ok.push_back(p);
  }
  for (auto& p : ok) {
    Fd pd = open_dir(parent(p));
    if (!pd) { c.err(p, kerr(errno)); continue; }
    bool t = in_trash(p);
    if (remove_tree(&c, pd, basename_of(p), p, t) && t) forget_trashinfo(p);
  }
}
}  // namespace tk::opsi

// ======================================================================= public api
namespace tk {
using namespace opsi;

void ops_set_hooks(OpHooks h) { auto p = std::make_shared<const OpHooks>(std::move(h)); std::lock_guard l(g().m); g().hooks.swap(p); }

static Spec mk(OpKind k, const char* doing, const char* noun, const std::string& what, bool quick, OpDone d, std::function<void(Ctx&)> run) {
  Spec s; s.kind = k; s.title = std::string(doing) + " " + what; s.label = std::string(noun) + " " + what; s.quick = quick; s.done = std::move(d); s.run = std::move(run); return s;
}
uint64_t op_copy(std::vector<std::string> src, std::string dst, OpDone d) {
  auto l = items_label(src);
  return submit(mk(OpKind::Copy, "Copying", "Copy", l, false, std::move(d), [src = std::move(src), dst = std::move(dst)](Ctx& c) { transfer_all(c, src, dst, false); }));
}
uint64_t op_move(std::vector<std::string> src, std::string dst, OpDone d) {
  auto l = items_label(src);
  return submit(mk(OpKind::Move, "Moving", "Move", l, false, std::move(d), [src = std::move(src), dst = std::move(dst)](Ctx& c) { transfer_all(c, src, dst, true); }));
}
uint64_t op_link(std::vector<std::string> src, std::string dst, OpDone d) {
  auto l = items_label(src);
  return submit(mk(OpKind::Link, "Linking", "Link", l, true, std::move(d), [src = std::move(src), dst = std::move(dst)](Ctx& c) { link_all(c, src, dst); }));
}
uint64_t op_trash(std::vector<std::string> src, OpDone d) {
  auto l = items_label(src);
  return submit(mk(OpKind::Trash, "Trashing", "Trash", l, true, std::move(d), [src = std::move(src)](Ctx& c) {
    c.total(0, src.size());
    for (auto& p : src) { c.check(); do_trash(c, p); }
  }));
}
uint64_t op_delete_permanently(std::vector<std::string> src, OpDone d) {
  auto l = items_label(src);
  return submit(mk(OpKind::Delete, "Deleting", "Delete", l, false, std::move(d), [src = std::move(src)](Ctx& c) { delete_all(c, src); }));
}
uint64_t op_rename(std::vector<std::pair<std::string, std::string>> v, OpDone d) {
  std::vector<std::string> names; for (auto& p : v) names.push_back(p.first);
  return submit(mk(OpKind::Rename, "Renaming", "Rename", items_label(names), true, std::move(d), [v = std::move(v)](Ctx& c) {
    std::vector<RenameItem> items;
    for (auto& [path, to] : v) {
      std::string p = norm(path);
      if (p.empty() || p == "/") { c.err(path, "cannot be renamed"); return; }
      items.push_back({parent(p), basename_of(p), to});
    }
    c.total(0, items.size());
    rename_batch(c, std::move(items));
  }));
}
uint64_t op_mkdir(std::string dir, std::string name, OpDone d) {
  auto l = items_label({name});
  return submit(mk(OpKind::MkDir, "Creating", "Create", l, true, std::move(d), [=](Ctx& c) { create(c, dir, name, true); }));
}
uint64_t op_mkfile(std::string dir, std::string name, OpDone d) {
  auto l = items_label({name});
  return submit(mk(OpKind::MkFile, "Creating", "Create", l, true, std::move(d), [=](Ctx& c) { create(c, dir, name, false); }));
}
uint64_t op_chmod(std::vector<std::string> paths, uint32_t mode, bool rec, OpDone d) {
  auto l = items_label(paths);
  return submit(mk(OpKind::Chmod, "Changing permissions of", "Change permissions of", l, true, std::move(d), [=, paths = std::move(paths)](Ctx& c) {
    for (auto& raw : paths) {
      std::string p = norm(raw);
      if (p.empty() || p == "/") { c.err(raw, "refusing to change this"); continue; }
      chmod_tree(c, AT_FDCWD, p, p, mode, rec, true);
    }
  }));
}

void op_cancel(uint64_t id) {
  OpPtr op; bool queued = false;
  {
    std::lock_guard l(g().m);
    for (auto& o : g().active) if (o->id == id) op = o;
    if (!op) return;
    if (auto it = std::find(g().queue.begin(), g().queue.end(), op); it != g().queue.end()) { g().queue.erase(it); queued = true; }
  }
  { std::lock_guard l(op->m); op->cancel = true; op->cv.notify_all(); }
  if (queued) {
    if (op->spec.mode != Mode::Normal) undo_put_back(op->spec.mode, op->spec.rec);
    finish(op, {}, OpState::Cancelled);
  }
}
void op_pause(uint64_t id, bool paused) {
  OpPtr op;
  { std::lock_guard l(g().m); for (auto& o : g().active) if (o->id == id) op = o; }
  if (op) { std::lock_guard l(op->m); op->paused = paused; op->cv.notify_all(); }
}
std::vector<OpStatus> ops_active() {
  std::vector<OpPtr> v; std::vector<OpStatus> r;
  { std::lock_guard l(g().m); v = g().active; }
  for (auto& o : v) { std::lock_guard l(o->m); r.push_back(o->st); }
  return r;
}

void core_shutdown() {
  std::vector<OpPtr> ops; std::vector<G::Bg> bg;
  {
    std::lock_guard l(g().m);
    g().down = true; ops = g().active; bg.swap(g().bg);
    for (auto& b : bg) b.c->flag = true;
  }
  for (auto& o : ops) op_cancel(o->id);
  // A thread can be stuck in the kernel on a dead mount. Nothing can stop it, so do not hang the exit on it.
  auto deadline = Clock::now() + std::chrono::seconds(10);
  std::vector<std::thread> ts;
  {
    std::unique_lock l(g().m);
    g().exited.wait_until(l, deadline, [] { return g().threads.empty(); });
    ts.swap(g().finished);
    for (auto& [id, t] : g().threads) t.detach();
    g().threads.clear();
  }
  for (auto& t : ts) t.join();
  deadline = std::min(deadline, Clock::now() + std::chrono::seconds(2));
  for (auto& b : bg) {
    while (!*b.over && Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (*b.over) b.t.join(); else b.t.detach();
  }
  undo_clear();
  read_shutdown();
}
}  // namespace tk

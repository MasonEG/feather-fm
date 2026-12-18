// Directory listing, ordering, type labels and inotify watches.
#include "internal_read.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <mutex>
#include <poll.h>
#include <set>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace tk {
namespace {
// ---------- labels ----------
struct Label { char s[9]; uint8_t rank; };

Label make_label(const Entry& e) {
  auto fixed = [](const char* t, uint8_t rank) {
    Label l{};
    std::strncpy(l.s, t, 8);
    l.rank = rank;
    return l;
  };
  switch (e.kind) {
    case Kind::Dir: return fixed("DIR", 0);
    case Kind::Link: return fixed("LINK", 1);
    case Kind::BrokenLink: return fixed("BROKEN", 2);
    case Kind::Other:
      return fixed(S_ISFIFO(e.mode) ? "FIFO" : S_ISSOCK(e.mode) ? "SOCK" : S_ISCHR(e.mode) ? "CHR" : S_ISBLK(e.mode) ? "BLK" : "OTHER", 3);
    case Kind::File: break;
  }
  size_t dot = e.name.rfind('.'), n = e.name.size();
  if (dot != std::string::npos && dot > 0 && n - dot - 1 >= 1 && n - dot - 1 <= 8) {
    Label l{};
    l.rank = 4;
    bool ok = true, alpha = false;
    for (size_t i = dot + 1; i < n; i++) {
      char c = e.name[i];
      ok &= bool(g_ascii_isalnum(c));
      alpha |= bool(g_ascii_isalpha(c));
      l.s[i - dot - 1] = g_ascii_toupper(c);
    }
    if (ok && alpha) return l;  // "v1.2" is not a type
  }
  return fixed(e.mode & 0111 ? "EXEC" : "FILE", 4);
}

// ---------- natural order ----------
// Case and (for Latin, Greek, Cyrillic) accent insensitive. Both sides map to a sequence of numbers and
// characters compared lexicographically, so the result is a weak order.
uint32_t primary(uint32_t c) {
  c = rd::lower(c);
  if (c >= 0xC0 && c < 0x2000) {
    gunichar a, b;
    while (g_unichar_decompose(c, &a, &b)) c = a;
  }
  return c;
}
bool digit(unsigned char c) { return c >= '0' && c <= '9'; }

int natural_cmp(const std::string& a, const std::string& b) {
  auto p = reinterpret_cast<const unsigned char*>(a.data()), pe = p + a.size();
  auto q = reinterpret_cast<const unsigned char*>(b.data()), qe = q + b.size();
  while (p < pe && q < qe) {
    if (digit(*p) && digit(*q)) {
      while (p < pe && *p == '0') p++;
      while (q < qe && *q == '0') q++;
      auto ps = p, qs = q;
      while (p < pe && digit(*p)) p++;
      while (q < qe && digit(*q)) q++;
      if (p - ps != q - qs) return p - ps < q - qs ? -1 : 1;
      if (int c = std::memcmp(ps, qs, size_t(p - ps))) return c;
    } else {
      uint32_t x = primary(rd::decode(p, pe)), y = primary(rd::decode(q, qe));
      if (x != y) return x < y ? -1 : 1;
    }
  }
  return p < pe ? 1 : q < qe ? -1 : 0;
}
template <class T> int cmp(T a, T b) { return a < b ? -1 : b < a ? 1 : 0; }
}  // namespace

std::string type_label(const Entry& e) { return make_label(e).s; }

bool entry_less(const Entry& a, const Entry& b, const Sort& s) {
  if (s.dirs_first && a.is_dir() != b.is_dir()) return a.is_dir();
  int c = 0;
  switch (s.key) {
    case SortKey::Name: break;
    case SortKey::Size: c = cmp(a.is_dir() ? 0 : a.size, b.is_dir() ? 0 : b.size); break;
    case SortKey::Modified: c = cmp(a.mtime, b.mtime); break;
    case SortKey::Mode: c = cmp(a.mode & 07777, b.mode & 07777); break;
    case SortKey::Type: {
      Label x = make_label(a), y = make_label(b);
      c = cmp(x.rank, y.rank);
      if (!c) c = std::strcmp(x.s, y.s);
      break;
    }
  }
  if (c) return s.desc ? c > 0 : c < 0;
  c = natural_cmp(a.name, b.name);
  if (!c) c = a.name.compare(b.name);
  return s.desc && s.key == SortKey::Name ? c > 0 : c < 0;
}

// ---------- listing ----------
bool rd::fill_entry(int dfd, const char* name, unsigned char dtype, Entry& e) {
  constexpr unsigned want = STATX_TYPE | STATX_MODE | STATX_UID | STATX_GID | STATX_SIZE | STATX_MTIME;
  struct statx st;
  e.name = name;
  auto apply = [&] {
    e.size = st.stx_size;
    e.mtime = st.stx_mtime.tv_sec;
    e.mode = st.stx_mode;
    e.uid = st.stx_uid;
    e.gid = st.stx_gid;
    warm_names(e.uid, e.gid);
  };
  if (statx(dfd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, want, &st) != 0) {
    if (errno == ENOENT) return false;
    // Listed but not readable (no x on the folder, i/o error): keep what readdir knows.
    e.kind = dtype == DT_DIR ? Kind::Dir : dtype == DT_LNK ? Kind::Link : dtype == DT_REG || dtype == DT_UNKNOWN ? Kind::File : Kind::Other;
    e.mode = uint32_t(DTTOIF(dtype));
    return true;
  }
  apply();
  if (S_ISREG(e.mode)) e.kind = Kind::File;
  else if (S_ISDIR(e.mode)) e.kind = Kind::Dir;
  else if (!S_ISLNK(e.mode)) e.kind = Kind::Other;
  else {
    e.kind = Kind::BrokenLink;
    char buf[PATH_MAX];
    ssize_t n = readlinkat(dfd, name, buf, sizeof buf - 1);
    if (n > 0 && buf[0] == '/') {
      // A link to a network mount, or into one: never touch the server just to show it.
      std::string target(buf, size_t(n));
      while (target.size() > 1 && target.back() == '/') target.pop_back();
      const std::string mount = net_mount_of(target, net_mounts());
      if (!mount.empty()) {
        e.kind = Kind::Link;
        // Deeper in, only the server knows whether it is a folder; a name without an extension most likely is.
        const size_t slash = target.rfind('/'), dot = target.rfind('.');
        e.link_to_dir = mount == target || dot == std::string::npos || dot <= slash + 1;
        return true;
      }
    }
    if (statx(dfd, name, AT_NO_AUTOMOUNT, want, &st) == 0) {
      apply();
      e.kind = Kind::Link;
      e.link_to_dir = S_ISDIR(st.stx_mode);
    } else if (errno == EACCES) e.kind = Kind::Link;  // exists as far as we can tell
  }
  return true;
}

static std::string read_dir(const std::string& path, std::vector<Entry>& out, const Cancel& c) {
  int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return rd::errno_text(errno);
  DIR* d = fdopendir(fd);
  if (!d) {
    int e = errno;
    close(fd);
    return rd::errno_text(e);
  }
  // Network mount points directly inside this folder are shown without asking their server.
  std::set<std::string> nets;
  for (auto& m : rd::net_mounts())
    if (m != "/" && parent(m) == path) nets.insert(basename_of(m));
  std::string err;
  while (!c.flag && !rd::quitting()) {
    errno = 0;
    dirent* e = readdir(d);
    if (!e) {
      if (errno) err = rd::errno_text(errno);
      break;
    }
    const char* n = e->d_name;
    if (n[0] == '.' && (!n[1] || (n[1] == '.' && !n[2]))) continue;
    Entry x;
    if (!nets.empty() && nets.count(n)) {
      x.name = n;
      x.kind = Kind::Dir;
      x.mode = S_IFDIR | 0755;
    } else if (!rd::fill_entry(fd, n, e->d_type, x)) continue;
    out.push_back(std::move(x));
  }
  closedir(d);
  if (out.capacity() > out.size() + out.size() / 4) out.shrink_to_fit();
  return err;
}

CancelPtr list_dir(const std::string& path, std::function<void(Entries, std::string)> done) {
  auto c = std::make_shared<Cancel>();
  rd::Cb<Entries, std::string> cb(std::move(done));
  std::string p = path;
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  rd::submit(rd::Lane::Quick, p, [p, c, cb] {
    auto v = std::make_shared<std::vector<Entry>>();
    std::string err = c->flag ? "" : read_dir(p, *v, *c);
    cb.once(c, std::move(v), std::move(err));
  });
  return c;
}

// ---------- watching ----------
namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct WatchState {
  std::string path;
  Fn fn;                          // ui watches: only touched on the ui thread
  bool raw = false;
  std::atomic<bool> alive{true}, pending{false};
  int64_t born_ns = 0;
  // guarded by Hub::m
  int wd = -1;
  Clock::time_point first{}, due{};
};
using StatePtr = std::shared_ptr<WatchState>;

struct Hub {
  std::mutex m;
  int fd = -1, wake = -1;
  pthread_t thread{};
  bool started = false, failed = false;
  std::unordered_map<int, std::vector<StatePtr>> by_wd;  // one descriptor per folder, however many windows
  int adding = 0;                                         // inotify_add_watch calls in flight
  std::vector<int> orphans;                               // removed once nobody is adding
};
Hub& hub() { static auto* h = new Hub; return *h; }

int64_t now_ns() {
  timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return t.tv_sec * 1000000000LL + t.tv_nsec;
}
void wake_hub(Hub& h) { eventfd_write(h.wake, 1); }

void mark(WatchState& w, bool only_modify) {  // locked
  auto now = Clock::now();
  bool was = w.due != Clock::time_point{};
  if (only_modify) {  // a growing file: refresh sizes about once a second
    if (!was) w.first = now, w.due = now + 1s;
    return;
  }
  if (!was) w.first = now;
  w.due = std::max(now, std::min<Clock::time_point>(now + 150ms, w.first + 600ms));
}

void fire(const StatePtr& w) {
  if (!w->alive) return;
  if (w->raw) return w->fn();
  if (w->pending.exchange(true)) return;
  post([w] {
    w->pending = false;
    if (!w->alive || rd::quitting()) return;
    Fn f = w->fn;  // the callback may destroy the Watch
    if (f) f();
  });
}

void arm(const StatePtr& w);

void* watch_thread(void*) {
  Hub& h = hub();
  alignas(inotify_event) char buf[32768];
  while (!rd::quitting()) {
    int timeout = -1;
    std::vector<StatePtr> ready;
    {
      std::lock_guard l(h.m);
      auto now = Clock::now();
      for (auto& [wd, v] : h.by_wd)
        for (auto& w : v) {
          if (w->due == Clock::time_point{}) continue;
          if (w->due <= now) {
            w->due = {};
            ready.push_back(w);
          } else {
            int ms = int(std::chrono::ceil<std::chrono::milliseconds>(w->due - now).count());
            timeout = timeout < 0 ? ms : std::min(timeout, ms);
          }
        }
    }
    if (!ready.empty()) {
      for (auto& w : ready) fire(w);
      continue;
    }
    pollfd p[2] = {{h.fd, POLLIN, 0}, {h.wake, POLLIN, 0}};
    poll(p, 2, timeout);
    if (p[1].revents) {
      eventfd_t x;
      eventfd_read(h.wake, &x);
    }
    if (!p[0].revents) continue;
    ssize_t n = read(h.fd, buf, sizeof buf);
    std::vector<StatePtr> lost;
    {
      std::lock_guard l(h.m);
      for (ssize_t i = 0; i < n;) {
        auto* e = reinterpret_cast<inotify_event*>(buf + i);
        i += ssize_t(sizeof *e + e->len);
        if (e->mask & IN_Q_OVERFLOW) {
          for (auto& [wd, v] : h.by_wd)
            for (auto& w : v) mark(*w, false);
          continue;
        }
        auto it = h.by_wd.find(e->wd);
        if (it == h.by_wd.end()) continue;
        if (e->mask & IN_IGNORED) {  // folder deleted or unmounted
          for (auto& w : it->second) {
            w->wd = -1;
            lost.push_back(w);
          }
          h.by_wd.erase(it);
          continue;
        }
        for (auto& w : it->second) mark(*w, (e->mask & IN_ALL_EVENTS) == IN_MODIFY);
      }
    }
    for (auto& w : lost) {
      fire(w);
      arm(w);  // the path may exist again (recreated, or the folder below a mount)
    }
  }
  return nullptr;
}

bool start_hub(Hub& h) {  // locked
  if (h.started || h.failed) return h.started;
  h.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  h.wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  h.started = h.fd >= 0 && h.wake >= 0 && pthread_create(&h.thread, nullptr, watch_thread, nullptr) == 0;
  h.failed = !h.started;
  return h.started;
}

void purge(Hub& h) {  // locked
  if (h.adding) return;
  for (int wd : h.orphans)
    if (!h.by_wd.count(wd)) inotify_rm_watch(h.fd, wd);
  h.orphans.clear();
}

void arm(const StatePtr& w) {
  rd::submit(rd::Lane::Quick, w->path, [w] {
    Hub& h = hub();
    if (!w->alive) return;
    {
      std::lock_guard l(h.m);
      if (!start_hub(h)) return;
      h.adding++;
    }
    // May block on a dead mount, so not under the lock.
    int wd = inotify_add_watch(h.fd, w->path.c_str(),
                               IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | IN_CLOSE_WRITE | IN_MODIFY |
                                   IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR | IN_EXCL_UNLINK);
    // Anything that changed between the request and now produced no event.
    struct stat st;
    bool gone = stat(w->path.c_str(), &st) != 0;
    bool missed = !gone && st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec >= w->born_ns - 10000000LL;
    std::lock_guard l(h.m);
    h.adding--;
    if (wd >= 0) {
      if (w->alive) {
        w->wd = wd;
        h.by_wd[wd].push_back(w);
        if (gone || missed) {
          mark(*w, false);
          wake_hub(h);
        }
      } else h.orphans.push_back(wd);
    }
    purge(h);
  });
}

struct WatchImpl : Watch {
  StatePtr s;
  ~WatchImpl() override {
    s->alive = false;
    Hub& h = hub();
    {
      std::lock_guard l(h.m);
      if (s->wd >= 0) {
        auto it = h.by_wd.find(s->wd);
        if (it != h.by_wd.end()) {
          std::erase(it->second, s);
          if (it->second.empty()) {
            h.orphans.push_back(it->first);
            h.by_wd.erase(it);
            purge(h);
          }
        }
      }
    }
    if (!s->raw) s->fn = nullptr;
  }
};

std::unique_ptr<Watch> make_watch(const std::string& path, Fn fn, bool raw) {
  auto w = std::make_unique<WatchImpl>();
  w->s = std::make_shared<WatchState>();
  w->s->path = path;
  w->s->fn = std::move(fn);
  w->s->raw = raw;
  w->s->born_ns = now_ns();
  arm(w->s);
  return w;
}
}  // namespace

std::unique_ptr<Watch> watch_dir(const std::string& path, Fn changed) { return make_watch(path, std::move(changed), false); }
std::unique_ptr<Watch> rd::watch_dir_raw(const std::string& path, Fn changed) { return make_watch(path, std::move(changed), true); }

void rd::watch_shutdown() {
  Hub& h = hub();
  pthread_t t;
  {
    std::lock_guard l(h.m);
    if (!h.started) return;
    wake_hub(h);
    t = h.thread;
  }
  join_for(t, 2000);  // descriptors stay open: a stuck worker may still use them
}
}  // namespace tk

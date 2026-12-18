// Sidebar places, volumes and network mounts (GIO thread), bookmarks, recent files, free space.
#include "internal_read.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixmounts.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace tk {
namespace {
template <class T> struct Ref {  // owning GObject pointer
  T* p = nullptr;
  Ref() = default;
  explicit Ref(T* q) : p(q) {}
  Ref(Ref&& o) noexcept : p(std::exchange(o.p, nullptr)) {}
  Ref& operator=(Ref&& o) noexcept { std::swap(p, o.p); return *this; }
  ~Ref() { if (p) g_object_unref(p); }
  explicit operator bool() const { return p; }
};
std::string take(char* s) {
  std::string r = s ? s : "";
  g_free(s);
  return r;
}
std::string take(GError* e) {
  if (!e) return "Unknown error";
  std::string s = g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED) || g_error_matches(e, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)
                      ? "Cancelled" : e->message;
  g_error_free(e);
  return s;
}

// ---------- GIO thread ----------
struct Gio {
  std::mutex m;
  GMainContext* ctx = nullptr;
  GMainLoop* loop = nullptr;
  GCancellable* cancel = nullptr;
  pthread_t thread{};
  bool stopped = false;
};
Gio& gio() { static auto* g = new Gio; return *g; }

void* gio_thread(void*) {
  g_main_context_push_thread_default(gio().ctx);
  g_main_loop_run(gio().loop);
  g_main_context_pop_thread_default(gio().ctx);
  return nullptr;
}
void gio_attach(int ms, Fn f) {
  Gio& g = gio();
  std::lock_guard l(g.m);
  if (g.stopped) return;
  if (!g.ctx) {
    g.ctx = g_main_context_new();
    g.loop = g_main_loop_new(g.ctx, FALSE);
    g.cancel = g_cancellable_new();
    if (pthread_create(&g.thread, nullptr, gio_thread, nullptr)) {
      g.stopped = true;
      return;
    }
  }
  GSource* s = ms > 0 ? g_timeout_source_new(guint(ms)) : g_idle_source_new();
  g_source_set_priority(s, G_PRIORITY_DEFAULT);
  g_source_set_callback(s, [](gpointer p) -> gboolean { (*static_cast<Fn*>(p))(); return G_SOURCE_REMOVE; },
                        new Fn(std::move(f)), [](gpointer p) { delete static_cast<Fn*>(p); });
  g_source_attach(s, g.ctx);
  g_source_unref(s);
}

// ---------- state ----------
struct State {
  std::mutex m;  // guards snapshot and changed
  std::vector<Place> snapshot;
  bool have = false;
  std::shared_ptr<Fn> changed;
  // GIO thread only
  GVolumeMonitor* monitor = nullptr;
  GUnixMountMonitor* unix_monitor = nullptr;
  GDBusConnection* bus = nullptr;
  std::unique_ptr<Watch> bookmark_watch;
  bool scheduled = false;
  // recent files
  std::mutex rm;
  std::condition_variable rcv;
  std::vector<std::string> recent;
  bool recent_busy = false;
};
State& st() { static auto* s = new State; return *s; }

std::string bookmarks_file() { return rd::config_dir() + "/gtk-3.0/bookmarks"; }

// errno-style result; a missing file is empty.
int slurp(const std::string& path, std::string& out) {
  out.clear();
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno == ENOENT ? 0 : errno;
  char b[8192];
  ssize_t n;
  while ((n = read(fd, b, sizeof b)) > 0 || (n < 0 && errno == EINTR))
    if (n > 0) out.append(b, size_t(n));
  int e = n < 0 ? errno : 0;
  close(fd);
  return e;
}

// Temp file, fsync, rename. Follows a symlinked bookmarks file and keeps its mode.
bool write_atomic(std::string path, const std::string& data) {
  if (char* r = realpath(path.c_str(), nullptr)) path = r, free(r);
  struct stat s;
  mode_t mode = stat(path.c_str(), &s) == 0 ? s.st_mode & 0777 : 0644;
  std::string tmp = path + ".XXXXXX";
  int fd = mkostemp(tmp.data(), O_CLOEXEC);
  if (fd < 0) return false;
  size_t off = 0;
  bool ok = true;
  while (ok && off < data.size()) {
    ssize_t n = write(fd, data.data() + off, data.size() - off);
    if (n > 0) off += size_t(n);
    else ok = n < 0 && errno == EINTR;
  }
  ok = ok && fchmod(fd, mode) == 0 && fsync(fd) == 0;
  ok = close(fd) == 0 && ok;
  ok = ok && rename(tmp.c_str(), path.c_str()) == 0;
  if (!ok) unlink(tmp.c_str());
  return ok;
}

struct Line { std::string uri, label; };
Line split_bookmark(std::string l) {
  if (!l.empty() && l.back() == '\r') l.pop_back();
  size_t sp = l.find(' ');
  return sp == l.npos ? Line{l, ""} : Line{l.substr(0, sp), l.substr(sp + 1)};
}
std::string bookmark_path(const std::string& uri) {
  std::string p = uri_to_path(uri);
  if (p.empty()) p = uri;                    // a server: same trailing-slash rule, but "sftp://" stays whole
  const size_t keep = p.find("://") == std::string::npos ? 1 : p.find("://") + 3;
  while (p.size() > keep && p.back() == '/') p.pop_back();
  return p;
}
template <class F> void each_line(const std::string& text, F f) {
  for (size_t i = 0; i < text.size();) {
    size_t e = std::min(text.find('\n', i), text.size());
    f(text.substr(i, e - i));
    i = e + 1;
  }
}

std::vector<Place> base_places() {
  return {{PlaceKind::Home, "Home", home_dir(), "", true, false}, {PlaceKind::Root, "Filesystem", "/", "", true, false},
          {PlaceKind::Trash, "Trash", "trash:", "", true, false}};
}

void add_xdg(std::vector<Place>& out) {
  static const char* const want[] = {"DESKTOP", "DOCUMENTS", "DOWNLOAD", "MUSIC", "PICTURES", "VIDEOS"};
  std::string text, home = home_dir();
  std::map<std::string, std::string> dirs;
  if (slurp(rd::config_dir() + "/user-dirs.dirs", text)) return;
  each_line(text, [&](std::string l) {
    size_t i = l.find_first_not_of(" \t");
    if (i == l.npos || l.compare(i, 4, "XDG_")) return;
    size_t d = l.find("_DIR=\"", i), e = l.rfind('"');
    if (d == l.npos || e < d + 6) return;
    std::string v;
    for (size_t k = d + 6; k < e; k++) {
      if (l[k] == '\\' && k + 1 < e) k++;
      v += l[k];
    }
    if (v.rfind("$HOME", 0) == 0) v = home + v.substr(5);
    while (v.size() > 1 && v.back() == '/') v.pop_back();
    if (!v.empty() && v[0] == '/') dirs[l.substr(i + 4, d - i - 4)] = v;
  });
  auto nets = rd::net_mounts();
  for (auto w : want) {
    auto it = dirs.find(w);
    if (it == dirs.end() || it->second == home) continue;
    struct stat s;
    if (rd::net_mount_of(it->second, nets).empty() && (stat(it->second.c_str(), &s) != 0 || !S_ISDIR(s.st_mode))) continue;
    out.push_back({PlaceKind::Xdg, to_utf8_display(basename_of(it->second)), it->second, "", true, false});
  }
}

void add_bookmarks(std::vector<Place>& out) {
  std::string text;
  if (slurp(bookmarks_file(), text)) return;
  each_line(text, [&](std::string l) {
    Line b = split_bookmark(std::move(l));
    if (b.uri.empty()) return;
    std::string p = bookmark_path(b.uri);
    // Remote bookmarks keep their uri as the path: pass it to mount_uri.
    out.push_back({PlaceKind::Bookmark, b.label.empty() ? to_utf8_display(basename_of(p)) : to_utf8_display(b.label), p, "", p[0] == '/', false});
  });
}

// ---------- volumes ----------
std::string volume_id(GVolume* v) {
  for (const char* kind : {G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE, G_VOLUME_IDENTIFIER_KIND_UUID, G_VOLUME_IDENTIFIER_KIND_LABEL}) {
    std::string s = take(g_volume_get_identifier(v, kind));
    if (!s.empty()) return "v:" + s;
  }
  Ref<GFile> r(g_volume_get_activation_root(v));
  return "v:" + (r ? take(g_file_get_uri(r.p)) : take(g_volume_get_name(v)));
}
std::string mount_id(GMount* m) {
  Ref<GFile> r(g_mount_get_root(m));
  return "m:" + (r ? take(g_file_get_uri(r.p)) : "");
}
std::string mount_path(GMount* m) {
  Ref<GFile> r(g_mount_get_root(m));
  if (!r) return "";
  std::string p = take(g_file_get_path(r.p));
  return p.empty() ? take(g_file_get_uri(r.p)) : p;
}

template <class T, class F> void each(GList* l, F f) {
  for (GList* i = l; i; i = i->next) f(static_cast<T*>(i->data));
  g_list_free_full(l, g_object_unref);
}

void add_volumes(std::vector<Place>& out) {
  GVolumeMonitor* mon = st().monitor;
  if (!mon) return;
  each<GVolume>(g_volume_monitor_get_volumes(mon), [&](GVolume* v) {
    Place p{PlaceKind::Volume, take(g_volume_get_name(v)), "", volume_id(v), false, false};
    if (take(g_volume_get_identifier(v, G_VOLUME_IDENTIFIER_KIND_CLASS)) == "network") p.kind = PlaceKind::Network;
    p.can_eject = g_volume_can_eject(v);
    Ref<GMount> m(g_volume_get_mount(v));
    if (m) {
      p.mounted = true;
      p.path = mount_path(m.p);
      p.can_eject = p.can_eject || g_mount_can_eject(m.p);
    }
    out.push_back(std::move(p));
  });
  auto nets = rd::net_mounts();
  each<GMount>(g_volume_monitor_get_mounts(mon), [&](GMount* m) {
    Ref<GVolume> v(g_mount_get_volume(m));
    if (v || g_mount_is_shadowed(m)) return;
    Ref<GFile> r(g_mount_get_root(m));
    if (!r) return;
    std::string path = mount_path(m);
    bool net = !g_file_is_native(r.p) || !rd::net_mount_of(path, nets).empty();
    out.push_back({net ? PlaceKind::Network : PlaceKind::Volume, take(g_mount_get_name(m)), path, mount_id(m), true, bool(g_mount_can_eject(m))});
  });
}

bool same(const std::vector<Place>& a, const std::vector<Place>& b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const Place& x, const Place& y) {
    return std::tie(x.kind, x.label, x.path, x.id, x.mounted, x.can_eject) == std::tie(y.kind, y.label, y.path, y.id, y.mounted, y.can_eject);
  });
}

void rebuild() {  // GIO thread
  State& s = st();
  std::vector<Place> v = base_places();
  Place root = std::move(v[1]), trash = std::move(v[2]);
  v.resize(1);
  add_xdg(v);
  v.push_back(std::move(trash));
  v.push_back(std::move(root));
  add_bookmarks(v);
  add_volumes(v);
  std::shared_ptr<Fn> cb;
  {
    std::lock_guard l(s.m);
    if (s.have && same(s.snapshot, v)) return;
    s.snapshot = std::move(v);
    s.have = true;
    cb = s.changed;
  }
  if (cb) post([cb] { if (*cb && !rd::quitting()) (*cb)(); });
}

void schedule_rebuild(int ms = 150) {  // GIO thread
  State& s = st();
  if (s.scheduled) return;
  s.scheduled = true;
  rd::gio_after(ms, [] {
    st().scheduled = false;
    rebuild();
  });
}

void watch_bookmarks() {  // GIO thread
  struct stat b;
  std::string dir = rd::config_dir() + "/gtk-3.0";
  if (!st().bookmark_watch && stat(dir.c_str(), &b) == 0)
    st().bookmark_watch = rd::watch_dir_raw(dir, [] { rd::gio_run([] { schedule_rebuild(1); }); });
}

void start_monitor() {  // GIO thread
  State& s = st();
  if (s.monitor) return;
  s.monitor = g_volume_monitor_get();
  // gvfs emits GVolumeMonitor's own signals through the global default context, which nothing runs here.
  // Its data is refreshed on this thread by D-Bus signals, so listen to those and to the mount table.
  s.unix_monitor = g_unix_mount_monitor_get();
  g_signal_connect(s.unix_monitor, "mounts-changed", G_CALLBACK(+[](GUnixMountMonitor*, gpointer) { schedule_rebuild(); }), nullptr);
  s.bus = g_bus_get_sync(G_BUS_TYPE_SESSION, gio().cancel, nullptr);
  if (s.bus) {
    g_dbus_connection_set_exit_on_close(s.bus, FALSE);
    for (const char* iface : {"org.gtk.Private.RemoteVolumeMonitor", "org.gtk.vfs.MountTracker"})
      g_dbus_connection_signal_subscribe(
          s.bus, nullptr, iface, nullptr, nullptr, nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
          [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*, gpointer) { schedule_rebuild(); }, nullptr, nullptr);
  }
}

Ref<GVolume> find_volume(const std::string& id) {
  Ref<GVolume> r;
  if (st().monitor)
    each<GVolume>(g_volume_monitor_get_volumes(st().monitor), [&](GVolume* v) {
      if (!r && volume_id(v) == id) r = Ref<GVolume>(static_cast<GVolume*>(g_object_ref(v)));
    });
  return r;
}
Ref<GMount> find_mount(const std::string& id) {
  Ref<GMount> r;
  if (st().monitor)
    each<GMount>(g_volume_monitor_get_mounts(st().monitor), [&](GMount* m) {
      if (!r && mount_id(m) == id) r = Ref<GMount>(static_cast<GMount*>(g_object_ref(m)));
    });
  return r;
}

using PathCb = rd::Cb<std::string, std::string>;

// The mount object may show up a moment after the mount call returns.
void report_mounted(std::string id, PathCb cb, int tries) {
  Ref<GVolume> v = find_volume(id);
  Ref<GMount> m(v ? g_volume_get_mount(v.p) : nullptr);
  if (m) {
    schedule_rebuild(1);
    return cb.once(nullptr, mount_path(m.p), "");
  }
  if (!tries) return cb.once(nullptr, "", "Mounted, but its location is not known yet");
  rd::gio_after(100, [=] { report_mounted(id, cb, tries - 1); });
}

// ---------- network ----------
struct Ask {
  std::function<void(std::string, std::string, std::function<void(Credentials)>)> fn;
};
struct Pending {  // one mount_uri call; GIO thread
  std::string uri;
  std::shared_ptr<Ask> ask;
  PathCb done;
};

void ask_user(GMountOperation* op, const std::shared_ptr<Ask>& ask, std::string message, std::string user,
              std::function<void(GMountOperation*, Credentials&)> apply) {
  auto hold = std::shared_ptr<GMountOperation>(static_cast<GMountOperation*>(g_object_ref(op)), [](GMountOperation* o) { g_object_unref(o); });
  auto used = std::make_shared<std::atomic<bool>>(false);
  std::function<void(Credentials)> reply = [hold, used, apply](Credentials c) {
    if (used->exchange(true)) return;
    rd::gio_run([hold, apply, c = std::move(c)]() mutable {
      if (!c.ok) g_mount_operation_reply(hold.get(), G_MOUNT_OPERATION_ABORTED);
      else apply(hold.get(), c);
      explicit_bzero(c.password.data(), c.password.size());
    });
  };
  post([ask, message = std::move(message), user = std::move(user), reply] {
    if (rd::quitting()) return;
    if (ask->fn) ask->fn(message, user, reply);
    else reply({});
  });
}

void on_ask_password(GMountOperation* op, const char* message, const char* user, const char* domain, GAskPasswordFlags flags, gpointer p) {
  std::string dom = domain ? domain : "";
  ask_user(op, static_cast<Pending*>(p)->ask, message ? message : "Password required", user ? user : "",
           [dom, flags](GMountOperation* o, Credentials& c) {
             if (c.anonymous && (flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED)) g_mount_operation_set_anonymous(o, TRUE);
             else {
               if (!c.user.empty()) g_mount_operation_set_username(o, c.user.c_str());
               const std::string& d = c.domain.empty() ? dom : c.domain;
               if (!d.empty()) g_mount_operation_set_domain(o, d.c_str());
               g_mount_operation_set_password(o, c.password.c_str());
             }
             g_mount_operation_set_password_save(o, G_PASSWORD_SAVE_NEVER);
             g_mount_operation_reply(o, G_MOUNT_OPERATION_HANDLED);
           });
}

// E.g. an unknown ssh host key. The contract has no question callback, so reuse ask: ok picks the first choice.
void on_ask_question(GMountOperation* op, const char* message, const char** choices, gpointer p) {
  std::string m = message ? message : "";
  if (!choices || !choices[0]) return g_mount_operation_reply(op, G_MOUNT_OPERATION_ABORTED);
  m += std::string("\n\nOK means: ") + choices[0] + " (no password needed here)";
  ask_user(op, static_cast<Pending*>(p)->ask, m, "", [](GMountOperation* o, Credentials&) {
    g_mount_operation_set_choice(o, 0);
    g_mount_operation_reply(o, G_MOUNT_OPERATION_HANDLED);
  });
}

void drop_ask(const std::shared_ptr<Ask>& a) { post([a] { a->fn = nullptr; }); }

void edit_bookmarks(const std::string& path, bool add) {
  std::string target = path;
  while (target.size() > 1 && target.back() == '/') target.pop_back();
  rd::gio_run([target, add] {
    std::string text, out, file = bookmarks_file();
    if (target.empty()) return;
    if (int e = slurp(file, text)) {  // unreadable: do not risk replacing it
      g_warning("bookmarks: %s", g_strerror(e));
      return;
    }
    bool present = false;
    for (size_t i = 0; i < text.size();) {
      size_t e = text.find('\n', i);
      e = e == text.npos ? text.size() : e + 1;
      std::string raw = text.substr(i, e - i), l = raw;
      i = e;
      if (!l.empty() && l.back() == '\n') l.pop_back();
      Line b = split_bookmark(l);
      if (!b.uri.empty() && bookmark_path(b.uri) == target) {
        present = true;
        if (!add) continue;
      }
      out += raw;
    }
    if (add == present) return;
    if (add) {
      std::string uri = path_to_uri(target);
      if (uri.empty() || uri.find_first_of(" \n\r") != uri.npos) return;
      if (!out.empty() && out.back() != '\n') out += '\n';
      out += uri + "\n";
      g_mkdir_with_parents(parent(file).c_str(), 0700);
    }
    if (!write_atomic(file, out)) g_warning("bookmarks: could not save");
    watch_bookmarks();
    rebuild();
  });
}

// ---------- recent ----------
std::vector<std::string> load_recent() {
  std::vector<std::string> out;
  GBookmarkFile* f = g_bookmark_file_new();
  if (g_bookmark_file_load_from_file(f, (rd::data_dir() + "/recently-used.xbel").c_str(), nullptr)) {
    gsize n = 0;
    char** uris = g_bookmark_file_get_uris(f, &n);
    std::vector<std::pair<int64_t, std::string>> v;
    for (gsize i = 0; i < n; i++) {
      if (g_bookmark_file_get_is_private(f, uris[i], nullptr)) continue;
      std::string p = uri_to_path(uris[i]);
      if (p.empty()) continue;
      GDateTime* a = g_bookmark_file_get_modified_date_time(f, uris[i], nullptr);
      GDateTime* b = g_bookmark_file_get_visited_date_time(f, uris[i], nullptr);
      v.emplace_back(std::max(a ? g_date_time_to_unix(a) : 0, b ? g_date_time_to_unix(b) : 0), std::move(p));
    }
    g_strfreev(uris);
    std::stable_sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    auto nets = rd::net_mounts();
    for (auto& [t, p] : v) {
      if (out.size() >= 1000 || rd::quitting()) break;
      struct stat s;
      // Files on network mounts are listed unchecked rather than waiting for a server.
      if (!rd::net_mount_of(p, nets).empty() || stat(p.c_str(), &s) == 0) out.push_back(std::move(p));
    }
  }
  g_bookmark_file_free(f);
  return out;
}

void refresh_recent(State& s) {  // rm held
  if (s.recent_busy) return;
  s.recent_busy = true;
  rd::submit(rd::Lane::Quick, rd::data_dir(), [&s] {
    auto v = load_recent();
    std::lock_guard l(s.rm);
    s.recent = std::move(v);
    s.recent_busy = false;
    s.rcv.notify_all();
  });
}
}  // namespace

void rd::gio_run(Fn f) { gio_attach(0, std::move(f)); }
void rd::gio_after(int ms, Fn f) { gio_attach(ms, std::move(f)); }
void rd::gio_shutdown() {
  Gio& g = gio();
  {
    std::lock_guard l(g.m);
    bool running = g.ctx && !g.stopped;
    g.stopped = true;
    if (!running) return;
  }
  g_cancellable_cancel(g.cancel);
  GSource* s = g_idle_source_new();  // quit from inside, so it also works if the loop has not started yet
  g_source_set_priority(s, G_PRIORITY_DEFAULT);
  g_source_set_callback(s, [](gpointer) -> gboolean { g_main_loop_quit(gio().loop); return G_SOURCE_REMOVE; }, nullptr, nullptr);
  g_source_attach(s, g.ctx);
  g_source_unref(s);
  join_for(g.thread, 2000);
}

void places_start(Fn changed) {
  State& s = st();
  auto next = std::make_shared<Fn>(std::move(changed));
  {
    std::lock_guard l(s.m);
    s.changed.swap(next);
  }
  if (next) *next = nullptr;
  {
    std::lock_guard l(s.rm);
    refresh_recent(s);
  }
  rd::gio_run([] {
    watch_bookmarks();
    rebuild();  // show the local places before waiting for D-Bus
    start_monitor();
    rebuild();
  });
}

std::vector<Place> places() {
  State& s = st();
  std::lock_guard l(s.m);
  return s.have ? s.snapshot : base_places();
}

void add_bookmark(const std::string& path) { edit_bookmarks(path, true); }
void remove_bookmark(const std::string& path) { edit_bookmarks(path, false); }

void mount_place(const std::string& id, std::function<void(std::string, std::string)> done) {
  PathCb cb(std::move(done));
  rd::gio_run([id, cb] {
    start_monitor();
    Ref<GMount> m = find_mount(id);
    if (m) return cb.once(nullptr, mount_path(m.p), "");
    Ref<GVolume> v = find_volume(id);
    if (!v) return cb.once(nullptr, "", "That volume is no longer available");
    m = Ref<GMount>(g_volume_get_mount(v.p));
    if (m) return cb.once(nullptr, mount_path(m.p), "");
    struct Data { std::string id; PathCb cb; };
    g_volume_mount(v.p, G_MOUNT_MOUNT_NONE, nullptr, gio().cancel, [](GObject* o, GAsyncResult* r, gpointer p) {
      std::unique_ptr<Data> d(static_cast<Data*>(p));
      GError* e = nullptr;
      if (g_volume_mount_finish(G_VOLUME(o), r, &e)) return report_mounted(d->id, d->cb, 20);
      if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED)) {
        g_error_free(e);
        return report_mounted(d->id, d->cb, 20);
      }
      d->cb.once(nullptr, "", take(e));
    }, new Data{id, cb});
  });
}

void unmount_place(const std::string& id, bool eject, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  rd::gio_run([id, eject, cb] {
    start_monitor();
    using Finish = gboolean (*)(GObject*, GAsyncResult*, GError**);
    struct Data { rd::Cb<std::string> cb; Finish finish; };
    auto ready = [](GObject* o, GAsyncResult* r, gpointer p) {
      std::unique_ptr<Data> d(static_cast<Data*>(p));
      GError* e = nullptr;
      std::string err = d->finish(o, r, &e) ? "" : take(e);
      schedule_rebuild(1);
      d->cb.once(nullptr, err);
    };
    Finish vol = [](GObject* o, GAsyncResult* r, GError** e) { return g_volume_eject_with_operation_finish(G_VOLUME(o), r, e); };
    Finish mej = [](GObject* o, GAsyncResult* r, GError** e) { return g_mount_eject_with_operation_finish(G_MOUNT(o), r, e); };
    Finish mun = [](GObject* o, GAsyncResult* r, GError** e) { return g_mount_unmount_with_operation_finish(G_MOUNT(o), r, e); };
    // No force flag: a busy volume is an error, never data loss.
    const auto none = G_MOUNT_UNMOUNT_NONE;
    Ref<GVolume> v = find_volume(id);
    Ref<GMount> m = v ? Ref<GMount>(g_volume_get_mount(v.p)) : find_mount(id);
    if (eject && v && g_volume_can_eject(v.p)) g_volume_eject_with_operation(v.p, none, nullptr, gio().cancel, ready, new Data{cb, vol});
    else if (eject && m && g_mount_can_eject(m.p)) g_mount_eject_with_operation(m.p, none, nullptr, gio().cancel, ready, new Data{cb, mej});
    else if (m) g_mount_unmount_with_operation(m.p, none, nullptr, gio().cancel, ready, new Data{cb, mun});
    else cb.once(nullptr, v ? "Not mounted" : "That volume is no longer available");
  });
}

void mount_uri(const std::string& uri,
               std::function<void(std::string, std::string, std::function<void(Credentials)>)> ask,
               std::function<void(std::string, std::string)> done) {
  PathCb cb(std::move(done));
  auto a = std::make_shared<Ask>(Ask{std::move(ask)});
  std::string local = uri_to_path(uri);
  if (!local.empty()) {
    drop_ask(a);
    return cb.once(nullptr, local, "");
  }
  rd::gio_run([uri, a, cb] {
    char* scheme = g_uri_parse_scheme(uri.c_str());
    bool valid = scheme != nullptr;
    g_free(scheme);
    if (!valid) {
      drop_ask(a);
      return cb.once(nullptr, "", "Not a valid address (expected something like sftp://host/path)");
    }
    Ref<GFile> f(g_file_new_for_uri(uri.c_str()));
    Ref<GMountOperation> op(g_mount_operation_new());
    auto* d = new Pending{uri, a, cb};
    g_signal_connect(op.p, "ask-password", G_CALLBACK(on_ask_password), d);
    g_signal_connect(op.p, "ask-question", G_CALLBACK(on_ask_question), d);
    g_object_ref(op.p);  // released in the callback, after its handlers are disconnected
    struct Call { Pending* d; GMountOperation* op; };
    g_file_mount_enclosing_volume(f.p, G_MOUNT_MOUNT_NONE, op.p, gio().cancel, [](GObject* o, GAsyncResult* r, gpointer p) {
      std::unique_ptr<Call> c(static_cast<Call*>(p));
      std::unique_ptr<Pending> d(c->d);
      g_signal_handlers_disconnect_by_data(c->op, d.get());
      g_object_unref(c->op);
      drop_ask(d->ask);
      GError* e = nullptr;
      if (!g_file_mount_enclosing_volume_finish(G_FILE(o), r, &e)) {
        if (!g_error_matches(e, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED)) return d->done.once(nullptr, "", take(e));
        g_error_free(e);
      }
      schedule_rebuild(1);
      std::string path = take(g_file_get_path(G_FILE(o)));
      d->done.once(nullptr, path, path.empty() ? "Connected, but there is no local path (is gvfs-fuse installed?)" : "");
    }, new Call{d, op.p});
  });
}

void disk_space(const std::string& path, std::function<void(Space)> done) {
  rd::Cb<Space> cb(std::move(done));
  rd::submit(rd::Lane::Quick, path, [path, cb] {
    Space s;
    struct statvfs v;
    if (statvfs(path.c_str(), &v) == 0) {
      s.total = uint64_t(v.f_blocks) * v.f_frsize;
      s.free = uint64_t(v.f_bavail) * v.f_frsize;
    }
    cb.once(nullptr, s);
  });
}

// Read on a worker. The caller waits for it at most 150ms and otherwise gets the previous answer.
std::vector<std::string> recent_files(size_t max) {
  State& s = st();
  std::unique_lock l(s.rm);
  refresh_recent(s);
  s.rcv.wait_for(l, std::chrono::milliseconds(150), [&] { return !s.recent_busy; });
  auto v = s.recent;
  if (v.size() > max) v.resize(max);
  return v;
}
}  // namespace tk

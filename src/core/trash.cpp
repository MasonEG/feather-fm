#include "internal_ops.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixmounts.h>
#include <set>
#include <unistd.h>

namespace tk::opsi {
std::atomic<bool> g_home_trash_only{false};

static bool remote_fs(const char* t) {
  static const char* const k[] = {"nfs", "nfs4", "cifs", "smb3", "smbfs", "9p", "ceph", "autofs", "davfs", "fuse.sshfs", "fuse.rclone", "fuse.gvfsd-fuse", "fuse.portal"};
  return t && std::any_of(std::begin(k), std::end(k), [&](const char* s) { return !strcmp(s, t); });
}
std::vector<TrashRoot> trash_roots(bool skip_remote, const std::string& except) {
  std::vector<TrashRoot> r{{join(g_get_user_data_dir(), "Trash"), ""}};
  if (g_home_trash_only) return r;
  std::string uid = std::to_string(getuid());
  std::set<std::string> seen;
  GList* l = g_unix_mounts_get(nullptr);
  for (GList* i = l; i; i = i->next) {
    auto* m = static_cast<GUnixMountEntry*>(i->data);
    const char* t = g_unix_mount_get_fs_type(m); std::string top = g_unix_mount_get_mount_path(m);
    if (g_unix_mount_is_system_internal(m) || (t && (!strcmp(t, "autofs") || !strcmp(t, "fuse.portal") || !strcmp(t, "fuse.gvfsd-fuse"))) || (skip_remote && remote_fs(t) && top != except) || !seen.insert(top).second) continue;
    struct stat st;
    auto mine = [&](const std::string& p) { return lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid(); };
    std::string shared = join(top, ".Trash"), own = join(top, ".Trash-" + uid);
    if (lstat(shared.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX) && mine(join(shared, uid))) r.push_back({join(shared, uid), top});
    if (mine(own)) r.push_back({own, top});
  }
  g_list_free_full(l, reinterpret_cast<GDestroyNotify>(g_unix_mount_free));
  return r;
}

// trashed = <root>/files/<name>
static bool split(const std::string& trashed, std::string& root, std::string& name) {
  std::string f = parent(trashed);
  if (basename_of(f) != "files") return false;
  root = parent(f); name = basename_of(trashed);
  return !name.empty() && name != "." && name != "..";
}
static bool find_root(const std::string& trashed, TrashRoot& out, std::string& name) {
  std::string root;
  if (!split(trashed, root, name)) return false;
  for (auto& r : trash_roots(false)) if (r.dir == root) { out = r; return true; }
  return false;
}
bool in_trash(const std::string& p) { TrashRoot r; std::string n; return find_root(p, r, n); }
static std::string info_path(const TrashRoot& r, const std::string& name) { return join(join(r.dir, "info"), name + ".trashinfo"); }
void forget_trashinfo(const std::string& trashed) {
  TrashRoot r; std::string n; struct stat st;
  if (find_root(trashed, r, n) && lstat(trashed.c_str(), &st) && errno == ENOENT) unlink(info_path(r, n).c_str());
}

struct Info { std::string path; int64_t at = 0; };
static bool read_info(const TrashRoot& r, const std::string& name, Info& out) {
  Fd f(::open(info_path(r, name).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat st;
  if (!f || fstat(f, &st) || !S_ISREG(st.st_mode)) return false;
  std::string t(64 * 1024, 0); size_t have = 0; ssize_t n;
  while (have < t.size() && (n = read(f, t.data() + have, t.size() - have)) > 0) have += size_t(n);
  t.resize(have);
  bool section = false;
  for (size_t p = 0; p < t.size();) {
    size_t e = t.find('\n', p); if (e == std::string::npos) e = t.size();
    std::string l = t.substr(p, e - p); p = e + 1;
    if (!l.empty() && l.back() == '\r') l.pop_back();
    if (!l.empty() && l[0] == '[') { section = l == "[Trash Info]"; continue; }
    if (!section) continue;
    if (l.rfind("Path=", 0) == 0 && out.path.empty()) {
      if (char* u = g_uri_unescape_string(l.c_str() + 5, nullptr)) { out.path = u; g_free(u); }
    } else if (l.rfind("DeletionDate=", 0) == 0 && !out.at) {
      tm d{}; d.tm_isdst = -1;
      if (strptime(l.c_str() + 13, "%Y-%m-%dT%H:%M:%S", &d)) out.at = int64_t(mktime(&d));
    }
  }
  if (out.path.empty()) return false;
  if (out.path[0] != '/') { if (r.topdir.empty()) return false; out.path = join(r.topdir, out.path); }
  for (size_t p = 0; p < out.path.size();) {            // a hostile volume must not steer a restore elsewhere
    size_t e = out.path.find('/', p); if (e == std::string::npos) e = out.path.size();
    if (out.path.compare(p, e - p, "..") == 0) return false;
    p = e + 1;
  }
  if (!r.topdir.empty() && r.topdir != "/" && out.path.rfind(r.topdir + "/", 0) != 0) return false;
  return !norm(out.path).empty();
}

static std::vector<std::string> mount_paths() {      // reads the mount table only, never a mount
  std::vector<std::string> r;
  GList* l = g_unix_mounts_get(nullptr);
  for (GList* i = l; i; i = i->next) r.push_back(g_unix_mount_get_mount_path(static_cast<GUnixMountEntry*>(i->data)));
  g_list_free_full(l, reinterpret_cast<GDestroyNotify>(g_unix_mount_free));
  return r;
}
// Looks in the home trash and in the trash of the item's own mount; a dead server elsewhere must not hang it.
static std::string locate(const std::string& base, const std::string& from, const struct stat& want) {
  auto hit = [&](const std::string& p, bool& exists) {
    struct stat st; exists = lstat(p.c_str(), &st) == 0;
    return exists && st.st_ino == want.st_ino && st.st_dev == want.st_dev;
  };
  std::string own; size_t best = 0;
  for (auto& m : mount_paths()) if ((from == m || from.rfind(m == "/" ? m : m + "/", 0) == 0) && m.size() >= best) { own = m; best = m.size(); }
  auto roots = trash_roots(true, own);
  for (auto& r : roots) {                                // the names GIO picks: a.b, a.2.b, a.3.b ...
    std::string files = join(r.dir, "files"); bool exists = true;
    for (int i = 1; exists && i < 100000; i++) {
      size_t dot = base.find('.');
      std::string n = i == 1 ? base : dot == std::string::npos ? base + "." + std::to_string(i) : base.substr(0, dot) + "." + std::to_string(i) + base.substr(dot);
      if (hit(join(files, n), exists)) return join(files, n);
    }
  }
  for (auto& r : roots) {
    std::string files = join(r.dir, "files"); std::vector<std::string> names; bool e;
    Fd d = open_dir(files);
    if (!d || list_names(d, names)) continue;
    for (auto& n : names) if (hit(join(files, n), e)) return join(files, n);
  }
  return "";
}
bool trash_path(const std::string& path, std::string& trashed, std::string& err) {
  std::string p = norm(path); struct stat st;
  trashed.clear();
  if (p.empty() || p == "/") { err = "refusing to trash this"; return false; }
  if (lstat(p.c_str(), &st)) { err = kerr(errno); return false; }
  if (is_protected(st)) { err = "refusing to trash this folder"; return false; }
  if (in_trash(p)) { err = "is already in the trash"; return false; }
  GFile* f = g_file_new_for_path(p.c_str()); GError* e = nullptr;
  bool ok = g_file_trash(f, nullptr, &e);
  g_object_unref(f);
  if (!ok) { err = e ? e->message : "cannot be moved to the trash"; g_clear_error(&e); return false; }
  trashed = locate(basename_of(p), p, st);
  return true;
}
bool trash_untrash(const std::string& trashed, const std::string& orig) {
  if (rename_noreplace(AT_FDCWD, trashed, AT_FDCWD, orig)) return false;
  forget_trashinfo(trashed);
  return true;
}
bool do_trash(Ctx& c, const std::string& raw) {
  std::string p = norm(raw), trashed, why; struct stat st{};
  c.current(raw);
  if (!p.empty()) (void)!lstat(p.c_str(), &st);
  if (!trash_path(p, trashed, why)) { c.err(raw, why); return false; }
  if (!trashed.empty()) {
    Step u; u.type = Step::Restore; u.a = trashed; u.b = p; u.dev = st.st_dev; u.ino = st.st_ino; c.steps.push_back(std::move(u));
  }
  c.file();
  return true;
}

static bool mkdirs(const std::string& dir) {
  struct stat st;
  if (stat(dir.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
  if (dir.size() <= 1 || !mkdirs(parent(dir))) return false;
  return mkdir(dir.c_str(), 0777) == 0 || errno == EEXIST;
}
bool do_restore(Ctx& c, const std::string& raw, const std::string* orig, bool make_parent) {
  std::string t = norm(raw), name, to; TrashRoot r; Info info;
  if (t.empty() || !find_root(t, r, name)) { c.err(raw, "is not in the trash"); return false; }
  if (orig) to = *orig;
  else if (!read_info(r, name, info)) { c.err(raw, "its original location is unknown"); return false; }
  else to = norm(info.path);
  if (to.empty() || to == "/") { c.err(raw, "its original location is unknown"); return false; }
  std::string pdir = parent(to);
  if (make_parent && !mkdirs(pdir)) { c.err(to, "the original folder cannot be recreated"); return false; }
  Fd sd = open_dir(parent(t)), dd = open_dir(pdir);
  if (!sd || !dd) { c.err(to, "the original folder is not available"); return false; }
  c.restoring = true;
  std::string out; Res res;
  try { res = transfer(c, {sd, name, t}, {dd, basename_of(to), to}, true, &out); }
  catch (...) { c.restoring = false; forget_trashinfo(t); throw; }
  c.restoring = false;
  forget_trashinfo(t);
  if (!out.empty() && res != Res::Skipped) c.result(out);
  return res == Res::Done;
}

static void empty_trash(Ctx& c) {
  struct Work { Fd files, info; std::string path; std::vector<std::string> names; };
  std::vector<Work> w;
  for (auto& r : trash_roots(false)) {
    Work k; Fd root = open_dir(r.dir);                   // the root may be a user made link, files/ and info/ may not
    if (!root) { if (errno != ENOENT) c.err(r.dir, kerr(errno)); continue; }
    k.files = open_dir_at(root, "files"); k.info = open_dir_at(root, "info"); k.path = join(r.dir, "files");
    if (!k.files) { if (errno != ENOENT) c.err(k.path, kerr(errno)); continue; }
    if (int e = list_names(k.files, k.names)) c.err(k.path, kerr(e));
    for (auto& n : k.names) scan(c, k.files, n);
    w.push_back(std::move(k));
  }
  for (auto& k : w) {
    for (auto& n : k.names) {
      c.check(); c.current(join(k.path, n));
      if (remove_tree(&c, k.files, n, join(k.path, n), true) && k.info) unlinkat(k.info, (n + ".trashinfo").c_str(), 0);
    }
    std::vector<std::string> infos;                      // leftovers without a file; GIO writes info first, so spare recent ones
    if (k.info && list_names(k.info, infos) == 0) for (auto& i : infos) {
      constexpr size_t s = 10; struct stat st, f;
      if (i.size() <= s || i.compare(i.size() - s, s, ".trashinfo")) continue;
      if (fstatat(k.files, i.substr(0, i.size() - s).c_str(), &f, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT) continue;
      if (fstatat(k.info, i.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode) && st.st_mtime < time(nullptr) - 60) unlinkat(k.info, i.c_str(), 0);
    }
  }
}
}  // namespace tk::opsi

namespace tk {
using namespace opsi;
uint64_t op_empty_trash(OpDone d) {
  Spec s; s.kind = OpKind::EmptyTrash; s.title = "Emptying trash"; s.label = "Empty trash"; s.done = std::move(d); s.run = empty_trash;
  return submit(std::move(s));
}
uint64_t op_restore(std::vector<std::string> v, OpDone d) {
  Spec s; s.kind = OpKind::Restore; s.quick = true; s.title = "Restoring " + items_label(v); s.label = "Restore " + items_label(v); s.done = std::move(d);
  s.run = [v = std::move(v)](Ctx& c) { c.total(0, v.size()); for (auto& p : v) { c.check(); do_restore(c, p, nullptr, true); } };
  return submit(std::move(s));
}
std::vector<std::string> trash_dirs_to_watch() {
  std::vector<std::string> r;
  for (auto& t : trash_roots(true)) r.push_back(join(t.dir, "files"));
  return r;
}
void list_trash(std::function<void(std::vector<TrashItem>)> done) {
  spawn_bg([done = std::make_shared<std::function<void(std::vector<TrashItem>)>>(std::move(done))](Cancel& cancel) mutable {
    struct Last { decltype(done)& p; ~Last() { post([q = std::move(p)] {}); } } last_ref{done};   // the callback dies on the ui thread
    std::vector<TrashItem> out;
    for (auto& r : trash_roots(false)) {
      std::string files = join(r.dir, "files"); std::vector<std::string> names;
      Fd d = open_dir(files);
      if (!d) continue;
      list_names(d, names);
      for (auto& n : names) {
        if (cancel.flag) return;
        struct stat st; Info i;
        if (fstatat(d, n.c_str(), &st, AT_SYMLINK_NOFOLLOW)) continue;
        TrashItem t; t.trashed_path = join(files, n);
        if (read_info(r, n, i)) { t.original_path = norm(i.path); t.deleted_at = i.at; }
        t.name = t.original_path.empty() ? n : basename_of(t.original_path);
        t.entry = entry_from(t.name, st);
        if (t.entry.kind == Kind::Link) { struct stat x; if (fstatat(d, n.c_str(), &x, 0)) t.entry.kind = Kind::BrokenLink; else t.entry.link_to_dir = S_ISDIR(x.st_mode); }
        out.push_back(std::move(t));
      }
    }
    std::stable_sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.deleted_at > b.deleted_at; });
    post([done, out = std::move(out)]() mutable { if (*done) (*done)(std::move(out)); });
  });
}
}  // namespace tk

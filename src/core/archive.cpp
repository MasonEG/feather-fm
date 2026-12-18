#include "internal_ops.h"
#include <algorithm>
#include <archive.h>
#include <archive_entry.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <locale.h>
#include <map>
#include <set>
#include <unistd.h>

namespace tk::opsi {
namespace {
bool ends(const std::string& s, const char* e) {
  size_t n = strlen(e);
  return s.size() > n && strcasecmp(s.c_str() + s.size() - n, e) == 0;
}
const char* const kArchives[] = {".tar.gz", ".tar.xz", ".tar.zst", ".tar.bz2", ".tar.lz4", ".tar.lzma", ".tar.lz", ".tar.Z", ".tgz", ".txz", ".tzst", ".tbz2", ".tbz",
                                 ".tar", ".zip", ".7z", ".rar", ".jar", ".cpio", ".iso", ".cab", ".lzh", ".lha", ".xar", ".rpm", ".deb", ".cbz", ".cbr", ".cb7",
                                 ".gz", ".xz", ".bz2", ".zst", ".lz4", ".lzma"};
constexpr size_t kRawFrom = std::size(kArchives) - 6;        // single compressed files

// libarchive converts names through the thread locale; "C" would reject every non ASCII name.
struct Utf8Locale {
  locale_t mine = newlocale(LC_CTYPE_MASK, "C.UTF-8", locale_t(0)), old = mine ? uselocale(mine) : locale_t(0);
  ~Utf8Locale() { if (mine) { uselocale(old); freelocale(mine); } }
};
std::string aerr(archive* a) {
  int e = archive_errno(a); const char* s = archive_error_string(a);
  return s && *s ? s : e > 0 ? kerr(e) : "the archive is damaged or not supported";
}
bool is_full(archive* a) { int e = archive_errno(a); return e == ENOSPC || e == EDQUOT; }

// ===================================================================== compress
struct Writer {
  Ctx& c; archive* a; struct stat self{}; size_t written = 0;
  bool add(int dfd, const std::string& name, const std::string& path, const std::string& rel) {
    c.check(); c.current(path);
    struct stat st;
    if (fstatat(dfd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW)) { c.err(path, kerr(errno)); return false; }
    if (st.st_dev == self.st_dev && st.st_ino == self.st_ino) return true;      // the archive being written
    struct EntryDel { void operator()(archive_entry* e) const { archive_entry_free(e); } };
    std::unique_ptr<archive_entry, EntryDel> e(archive_entry_new());
    Fd f;
    if (S_ISREG(st.st_mode)) {
      f = Fd(::openat(dfd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
      if (!f || fstat(f, &st)) { c.err(path, kerr(errno)); return false; }
      if (!S_ISREG(st.st_mode)) { c.err(path, "changed while being read"); return false; }
    } else if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) { c.err(path, "special files cannot be archived"); return false; }
    archive_entry_copy_stat(e.get(), &st);
    archive_entry_set_nlink(e.get(), 1);
    archive_entry_copy_pathname(e.get(), (S_ISDIR(st.st_mode) ? rel + "/" : rel).c_str());
    if (S_ISLNK(st.st_mode)) {
      char t[PATH_MAX + 1]; ssize_t n = readlinkat(dfd, name.c_str(), t, PATH_MAX);
      if (n < 0) { c.err(path, kerr(errno)); return false; }
      t[n] = 0; archive_entry_copy_symlink(e.get(), t); archive_entry_set_size(e.get(), 0);
    }
    if (S_ISDIR(st.st_mode)) archive_entry_set_size(e.get(), 0);
    int r = archive_write_header(a, e.get());
    if (r == ARCHIVE_FATAL) throw Fatal{path + ": " + aerr(a)};
    if (r < ARCHIVE_WARN) { c.err(path, aerr(a)); return false; }
    written++;
    bool ok = true;
    if (S_ISREG(st.st_mode)) {
      uint64_t left = uint64_t(st.st_size); char* b = c.buffer(256 * 1024);
      while (left) {
        c.check();
        ssize_t n = read(f, b, size_t(std::min<uint64_t>(left, 256 * 1024)));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {                       // the header promised more: an entry that looks complete would be a lie
          c.err(path, n < 0 ? kerr(errno) : "became shorter while being read; it is incomplete in the archive"); ok = false; break;
        }
        for (ssize_t w = 0; w < n;) {
          la_ssize_t k = archive_write_data(a, b + w, size_t(n - w));
          if (k <= 0) throw Fatal{path + ": " + aerr(a)};
          w += k;
        }
        left -= uint64_t(n); c.bytes(uint64_t(n));
      }
    }
    if (archive_write_finish_entry(a) == ARCHIVE_FATAL) throw Fatal{path + ": " + aerr(a)};
    c.file();
    if (S_ISDIR(st.st_mode)) {
      Fd d = open_dir_at(dfd, name); std::vector<std::string> names;
      int er = d ? list_names(d, names) : errno;
      if (er) { c.err(path, kerr(er)); return false; }
      std::sort(names.begin(), names.end());
      for (auto& n : names) ok &= add(d, n, join(path, n), rel + "/" + n);
    }
    return ok;
  }
};

void compress(Ctx& c, const std::vector<std::string>& src, const std::string& raw_out) {
  std::string out = norm(raw_out), why;
  std::string name = out.empty() ? "" : basename_of(out), dir = out.empty() ? "" : parent(out);
  if (!valid_name(name, why)) { c.err(raw_out, why); return; }
  int kind = ends(name, ".zip") ? 1 : ends(name, ".7z") ? 2 : ends(name, ".tar.gz") ? 3 : ends(name, ".tar.xz") ? 4 : ends(name, ".tar.zst") ? 5 : 0;
  if (!kind) { c.err(out, "unsupported archive type"); return; }
  Fd dd = open_dir(dir);
  if (!dd) { c.err(dir, kerr(errno)); return; }
  bool replace = false; struct stat old;
  if (fstatat(dd, name.c_str(), &old, AT_SYMLINK_NOFOLLOW) == 0) {
    switch (c.ask(out, out, old, old)) {
      case Conflict::Replace: replace = true; break;
      case Conflict::KeepBoth: name = unique_name(dd, name, false); break;
      default: return;
    }
  }
  for (auto& s : src) { std::string p = norm(s); if (p.empty() || p == "/") continue; Fd pd = open_dir(parent(p)); if (pd) scan(c, pd, basename_of(p)); }
  std::string tmp = temp_name();
  Fd f(::openat(dd, tmp.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666));
  if (!f) { c.err(out, errno); return; }
  TempGuard guard(dd, tmp);
  Utf8Locale loc;
  // Abandoning a writer: archive_write_fail() would leak the whole compressor (64 MB for xz) in libarchive 3.7, so
  // instead every further write fails, which ends the implicit close in archive_write_free() quickly. Zip frees its
  // deflate state only when an entry ends well, and has nothing to pad, so there the rest is discarded instead.
  struct Aw {
    archive* a = archive_write_new(); int fd; bool zip, dead = false;
    Aw(int f, bool z) : fd(f), zip(z) {}
    Aw(const Aw&) = delete;
    ~Aw() { dead = true; if (a) archive_write_free(a); }
    static la_ssize_t write(archive* a, void* self, const void* b, size_t n) {
      auto* w = static_cast<Aw*>(self); ssize_t k = -1;
      if (w->dead && w->zip) return la_ssize_t(n);
      errno = ECANCELED;
      if (!w->dead) do k = ::write(w->fd, b, n); while (k < 0 && errno == EINTR);
      if (k <= 0) { archive_set_error(a, k ? errno : EIO, "%s", kerr(k ? errno : EIO).c_str()); return -1; }
      return k;
    }
  } w(f, kind == 1);
  auto must = [&](int r) { if (r < ARCHIVE_WARN) throw Fatal{out + ": " + aerr(w.a)}; };
  if (kind == 1) { must(archive_write_set_format_zip(w.a)); archive_write_set_options(w.a, "zip:hdrcharset=UTF-8"); }
  else if (kind == 2) must(archive_write_set_format_7zip(w.a));
  else {
    must(archive_write_set_format_pax_restricted(w.a));
    must(kind == 3 ? archive_write_add_filter_gzip(w.a) : kind == 4 ? archive_write_add_filter_xz(w.a) : archive_write_add_filter_zstd(w.a));
  }
  archive_write_set_bytes_in_last_block(w.a, 1);
  must(archive_write_open2(w.a, &w, nullptr, Aw::write, nullptr, nullptr));
  Writer wr{c, w.a, {}};
  if (fstat(f, &wr.self)) { c.err(out, errno); return; }
  std::set<std::string> used;
  for (auto& s : src) {
    c.check();
    std::string p = norm(s);
    if (p.empty() || p == "/") { c.err(s, "cannot be archived"); continue; }
    Fd pd = open_dir(parent(p)); struct stat st;
    std::string n = basename_of(p), rel = n;
    if (!pd || fstatat(pd, n.c_str(), &st, AT_SYMLINK_NOFOLLOW)) { c.err(p, kerr(errno)); continue; }
    for (int i = 1; !used.insert(rel).second; i++) rel = copy_name(n, S_ISDIR(st.st_mode), i);     // same name from two folders
    wr.add(pd, n, p, rel);
  }
  if (!wr.written) return;                   // nothing could be read: no empty archive
  if (archive_write_close(w.a) < ARCHIVE_WARN) throw Fatal{out + ": " + aerr(w.a)};
  archive_write_free(w.a); w.a = nullptr;
  if (fsync(f)) { c.err(out, errno); return; }
  if (int e = f.close_checked()) { c.err(out, e); return; }
  c.check();
  std::string got = commit(c, dd, tmp, name, dir, replace);
  if (got.empty()) return;
  guard.armed = false;
  std::string path = join(dir, got);
  c.steps.push_back(trash_step(path));
  c.result(path);
}

// ===================================================================== extract
// libarchive only parses. Everything is written below a private temp folder through per component
// O_NOFOLLOW opens, and links are created last, so no entry can be written through a link.
using Parts = std::vector<std::string>;
bool split_safe(const std::string& p, Parts& out, std::string& why) {
  out.clear();
  if (!p.empty() && p[0] == '/') { why = "absolute path in the archive; skipped"; return false; }
  for (size_t i = 0; i <= p.size();) {
    size_t e = p.find('/', i); if (e == std::string::npos) e = p.size();
    std::string k = p.substr(i, e - i); i = e + 1;
    if (k.empty() || k == ".") continue;
    if (k == "..") { why = "path leaves the archive (\"..\"); skipped"; return false; }
    if (k.size() > NAME_MAX) { why = "the name is too long"; return false; }
    out.push_back(k);
  }
  return true;
}
// A link target may climb with leading ".." only, never above the extracted item.
bool link_safe(const Parts& at, const std::string& target, const std::string& single_top) {
  if (target.empty() || target[0] == '/') return false;
  size_t ups = 0; Parts down;
  for (size_t i = 0; i <= target.size();) {
    size_t e = target.find('/', i); if (e == std::string::npos) e = target.size();
    std::string k = target.substr(i, e - i); i = e + 1;
    if (k.empty() || k == ".") continue;
    if (k == "..") { if (!down.empty()) return false; ups++; } else down.push_back(k);
  }
  size_t depth = at.size() - 1;
  if (ups > depth) return false;
  if (!single_top.empty() && ups == depth) return !down.empty() && down[0] == single_top;
  return true;
}

struct Extractor {
  Ctx& c; int root;
  struct Meta { Parts p; mode_t mode; timespec ts[2]; bool has_time; };
  struct Link { Parts p; std::string target; timespec ts[2]; bool has_time; };
  std::map<std::string, Meta> dirs; std::map<std::string, Link> links;
  mode_t mask = 022;

  static std::string str(const Parts& p) { std::string s; for (auto& k : p) s += (s.empty() ? "" : "/") + k; return s; }
  Fd walk(const Parts& p, size_t n, bool create) {
    Fd d(::openat(root, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (size_t i = 0; d && i < n; i++) {
      if (create && mkdirat(d, p[i].c_str(), 0700) && errno != EEXIST) return Fd();
      Fd next = open_dir_at(d, p[i]);
      if (!next) { int e = errno; d.reset(); errno = e; return Fd(); }
      d = std::move(next);
    }
    return d;
  }
  static void times(archive_entry* e, timespec (&ts)[2], bool& has) {
    has = archive_entry_mtime_is_set(e);
    ts[0] = ts[1] = {archive_entry_mtime(e), archive_entry_mtime_nsec(e)};
  }
  // ARCHIVE_FATAL aborts the extraction; anything else has been reported
  int entry(archive* a, archive_entry* e, const std::string& raw_name) {
    const char* n = raw_name.empty() ? archive_entry_pathname(e) : raw_name.c_str();
    if (!n) n = archive_entry_pathname_utf8(e);
    std::string show = n ? n : "(unreadable name)", why; Parts p;
    if (!n) { c.err(show, "the name cannot be decoded"); return ARCHIVE_OK; }
    c.current(show);
    if (!split_safe(show, p, why)) { c.err(show, why); return ARCHIVE_OK; }
    mode_t type = archive_entry_filetype(e), perm = archive_entry_perm(e) & 0777;
    if (!raw_name.empty()) { type = AE_IFREG; perm = 0; }
    const char* hl = archive_entry_hardlink(e);
    if (p.empty()) return ARCHIVE_OK;                    // "./"
    if (p.size() > 400) { c.err(show, "is nested too deeply"); return ARCHIVE_OK; }
    for (size_t i = 1; i < p.size(); i++) if (links.count(str(Parts(p.begin(), p.begin() + long(i))))) { c.err(show, "would be written through a link; skipped"); return ARCHIVE_OK; }
    std::string key = str(p);
    if (type == AE_IFDIR && !hl) {
      if (links.count(key)) { c.err(show, "appears twice in the archive; skipped"); return ARCHIVE_OK; }
      Fd d = walk(p, p.size(), true);
      if (!d) { c.err(show, errno); return ARCHIVE_OK; }
      Meta m; m.p = p; m.mode = (perm ? perm & ~mask : 0777 & ~mask) | 0700; times(e, m.ts, m.has_time); dirs[key] = m;
      c.file(); return ARCHIVE_OK;
    }
    if (!hl && type != AE_IFREG && type != AE_IFLNK) { c.err(show, "special files are not extracted"); return ARCHIVE_OK; }
    Fd d = walk(p, p.size() - 1, true);
    if (!d) { c.err(show, errno); return ARCHIVE_OK; }
    links.erase(key);                                    // like tar, a later entry wins over an earlier one
    if (unlinkat(d, p.back().c_str(), 0) && errno != ENOENT) { c.err(show, errno == EISDIR ? "a folder of this name is in the archive, too" : kerr(errno)); return ARCHIVE_OK; }
    if (hl) {
      Parts t;
      if (!split_safe(hl, t, why) || t.empty()) { c.err(show, "hard link leaves the archive; skipped"); return ARCHIVE_OK; }
      if (auto it = links.find(str(t)); it != links.end()) { Link l = it->second; if (t.size() != p.size()) { c.err(show, "hard link to a symbolic link; skipped"); return ARCHIVE_OK; } l.p = p; links[key] = l; c.file(); return ARCHIVE_OK; }
      Fd td = walk(t, t.size() - 1, false); struct stat st;
      if (!td || fstatat(td, t.back().c_str(), &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) { c.err(show, "hard link to a missing file; skipped"); return ARCHIVE_OK; }
      if (linkat(td, t.back().c_str(), d, p.back().c_str(), 0)) { c.err(show, errno); return ARCHIVE_OK; }
      c.file(); return ARCHIVE_OK;                       // data of "link with body" entries is already in the target
    }
    if (type == AE_IFLNK) {
      const char* t = archive_entry_symlink(e);
      if (!t) { c.err(show, "the link target cannot be decoded"); return ARCHIVE_OK; }
      Link l; l.p = p; l.target = t; times(e, l.ts, l.has_time); links[key] = l;
      c.file(); return ARCHIVE_OK;
    }
    Fd f(::openat(d, p.back().c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!f) { c.err(show, errno); return ARCHIVE_OK; }
    int r = ARCHIVE_OK; la_int64_t size = 0;
    for (;;) {
      c.check();
      const void* b; size_t len; la_int64_t off;
      r = archive_read_data_block(a, &b, &len, &off);
      if (r == ARCHIVE_EOF) { r = ARCHIVE_OK; break; }
      if (r == ARCHIVE_RETRY) continue;
      if (r != ARCHIVE_OK) break;
      for (size_t w = 0; w < len;) {
        ssize_t k = pwrite(f, static_cast<const char*>(b) + w, len - w, off + la_int64_t(w));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { c.err(show, k ? errno : EIO); unlinkat(d, p.back().c_str(), 0); return ARCHIVE_OK; }
        w += size_t(k);
      }
      size = std::max(size, off + la_int64_t(len));
      c.bytes_abs(uint64_t(std::max<la_int64_t>(0, archive_filter_bytes(a, -1))));
    }
    if (r != ARCHIVE_OK) {                               // damaged or encrypted: no partial file
      unlinkat(d, p.back().c_str(), 0);
      c.err(show, archive_entry_is_data_encrypted(e) ? "is password protected, which is not supported" : aerr(a));
      return r == ARCHIVE_FATAL ? r : ARCHIVE_OK;
    }
    if (archive_entry_size_is_set(e) && raw_name.empty()) size = std::max(size, archive_entry_size(e));
    timespec ts[2]; bool has; times(e, ts, has);
    int er = ftruncate(f, size) ? errno : 0;
    if (!er && fchmod(f, (perm ? perm : 0666) & ~mask) && errno != EPERM && errno != EOPNOTSUPP) er = errno;
    if (has) (void)!futimens(f, ts);
    if (int ce = f.close_checked(); !er) er = ce;
    if (er) { unlinkat(d, p.back().c_str(), 0); c.err(show, er); return ARCHIVE_OK; }
    c.file();
    return ARCHIVE_OK;
  }
  void finish(const std::string& single_top) {
    for (auto& [k, l] : links) {
      if (!link_safe(l.p, l.target, single_top)) { c.err(k, "link points outside the archive (" + l.target + "); skipped"); continue; }
      Fd d = walk(l.p, l.p.size() - 1, true);
      if (!d || symlinkat(l.target.c_str(), d, l.p.back().c_str())) { c.err(k, errno); continue; }
      if (l.has_time) (void)!utimensat(d, l.p.back().c_str(), l.ts, AT_SYMLINK_NOFOLLOW);
    }
    for (auto it = dirs.rbegin(); it != dirs.rend(); ++it) {     // children sort after their parents
      Fd d = walk(it->second.p, it->second.p.size(), false);
      if (!d) continue;
      (void)!fchmod(d, it->second.mode);
      if (it->second.has_time) (void)!futimens(d, it->second.ts);
    }
  }
};

mode_t current_umask() {                                 // umask(2) itself is racy across threads
  mode_t m = 022;
  if (FILE* f = fopen("/proc/self/status", "re")) {
    char b[256]; unsigned v;
    while (fgets(b, sizeof b, f)) if (sscanf(b, "Umask: %o", &v) == 1) m = v;
    fclose(f);
  }
  return m;
}
std::string stem(const std::string& name) {
  for (auto* e : kArchives) if (ends(name, e)) return name.substr(0, name.size() - strlen(e));
  size_t d = name.rfind('.');
  return d == std::string::npos || d == 0 ? name : name.substr(0, d);
}

void extract(Ctx& c, const std::string& path, const std::string& to) {
  std::string dst = norm(to), name = basename_of(path);
  Fd in(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC)), dd = open_dir(dst); struct stat st;
  if (!in || fstat(in, &st)) { c.err(path, kerr(errno)); return; }
  if (!S_ISREG(st.st_mode)) { c.err(path, "is not an archive"); return; }
  if (!dd) { c.err(dst, kerr(errno)); return; }
  c.total(uint64_t(st.st_size), 0);
  bool raw = std::any_of(std::begin(kArchives) + kRawFrom, std::end(kArchives), [&](const char* e) { return ends(name, e); }) &&
             !std::any_of(std::begin(kArchives), std::begin(kArchives) + kRawFrom, [&](const char* e) { return ends(name, e); });
  Utf8Locale loc;
  struct Ar { archive* a = archive_read_new(); ~Ar() { archive_read_free(a); } } r;
  archive* a = r.a;
  // Chosen one by one: "all" would include mtree, which reads other files, and external helper programs.
  for (auto f : {archive_read_support_filter_gzip, archive_read_support_filter_bzip2, archive_read_support_filter_xz, archive_read_support_filter_lzma, archive_read_support_filter_zstd,
                 archive_read_support_filter_lz4, archive_read_support_filter_lzip, archive_read_support_filter_compress, archive_read_support_filter_rpm}) f(a);
  if (raw) { archive_read_support_format_raw(a); archive_read_support_format_empty(a); }
  else for (auto f : {archive_read_support_format_zip, archive_read_support_format_tar, archive_read_support_format_7zip, archive_read_support_format_rar, archive_read_support_format_rar5,
                      archive_read_support_format_cpio, archive_read_support_format_iso9660, archive_read_support_format_ar, archive_read_support_format_cab, archive_read_support_format_xar,
                      archive_read_support_format_lha}) f(a);
  if (archive_read_open_fd(a, in, 128 * 1024) != ARCHIVE_OK) { c.err(path, aerr(a)); return; }
  std::string tmp = temp_name();
  if (mkdirat(dd, tmp.c_str(), 0700)) { c.err(dst, errno); return; }
  TempGuard guard(dd, tmp);
  Fd root = open_dir_at(dd, tmp);
  if (!root) { c.err(dst, kerr(errno)); return; }
  Extractor x{c, root, {}, {}, current_umask()};
  for (;;) {
    c.check();
    archive_entry* e; int k = archive_read_next_header(a, &e);
    if (k == ARCHIVE_EOF) break;
    if (k == ARCHIVE_RETRY) continue;
    if (k < ARCHIVE_WARN) { if (is_full(a)) throw Fatal{path + ": " + aerr(a)}; c.err(path, aerr(a)); return; }   // a damaged archive extracts nothing
    if (x.entry(a, e, raw ? stem(name) : "") == ARCHIVE_FATAL) return;
  }
  // one file or folder at the top goes straight to dst, several get a folder of their own
  std::vector<std::string> tops; struct stat ts{};
  if (int e = list_names(root, tops)) { c.err(dst, kerr(e)); return; }
  std::set<std::string> all(tops.begin(), tops.end());
  for (auto& [k, l] : x.links) all.insert(l.p[0]);
  if (all.empty()) { if (!c.errors()) c.err(path, "the archive is empty"); return; }
  bool single = all.size() == 1 && tops.size() == 1 && fstatat(root, tops[0].c_str(), &ts, AT_SYMLINK_NOFOLLOW) == 0;
  x.finish(single ? tops[0] : "");
  tops.resize(single ? 1 : 0);
  if (!single && (list_names(root, tops) || tops.empty())) return;   // every entry was refused and reported
  c.check();
  std::string want = single ? tops[0] : stem(name), got;
  bool dir = !single || S_ISDIR(ts.st_mode);
  if (single) {                                          // step out of the private folder first
    std::string t2 = temp_name();
    if (int e = rename_noreplace(root, tops[0], dd, t2)) {
      // moving a read only folder between parents needs write permission on it; entry() always grants it
      c.err(dst, e); return;
    }
    TempGuard g2(dd, t2);
    if (fstatat(dd, want.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) want = unique_name(dd, want, dir);
    got = commit(c, dd, t2, want, dst, false);
    if (!got.empty()) g2.armed = false;
  } else {
    (void)!fchmod(root, 0777 & ~x.mask);
    if (fstatat(dd, want.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0) want = unique_name(dd, want, dir);
    got = commit(c, dd, tmp, want, dst, false);
    if (!got.empty()) guard.armed = false;
  }
  if (got.empty()) return;
  std::string out = join(dst, got);
  c.steps.push_back(trash_step(out));
  c.bytes_abs(uint64_t(std::max<off_t>(0, lseek(in, 0, SEEK_END))));
  c.result(out);
}
}  // namespace
}  // namespace tk::opsi

namespace tk {
using namespace opsi;
bool is_archive(const std::string& name) { return std::any_of(std::begin(kArchives), std::end(kArchives), [&](const char* e) { return ends(name, e); }); }
uint64_t op_compress(std::vector<std::string> src, std::string out, OpDone d) {
  Spec s; s.kind = OpKind::Compress; s.title = "Compressing " + items_label(src); s.label = "Compress " + items_label(src); s.done = std::move(d);
  s.run = [src = std::move(src), out = std::move(out)](Ctx& c) { compress(c, src, out); };
  return submit(std::move(s));
}
uint64_t op_extract(std::string path, std::string dst, OpDone d) {
  Spec s; s.kind = OpKind::Extract; s.title = "Extracting " + items_label({path}); s.label = "Extract " + items_label({path}); s.done = std::move(d);
  s.run = [=](Ctx& c) { extract(c, path, dst); };
  return submit(std::move(s));
}
}  // namespace tk

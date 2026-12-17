// Formatting, paths, text folding.
#include "internal_read.h"
#include <cstdio>
#include <cstring>
#include <gio/gio.h>
#include <grp.h>
#include <mutex>
#include <pwd.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>

namespace tk {
namespace rd {
uint32_t decode(const unsigned char*& p, const unsigned char* end) {
  unsigned c = *p;
  if (c < 0x80) return ++p, c;
  int n = c >= 0xC2 && c < 0xE0 ? 1 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xF0 && c < 0xF5 ? 3 : 0;
  if (n && end - p > n) {
    uint32_t v = c & (0x3F >> n);
    int i = 1;
    for (; i <= n && (p[i] & 0xC0) == 0x80; i++) v = v << 6 | (p[i] & 0x3F);
    static const uint32_t min[] = {0, 0x80, 0x800, 0x10000};
    if (i > n && v >= min[n] && v <= 0x10FFFF && (v < 0xD800 || v > 0xDFFF)) return p += n + 1, v;
  }
  return ++p, 0x110000 + c;
}

uint32_t lower(uint32_t c) {
  if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + 32 : c;
  return c < 0x110000 ? g_unichar_tolower(c) : c;
}

std::string fold(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  auto p = reinterpret_cast<const unsigned char*>(s.data()), end = p + s.size();
  while (p < end) {
    uint32_t c = lower(decode(p, end));
    if (c < 0x80) out += char(c);
    else if (c >= 0x110000) out += char(c - 0x110000);
    else {
      char b[6];
      out.append(b, size_t(g_unichar_to_utf8(c, b)));
    }
  }
  return out;
}

static std::string env_dir(const char* var, const char* fallback) {
  const char* v = getenv(var);
  return v && v[0] == '/' ? v : join(home_dir(), fallback);
}
std::string config_dir() { return env_dir("XDG_CONFIG_HOME", ".config"); }
std::string data_dir() { return env_dir("XDG_DATA_HOME", ".local/share"); }
std::string errno_text(int e) { return g_strerror(e); }
}  // namespace rd

std::string fmt_size(uint64_t n) {
  if (n < 1024) return std::to_string(n);
  static const char u[] = "KMGTPE";
  double v = double(n) / 1024;
  int i = 0;
  while (v >= 1023.95 && i < 5) v /= 1024, i++;
  char b[32];
  std::snprintf(b, sizeof b, "%.1f%c", v, u[i]);
  return b;
}

std::string fmt_time(int64_t t) {
  time_t tt = time_t(t);
  tm r;
  char b[64];
  if (!localtime_r(&tt, &r) || !std::strftime(b, sizeof b, "%Y-%m-%d %H:%M", &r)) return "?";
  return b;
}

std::string fmt_mode(uint32_t m) {
  std::string s = "----------";
  s[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : '-';
  for (int i = 0; i < 9; i++)
    if (m & (0400u >> i)) s[size_t(i) + 1] = "rwx"[i % 3];
  if (m & S_ISUID) s[3] = m & 0100 ? 's' : 'S';
  if (m & S_ISGID) s[6] = m & 0010 ? 's' : 'S';
  if (m & S_ISVTX) s[9] = m & 0001 ? 't' : 'T';
  return s;
}

namespace {
struct Names {
  std::mutex m;
  std::unordered_map<uint32_t, std::string> users, groups;
};
Names& names() { static auto* n = new Names; return *n; }

// list_dir and search look ids up on their workers first, so the ui thread normally hits the cache.
template <class Look>
std::string cached(std::unordered_map<uint32_t, std::string> Names::*map, uint32_t id, Look look) {
  Names& n = names();
  {
    std::lock_guard l(n.m);
    auto it = (n.*map).find(id);
    if (it != (n.*map).end()) return it->second;
  }
  std::string s = look();
  if (s.empty()) s = std::to_string(id);
  std::lock_guard l(n.m);
  return (n.*map)[id] = s;
}
}  // namespace

std::string owner_name(uint32_t uid) {
  return cached(&Names::users, uid, [&]() -> std::string {
    char buf[4096];
    passwd pw, *r = nullptr;
    return getpwuid_r(uid, &pw, buf, sizeof buf, &r) == 0 && r ? r->pw_name : "";
  });
}
std::string group_name(uint32_t gid) {
  return cached(&Names::groups, gid, [&]() -> std::string {
    std::vector<char> buf(16384);
    group gr, *r = nullptr;
    return getgrgid_r(gid, &gr, buf.data(), buf.size(), &r) == 0 && r ? r->gr_name : "";
  });
}
void rd::warm_names(uint32_t uid, uint32_t gid) {
  thread_local uint32_t u = ~0u, g = ~0u;
  if (uid != u) owner_name(u = uid);
  if (gid != g) group_name(g = gid);
}

std::string home_dir() {
  const char* h = getenv("HOME");
  return h && h[0] == '/' ? h : g_get_home_dir();
}

std::string join(const std::string& dir, const std::string& name) {
  if (dir.empty()) return name;
  if (name.empty()) return dir;
  return dir.back() == '/' ? dir + name : dir + "/" + name;
}

static std::string_view no_slash(const std::string& p) {
  std::string_view v = p;
  while (v.size() > 1 && v.back() == '/') v.remove_suffix(1);
  return v;
}
std::string parent(const std::string& path) {
  auto v = no_slash(path);
  size_t i = v.rfind('/');
  if (i == v.npos) return ".";
  while (i > 0 && v[i - 1] == '/') i--;
  return i ? std::string(v.substr(0, i)) : "/";
}
std::string basename_of(const std::string& path) {
  auto v = no_slash(path);
  return v == "/" ? "/" : std::string(v.substr(v.rfind('/') + 1));
}

static bool has_scheme(const std::string& s) {
  size_t i = s.find("://");
  if (i == s.npos || i == 0 || !g_ascii_isalpha(s[0])) return false;
  for (size_t k = 0; k < i; k++)
    if (!g_ascii_isalnum(s[k]) && !strchr("+-.", s[k])) return false;
  return true;
}

std::string expand_path(const std::string& typed, const std::string& cwd) {
  std::string t = typed;
  while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
  if (t.empty()) return cwd;
  if (has_scheme(t)) {
    if (g_ascii_strncasecmp(t.c_str(), "file:", 5)) return t;
    std::string p = uri_to_path(t);
    if (p.empty()) return t;
    t = p;
  } else if (t[0] == '~') {
    size_t e = std::min(t.find('/'), t.size());
    std::string user = t.substr(1, e - 1), home;
    if (user.empty()) home = home_dir();
    else {
      char buf[4096];
      passwd pw, *r = nullptr;
      if (getpwnam_r(user.c_str(), &pw, buf, sizeof buf, &r) == 0 && r) home = r->pw_dir;
    }
    t = home.empty() ? join(cwd, t) : home + t.substr(e);
  } else if (t[0] != '/') t = join(cwd, t);
  // Lexical clean-up, like a shell's logical cd.
  std::vector<std::string> parts;
  for (size_t i = 0; i < t.size();) {
    size_t e = std::min(t.find('/', i), t.size());
    std::string s = t.substr(i, e - i);
    i = e + 1;
    if (s.empty() || s == ".") continue;
    if (s != "..") parts.push_back(std::move(s));
    else if (!parts.empty()) parts.pop_back();
  }
  std::string out;
  for (auto& s : parts) out += "/" + s;
  return out.empty() ? "/" : out;
}

std::string to_utf8_display(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  auto p = reinterpret_cast<const unsigned char*>(raw.data()), end = p + raw.size();
  while (p < end) {
    auto s = p;
    if (rd::decode(p, end) >= 0x110000) out += "\xEF\xBF\xBD";
    else out.append(reinterpret_cast<const char*>(s), size_t(p - s));
  }
  return out;
}

std::string path_to_uri(const std::string& path) {
  if (path.empty() || path[0] != '/') return path;  // already a uri, or a special location
  char* u = g_filename_to_uri(path.c_str(), nullptr, nullptr);
  std::string s = u ? u : "";
  g_free(u);
  return s;
}

std::string uri_to_path(const std::string& uri) {
  if (!uri.empty() && uri[0] == '/') return uri;
  char* p = g_filename_from_uri(uri.c_str(), nullptr, nullptr);
  std::string s = p ? p : "";
  g_free(p);
  return s;
}
}  // namespace tk

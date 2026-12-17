// Recursive filename and content search.
#include "internal_read.h"
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tk {
namespace {
using Clock = std::chrono::steady_clock;
using sv = std::string_view;
constexpr size_t kMaxContent = 4 << 20;  // bytes of each file that are searched

struct Pattern {
  std::string q;  // folded
  bool glob = false, ascii = true;
};

// * and ? over folded utf-8; linear backtracking.
bool glob_match(sv p, sv s) {
  size_t i = 0, j = 0, star = sv::npos, mark = 0;
  while (j < s.size()) {
    if (i < p.size() && p[i] == '*') star = i++, mark = j;
    else if (i < p.size() && p[i] == '?') {
      i++, j++;
      while (j < s.size() && (static_cast<unsigned char>(s[j]) & 0xC0) == 0x80) j++;
    } else if (i < p.size() && p[i] == s[j]) i++, j++;
    else if (star != sv::npos) i = star + 1, j = ++mark;
    else return false;
  }
  while (i < p.size() && p[i] == '*') i++;
  return i == p.size();
}

bool name_matches(const Pattern& p, const char* name) {
  std::string f = rd::fold(name);
  return p.glob ? glob_match(p.q, f) : f.find(p.q) != f.npos;
}

// Offset of a match inside a raw line, or npos.
size_t find_in(const Pattern& p, sv s) {
  if (p.glob) return glob_match("*" + p.q + "*", rd::fold(s)) ? 0 : sv::npos;
  if (!p.ascii) {
    std::string f = rd::fold(s);
    size_t at = f.find(p.q);
    return at == f.npos ? sv::npos : std::min(at, s.size());  // folding may shift it slightly: display only
  }
  auto low = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
  const char q0 = p.q[0];
  size_t n = p.q.size();
  for (size_t i = 0; i + n <= s.size(); i++) {
    if (low(s[i]) != q0) continue;
    size_t k = 1;
    while (k < n && low(s[i + k]) == p.q[k]) k++;
    if (k == n) return i;
  }
  return sv::npos;
}

std::string make_snippet(sv line, size_t at, size_t number) {
  auto cont = [&](size_t i) { return i < line.size() && (static_cast<unsigned char>(line[i]) & 0xC0) == 0x80; };
  size_t b = at > 40 ? at - 40 : 0;
  while (b > 0 && cont(b)) b--;
  while (b < at && (line[b] == ' ' || line[b] == '\t')) b++;
  size_t e = std::min(line.size(), b + 160);
  while (e < line.size() && cont(e)) e++;
  while (e > b && (line[e - 1] == '\r' || line[e - 1] == ' ')) e--;
  std::string s = to_utf8_display(std::string(line.substr(b, e - b)));
  for (char& c : s)
    if (static_cast<unsigned char>(c) < 0x20) c = ' ';
  return std::to_string(number) + ": " + s;
}

bool content_matches(int dfd, const char* name, const Pattern& p, std::vector<char>& buf, const Cancel& c, std::string& snippet) {
  int fd = openat(dfd, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
  if (fd < 0) return false;
  size_t len = 0;
  struct stat st;
  bool text = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
  while (text && len < kMaxContent && !c.flag && !rd::quitting()) {
    size_t chunk = std::min<size_t>(len ? 256 << 10 : 8 << 10, kMaxContent - len);
    if (buf.size() < len + chunk) buf.resize(len + chunk);
    ssize_t n = read(fd, buf.data() + len, chunk);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    if (std::memchr(buf.data() + len, 0, size_t(n))) text = false;  // binary
    len += size_t(n);
  }
  close(fd);
  if (!text || c.flag) return false;
  sv s(buf.data(), len);
  if (p.ascii && !p.glob) {  // whole buffer at once, then locate the line
    size_t at = find_in(p, s);
    if (at == sv::npos) return false;
    size_t b = at ? s.rfind('\n', at - 1) : sv::npos;
    b = b == sv::npos ? 0 : b + 1;
    size_t e = std::min(s.find('\n', at), s.size()), number = 1;
    for (size_t i = 0; i < b; i++) number += s[i] == '\n';
    snippet = make_snippet(s.substr(b, e - b), at - b, number);
    return true;
  }
  size_t number = 1;
  for (size_t i = 0; i < s.size() && !c.flag; number++) {
    size_t e = std::min(s.find('\n', i), s.size());
    size_t at = find_in(p, s.substr(i, e - i));
    if (at != sv::npos) {
      snippet = make_snippet(s.substr(i, e - i), at, number);
      return true;
    }
    i = e + 1;
  }
  return false;
}

// Returns true if there were more hits than the limit.
bool walk(const std::string& root, const SearchOpts& o, const Cancel& c, const std::function<void(std::vector<Hit>)>& emit) {
  Pattern p;
  p.q = rd::fold(o.query);
  if (p.q.empty()) return false;
  p.glob = p.q.find_first_of("*?") != p.q.npos;
  for (char ch : p.q) p.ascii &= static_cast<unsigned char>(ch) < 0x80;

  // Other network mounts are left alone unless the search starts inside one.
  std::vector<std::string> skip = {"/proc", "/sys", "/dev"};
  for (auto& m : rd::net_mounts()) skip.push_back(m);
  auto skipped = [&](const std::string& d) {
    for (auto& s : skip)
      if (d == s) return true;
    return false;
  };

  std::vector<std::string> stack{root};
  std::vector<Hit> pending;
  std::vector<char> buf;
  size_t found = 0;
  bool truncated = false;
  auto last = Clock::now() - std::chrono::seconds(1);
  auto flush = [&](bool force) {
    if (pending.empty()) return;
    auto now = Clock::now();
    if (!force && now - last < std::chrono::milliseconds(100)) return;
    last = now;
    emit(std::move(pending));
    pending.clear();
  };
  while (!stack.empty() && !truncated && !c.flag && !rd::quitting()) {
    std::string dir = std::move(stack.back());
    stack.pop_back();
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK | (dir == root ? 0 : O_NOFOLLOW));
    DIR* d = fd < 0 ? nullptr : fdopendir(fd);
    if (!d) {
      if (fd >= 0) close(fd);
      continue;
    }
    while (!c.flag && !rd::quitting()) {
      dirent* e = readdir(d);
      if (!e) break;
      const char* n = e->d_name;
      if (n[0] == '.' && (!o.hidden || !n[1] || (n[1] == '.' && !n[2]))) continue;
      unsigned char type = e->d_type;
      if (type == DT_UNKNOWN) {
        struct stat st;
        if (fstatat(fd, n, &st, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT) == 0) type = IFTODT(st.st_mode);
      }
      bool skip_dir = false;
      if (type == DT_DIR) {
        std::string sub = join(dir, n);
        skip_dir = skipped(sub);
        if (!skip_dir) stack.push_back(std::move(sub));
      }
      Hit h;
      bool hit = name_matches(p, n);
      if (!hit && o.content && type == DT_REG) hit = content_matches(fd, n, p, buf, c, h.snippet);
      if (hit && skip_dir) {
        h.entry.name = n;
        h.entry.kind = Kind::Dir;
        h.entry.mode = S_IFDIR | 0755;
      } else if (hit) hit = rd::fill_entry(fd, n, type, h.entry);
      if (hit) {
        if (found == o.limit) {
          truncated = true;
          break;
        }
        found++;
        h.path = join(dir, n);
        pending.push_back(std::move(h));
      }
      flush(false);
    }
    closedir(d);
  }
  flush(true);
  return truncated;
}
}  // namespace

CancelPtr search(const std::string& root, const SearchOpts& opts, std::function<void(std::vector<Hit>)> batch,
                 std::function<void(bool)> done) {
  auto c = std::make_shared<Cancel>();
  rd::Cb<std::vector<Hit>> on_batch(std::move(batch));
  rd::Cb<bool> on_done(std::move(done));
  std::string r = root;
  while (r.size() > 1 && r.back() == '/') r.pop_back();
  rd::submit(rd::Lane::Bulk, r, [=] {
    bool truncated = !c->flag && walk(r, opts, *c, [&](std::vector<Hit> v) { on_batch.many(c, std::move(v)); });
    on_batch.drop();
    on_done.once(c, truncated);
  });
  return c;
}
}  // namespace tk

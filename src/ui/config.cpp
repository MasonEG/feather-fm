#include "fileview_private.h"
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

namespace tk::ui {
namespace {
struct Config { std::map<std::string, std::string> kv; std::string file; bool loaded = false, writable = true, dirty = false; };
Config& state() { static Config* c = new Config; return *c; }   // leaked: the exit flush may run after static destructors

std::string esc(const std::string& s) {
  std::string o;
  for (char c : s) { if (c == '\\') o += "\\\\"; else if (c == '\n') o += "\\n"; else if (c == '\r') o += "\\r"; else o += c; }
  return o;
}
std::string unesc(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++)
    if (s[i] == '\\' && i + 1 < s.size()) { const char c = s[++i]; o += c == 'n' ? '\n' : c == 'r' ? '\r' : c; } else o += s[i];
  return o;
}

std::mutex g_write;                  // one writer at a time
uint64_t g_written;                  // newest snapshot on disk (guarded by g_write)
std::atomic<bool> g_failed{false};   // a write did not reach the disk, so the next change or exit retries

void write_file(const std::string& file, const std::string& text, uint64_t seq) {
  std::lock_guard l(g_write);
  if (seq <= g_written) return;                              // a newer snapshot got there first
  std::string target = file;
  char real[PATH_MAX];
  if (realpath(target.c_str(), real)) target = real;        // keep a symlinked dotfile a symlink
  else for (size_t p = target.find('/', 1); p != std::string::npos; p = target.find('/', p + 1)) mkdir(target.substr(0, p).c_str(), 0700);
  std::string tmp = target + ".XXXXXX";
  const int fd = mkostemp(tmp.data(), O_CLOEXEC);
  if (fd < 0) { g_failed = true; return; }
  size_t off = 0;
  while (off < text.size()) {
    const ssize_t n = write(fd, text.data() + off, text.size() - off);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    off += static_cast<size_t>(n);
  }
  const bool ok = off == text.size() && fdatasync(fd) == 0;
  if (close(fd) == 0 && ok && rename(tmp.c_str(), target.c_str()) == 0) { g_written = seq; g_failed = false; }
  else { unlink(tmp.c_str()); g_failed = true; }
}

uint64_t g_seq;                      // UI thread: number of the latest snapshot
std::string snapshot() {
  std::string text;
  for (const auto& [k, v] : state().kv) text += k + "=" + esc(v) + "\n";
  return text;
}
// fdatasync can take half a second on a busy disk, so the timer hands the write to a thread.
void save_cb(void*) {
  Config& c = state();
  if (!c.dirty || !c.writable) return;
  c.dirty = false;
  io_task([file = c.file, text = snapshot(), seq = ++g_seq] { write_file(file, text, seq); });
}
void save_at_exit() {
  Config& c = state();
  if (!c.writable) return;
  bool behind;
  { std::lock_guard l(g_write); behind = g_written < g_seq; }
  if (c.dirty || behind || g_failed) write_file(c.file, snapshot(), ++g_seq);
}

void load() {
  Config& c = state();
  if (c.loaded) return;
  c.loaded = true;
  const char* x = getenv("XDG_CONFIG_HOME");
  c.file = (x && *x == '/' ? std::string(x) : home_dir() + "/.config") + "/feather-fs/config";
  const int fd = open(c.file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) { c.writable = errno == ENOENT; return; }      // unreadable: never replace it with defaults
  std::string text; char buf[4096]; ssize_t n;
  while ((n = read(fd, buf, sizeof buf)) > 0 && text.size() < (1 << 20)) text.append(buf, static_cast<size_t>(n));
  if (n != 0) c.writable = false;
  close(fd);
  for (size_t p = 0; p < text.size();) {
    size_t e = text.find('\n', p);
    if (e == std::string::npos) e = text.size();
    const std::string line = text.substr(p, e - p);
    p = e + 1;
    const size_t eq = line.find('=');
    if (line.empty() || line[0] == '#' || eq == std::string::npos || eq == 0) continue;
    c.kv[line.substr(0, eq)] = unesc(line.substr(eq + 1));
  }
}
}

std::string cfg(const std::string& key, const std::string& def) {
  load();
  const auto it = state().kv.find(key);
  return it == state().kv.end() ? def : it->second;
}

void cfg_set(const std::string& key, const std::string& value) {
  load();
  Config& c = state();
  if (key.empty() || key[0] == '#' || key.find_first_of("=\n\r") != std::string::npos) return;
  auto [it, fresh] = c.kv.try_emplace(key, value);
  if (!fresh) { if (it->second == value) return; it->second = value; }
  static bool once = (atexit(save_at_exit), true);
  (void)once;
  c.dirty = true;
  Fl::remove_timeout(save_cb);
  Fl::add_timeout(0.5, save_cb);
}
}

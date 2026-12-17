// One message per connection: "TKR1", a 32-bit length, then NUL-terminated arguments. The reply is "OK".
// A lock file held for the life of the owning process decides who may bind the socket, so a stale socket
// can be replaced without ever taking it from a live instance.
#include "ui.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

namespace tk::ui {
namespace {
constexpr uint32_t kMax = 4u << 20;
constexpr size_t kMaxArgs = 65536, kMaxClients = 16;
int g_lock = -1, g_listen = -1;

std::string dir() {                         // only a private runtime directory is trusted
  const char* d = getenv("XDG_RUNTIME_DIR"); struct stat st;
  if (!d || *d != '/' || stat(d, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 022)) return "";
  return d;
}
bool address(sockaddr_un& a) {
  std::string p = dir(); if (p.empty()) return false;
  p += "/feather-fm.sock"; memset(&a, 0, sizeof a); a.sun_family = AF_UNIX;
  if (p.size() >= sizeof a.sun_path) return false;
  memcpy(a.sun_path, p.c_str(), p.size() + 1); return true;
}
bool take_lock() {
  if (g_lock >= 0) return true;
  std::string d = dir(); if (d.empty()) return false;
  int fd = open((d + "/feather-fm.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) return false;
  if (flock(fd, LOCK_EX | LOCK_NB)) { close(fd); return false; }
  g_lock = fd; return true;
}
bool same_user(int fd) { ucred c{}; socklen_t n = sizeof c; return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &c, &n) == 0 && c.uid == getuid(); }
int64_t now_ms() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
bool wait_fd(int fd, short ev, int64_t until) {
  for (;;) {
    int64_t left = until - now_ms(); if (left <= 0) return false;
    pollfd p{fd, ev, 0}; int r = poll(&p, 1, (int)left);
    if (r > 0) return true;
    if (r == 0 || errno != EINTR) return false;
  }
}
// 1 delivered, 0 nobody listens, -1 an instance exists but did not answer in time
int send_to(const std::string& msg, int64_t until) {
  sockaddr_un a; if (!address(a)) return 0;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0); if (fd < 0) return 0;
  struct Closer { int f; ~Closer() { close(f); } } c{fd};
  while (connect(fd, (sockaddr*)&a, sizeof a)) {
    if (errno == EINTR) continue;
    if (errno != EAGAIN) return 0;
    if (now_ms() >= until) return -1;        // backlog full
    usleep(20000);
  }
  if (!same_user(fd)) return 0;
  size_t off = 0;
  while (off < msg.size()) {
    ssize_t n = send(fd, msg.data() + off, msg.size() - off, MSG_NOSIGNAL);
    if (n > 0) off += (size_t)n;
    else if (n < 0 && errno == EINTR) continue;
    else if (n < 0 && errno == EAGAIN) { if (!wait_fd(fd, POLLOUT, until)) return -1; }
    else return -1;
  }
  char r[2]; size_t got = 0;
  while (got < 2) {
    ssize_t n = recv(fd, r + got, 2 - got, 0);
    if (n > 0) got += (size_t)n;
    else if (n < 0 && errno == EINTR) continue;
    else if (n < 0 && errno == EAGAIN) { if (!wait_fd(fd, POLLIN, until)) return -1; }
    else return -1;
  }
  return r[0] == 'O' && r[1] == 'K' ? 1 : -1;
}

// ---------- server: driven by FLTK's event loop, never blocks ----------
struct Client { int fd; std::string in; };
std::vector<Client*>& clients() { static auto* v = new std::vector<Client*>; return *v; }
std::function<void(std::vector<std::string>)>& handler() { static auto* f = new std::function<void(std::vector<std::string>)>; return *f; }
void client_timeout(void* v);
void drop(Client* c) {
  Fl::remove_fd(c->fd); Fl::remove_timeout(client_timeout, c); close(c->fd);
  auto& v = clients(); v.erase(std::remove(v.begin(), v.end(), c), v.end()); delete c;
}
void client_timeout(void* v) { drop(static_cast<Client*>(v)); }
void client_ready(int fd, void* v) {
  auto* c = static_cast<Client*>(v); char b[16384];
  for (int round = 0; round < 64; ++round) {
    ssize_t n = recv(fd, b, sizeof b, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno == EAGAIN) return;
    if (n <= 0) { drop(c); return; }
    c->in.append(b, (size_t)n);
    if (c->in.size() < 8) continue;
    uint32_t len; memcpy(&len, c->in.data() + 4, 4);
    if (memcmp(c->in.data(), "TKR1", 4) || len > kMax || c->in.size() > 8 + (size_t)len) { drop(c); return; }
    if (c->in.size() < 8 + (size_t)len) continue;
    std::vector<std::string> args;
    for (size_t i = 8; i < c->in.size() && args.size() < kMaxArgs;) { size_t e = c->in.find('\0', i); if (e == std::string::npos) break; args.push_back(c->in.substr(i, e - i)); i = e + 1; }
    (void)!send(fd, "OK", 2, MSG_NOSIGNAL | MSG_DONTWAIT);
    drop(c);
    if (handler()) post([args] { handler()(args); });  // outside this callback: it opens windows
    return;
  }
}
void accept_ready(int fd, void*) {
  int s = accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
  if (s < 0) return;
  if (clients().size() >= kMaxClients || !same_user(s)) { close(s); return; }
  auto* c = new Client{s, {}}; clients().push_back(c);
  Fl::add_fd(s, FL_READ, client_ready, c); Fl::add_timeout(5, client_timeout, c);
}
}  // namespace

bool ipc_forward(const std::vector<std::string>& args) {
  if (dir().empty()) return false;
  std::string body; for (auto& a : args) { body += a; body += '\0'; }
  if (body.size() > kMax || args.size() > kMaxArgs) return false;
  uint32_t len = (uint32_t)body.size(); std::string msg("TKR1", 4); msg.append((const char*)&len, 4); msg += body;
  int64_t until = now_ms() + 3000;
  for (;;) {
    int r = send_to(msg, until);
    if (r) return r > 0;
    if (take_lock()) return false;          // nobody is running: this process becomes the instance
    if (now_ms() >= until) return false;
    usleep(30000);                          // another instance is between locking and listening
  }
}

void ipc_listen(std::function<void(std::vector<std::string>)> on_args) {
  sockaddr_un a;
  if (g_listen >= 0 || !take_lock() || !address(a)) return;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0); if (fd < 0) return;
  fchmod(fd, 0600);                         // before bind, so the socket never exists with wider permissions
  unlink(a.sun_path);                       // ours to replace: we hold the lock
  if (bind(fd, (sockaddr*)&a, sizeof a) || chmod(a.sun_path, 0600) || listen(fd, 16)) { close(fd); return; }
  g_listen = fd; handler() = std::move(on_args);
  Fl::add_fd(fd, FL_READ, accept_ready);
}
}  // namespace tk::ui

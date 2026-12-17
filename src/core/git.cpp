// Git through the git program. Arguments are passed as a list, nothing prompts, and nothing here forces or discards.
#include "internal_ops.h"
#include "internal_read.h"
#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <glib.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tk {
namespace {
using Args = std::vector<std::string>;
std::string slurp(const std::string& p) {
  int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK); char b[4096]; ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b);
  if (fd >= 0) close(fd);
  std::string s(b, size_t(std::max<ssize_t>(0, n)));
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
  return s;
}
bool there(const std::string& p) { struct stat s; return !lstat(p.c_str(), &s); }

GitHead find_head(std::string p) {
  struct stat s;
  if (p.empty() || p[0] != '/') return {};
  if (!stat(p.c_str(), &s) && !S_ISDIR(s.st_mode)) p = parent(p);
  for (;; p = parent(p)) {
    std::string g = join(p, ".git");
    if (!stat(g.c_str(), &s)) {
      if (S_ISREG(s.st_mode)) {                                  // a submodule or linked worktree
        std::string l = slurp(g);
        g = l.rfind("gitdir: ", 0) == 0 ? (l[8] == '/' ? l.substr(8) : join(p, l.substr(8))) : "";
      }
      if (std::string h = g.empty() ? "" : slurp(join(g, "HEAD")); !h.empty()) {
        GitHead r; r.root = p; r.dir = g;
        if (h.rfind("ref: refs/heads/", 0) == 0) r.branch = h.substr(16); else { r.detached = true; r.branch = h.substr(0, 7); }
        if (r.branch == ".invalid") r.branch = "";               // the newer "reftable" storage keeps it elsewhere
        return r;
      }
    }
    if (p == "/" || p.empty()) return {};
  }
}

char** environment(bool read_only) {
  char** e = g_get_environ();
  // Use the folder on screen, not a repository inherited from whoever started us.
  for (auto k : {"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
                 "GIT_CEILING_DIRECTORIES", "GIT_PREFIX", "GIT_NAMESPACE", "GIT_CONFIG", "GIT_CONFIG_COUNT", "GIT_CONFIG_PARAMETERS"})
    e = g_environ_unsetenv(e, k);
  auto set = [&](const char* k, const char* v) { e = g_environ_setenv(e, k, v, TRUE); };
  set("GIT_TERMINAL_PROMPT", "0"); set("GIT_EDITOR", "true"); set("GIT_PAGER", "cat"); set("LC_ALL", "C.UTF-8"); set("LANGUAGE", "");
  set("GIT_ALLOW_PROTOCOL", "file:git:http:https:ssh");        // no "ext::command" addresses
  if (read_only) set("GIT_OPTIONAL_LOCKS", "0");
  return e;
}
void own_group(gpointer) { setsid(); }                         // no terminal to ask on, and one group to stop

GitResult run(const std::string& dir, const Args& args, bool read_only, const std::function<bool()>& stop, const std::function<void(std::string)>& progress) {
  GitResult r; const size_t cap = 4 << 20;
  Args all = {"git", "--no-pager", "--literal-pathspecs", "-c", "color.ui=never", "-c", "core.fsmonitor=false", "-c", "core.quotePath=false"};
  all.insert(all.end(), args.begin(), args.end());
  char** v = g_new0(char*, all.size() + 1);
  for (size_t i = 0; i < all.size(); ++i) v[i] = g_strdup(all[i].c_str());
  char** env = environment(read_only); GPid pid = 0; int fo = -1, fe = -1; GError* e = nullptr;
  bool ok = g_spawn_async_with_pipes(dir.c_str(), v, env, GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD), own_group, nullptr, &pid, nullptr, &fo, &fe, &e);
  g_strfreev(v); g_strfreev(env);
  if (!ok) { r.err = e->code == G_SPAWN_ERROR_NOENT ? "Git is not installed" : e->message; g_error_free(e); return r; }

  using Clock = std::chrono::steady_clock;
  auto last = Clock::now() - std::chrono::seconds(1), asked = last; std::string line; int kills = 0;
  auto err_text = [&](const char* b, size_t n) {                // progress lines end in \r and are not part of the message
    for (size_t i = 0; i < n; ++i) {
      if (b[i] != '\r' && b[i] != '\n') { if (line.size() < 4000) line += b[i]; continue; }
      if (b[i] == '\n' && r.err.size() < 32768 && line.rfind("hint:", 0)) r.err += line + "\n";
      if (progress && !line.empty() && Clock::now() - last > std::chrono::milliseconds(100)) { last = Clock::now(); progress(line); }
      line.clear();
    }
  };
  pollfd p[2] = {{fo, POLLIN, 0}, {fe, POLLIN, 0}}; int st = 0; bool dead = false;
  while (p[0].fd >= 0 || p[1].fd >= 0) {
    if (stop()) {                                               // ask nicely first: git then removes a half-made clone
      r.cancelled = true;
      if (!kills) { kill(-pid, SIGTERM); kills = 1; asked = Clock::now(); }
      else if (kills == 1 && Clock::now() - asked > std::chrono::seconds(3)) { kill(-pid, SIGKILL); kills = 2; }
    }
    poll(p, 2, 100);
    for (int i = 0; i < 2; ++i) {
      if (p[i].fd < 0 || !p[i].revents) continue;
      char b[16384]; ssize_t n = read(p[i].fd, b, sizeof b);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) { close(p[i].fd); p[i].fd = -1; }
      else if (i) err_text(b, size_t(n));
      else if (r.out.size() < cap) r.out.append(b, std::min(size_t(n), cap - r.out.size()));
    }
    // A helper left running in the background (credential cache, gc) can keep the pipes open after git has gone.
    if (!dead && waitpid(pid, &st, WNOHANG) == pid) dead = true, asked = Clock::now();
    else if (dead && Clock::now() - asked > std::chrono::milliseconds(500)) break;
  }
  for (auto& f : p) if (f.fd >= 0) close(f.fd);
  if (!dead) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  if (!line.empty()) r.err += line;
  r.ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
  while (!r.err.empty() && r.err.back() == '\n') r.err.pop_back();
  if (!r.ok) {
    for (auto s : {"could not read Username", "could not read Password", "Authentication failed", "Permission denied (", "Host key verification failed", "terminal prompts disabled"})
      if (r.err.find(s) != r.err.npos) r.auth = true;
    if (r.err.empty()) r.err = r.out.empty() ? "Git stopped without saying why" : r.out.substr(0, 4000);   // commit explains itself on stdout
  }
  return r;
}

// Runs job on its own thread; core_shutdown stops and joins it.
template <class R> void work(std::function<void(R, std::string)> done, std::function<R(const std::function<GitResult(Args)>&, std::string&)> job, std::string dir) {
  auto cb = std::make_shared<rd::Cb<R, std::string>>(std::move(done));
  opsi::spawn_bg([=](Cancel& down) {
    std::string err;
    R v = job([&](Args a) { return run(dir, a, true, [&] { return down.flag.load(); }, {}); }, err);
    cb->once(nullptr, std::move(v), err);
  });
}
std::vector<std::string> cut(const std::string& s, char sep) {
  std::vector<std::string> v;
  for (size_t i = 0; i < s.size();) { size_t e = std::min(s.find(sep, i), s.size()); v.push_back(s.substr(i, e - i)); i = e + 1; }
  return v;
}
// The text after n spaces: the path at the end of a status record may hold spaces itself.
std::string after(const std::string& s, int n) { size_t i = 0; while (n-- && i != s.npos) { i = s.find(' ', i); if (i != s.npos) ++i; } return i == s.npos ? "" : s.substr(i); }

GitStatus parse_status(const std::string& out) {
  GitStatus g; auto v = cut(out, '\0');
  if (out.size() >= (4 << 20)) { g.cut = true; if (!v.empty()) v.pop_back(); }
  for (size_t i = 0; i < v.size(); ++i) {
    const std::string& l = v[i];
    if (l.rfind("# branch.oid ", 0) == 0) g.unborn = l.substr(13) == "(initial)";
    else if (l.rfind("# branch.head ", 0) == 0) { g.branch = l.substr(14); g.detached = g.branch == "(detached)"; }
    else if (l.rfind("# branch.upstream ", 0) == 0) g.upstream = l.substr(18);
    else if (l.rfind("# branch.ab ", 0) == 0) sscanf(l.c_str(), "# branch.ab +%d -%d", &g.ahead, &g.behind);
    else if (l.size() > 2 && l[0] == '?') g.changes.push_back({l.substr(2), "", '?', '?', false});
    else if (l.size() > 4 && (l[0] == '1' || l[0] == '2' || l[0] == 'u')) {
      GitChange c; c.index = l[2]; c.work = l[3]; c.conflict = l[0] == 'u';
      c.path = after(l, l[0] == '1' ? 8 : l[0] == '2' ? 9 : 10);
      if (l[0] == '2' && i + 1 < v.size()) c.from = v[++i];
      if (!c.path.empty()) g.changes.push_back(std::move(c));
    }
  }
  return g;
}
}  // namespace

void git_head(const std::string& path, std::function<void(GitHead)> done) {
  rd::Cb<GitHead> cb(std::move(done));
  rd::submit(rd::Lane::Quick, path, [path, cb] { cb.once(nullptr, find_head(path)); });
}
GitHead git_head_wait(const std::string& path, int ms) { return rd::wait_for<GitHead>(path, ms, [path] { return find_head(path); }); }

void git_status(const std::string& root, std::function<void(GitStatus, std::string)> done) {
  work<GitStatus>(std::move(done), [root](auto& git, std::string& err) {
    GitResult r = git({"status", "--porcelain=v2", "--branch", "-z", "--untracked-files=normal"});
    if (!r.ok) return err = r.err, GitStatus{};
    GitStatus g = parse_status(r.out); std::string d = find_head(root).dir;
    if (there(d + "/rebase-merge") || there(d + "/rebase-apply")) g.state = "rebase in progress";
    else if (there(d + "/MERGE_HEAD")) g.state = "merge in progress";
    else if (there(d + "/CHERRY_PICK_HEAD")) g.state = "cherry-pick in progress";
    else if (there(d + "/REVERT_HEAD")) g.state = "revert in progress";
    return g;
  }, root);
}
void git_branches(const std::string& root, std::function<void(std::vector<GitBranch>, std::string)> done) {
  work<std::vector<GitBranch>>(std::move(done), [](auto& git, std::string& err) {
    std::vector<GitBranch> v;
    GitResult r = git({"for-each-ref", "--sort=-committerdate", "--format=%(HEAD)%00%(refname)%00%(committerdate:relative)%00%(symref)%00%(subject)", "refs/heads", "refs/remotes"});
    if (!r.ok) return err = r.err, v;
    for (auto& l : cut(r.out, '\n')) {
      auto f = cut(l, '\0');
      if (f.size() < 4 || !f[3].empty()) continue;               // origin/HEAD is only a pointer
      GitBranch b; b.current = f[0] == "*"; b.remote = f[1].rfind("refs/remotes/", 0) == 0;
      b.name = f[1].substr(b.remote ? 13 : 11); b.when = f[2]; b.subject = f.size() > 4 ? f[4] : "";
      v.push_back(std::move(b));
    }
    std::stable_partition(v.begin(), v.end(), [](const GitBranch& b) { return !b.remote; });
    return v;
  }, root);
}
void git_log(const std::string& root, const std::string& path, std::function<void(std::vector<GitCommit>, std::string)> done) {
  work<std::vector<GitCommit>>(std::move(done), [path](auto& git, std::string& err) {
    std::vector<GitCommit> v;
    Args a = {"log", "-n", "1000", "--no-show-signature", "--date=format:%Y-%m-%d %H:%M", "--format=%h%x00%ad%x00%an%x00%s", "--"};
    if (!path.empty()) a.push_back(path);
    GitResult r = git(a);
    if (!r.ok) return err = r.err, v;
    for (auto& l : cut(r.out, '\n')) { auto f = cut(l, '\0'); if (f.size() >= 3) v.push_back({f[0], f[1], f[2], f.size() > 3 ? f[3] : ""}); }
    return v;
  }, root);
}
CancelPtr git_run(const std::string& dir, std::vector<std::string> args, std::function<void(GitResult)> done, std::function<void(std::string)> progress) {
  auto c = std::make_shared<Cancel>();
  auto cb = std::make_shared<rd::Cb<GitResult>>(std::move(done));
  auto pr = progress ? std::make_shared<rd::Cb<std::string>>(std::move(progress)) : nullptr;
  const bool reads = !args.empty() && (args[0] == "diff" || args[0] == "show" || args[0] == "log");
  opsi::spawn_bg([=](Cancel& down) {
    GitResult r = run(dir, args, reads, [&] { return c->flag || down.flag; }, pr ? std::function<void(std::string)>([&](std::string l) { pr->many(nullptr, l); }) : nullptr);
    if (pr) pr->drop();
    cb->once(nullptr, std::move(r));
  });
  return c;
}

std::string git_clone_source(const std::string& typed) {
  size_t a = typed.find_first_not_of(" \t\n"), b = typed.find_last_not_of(" \t\n");
  std::string s = a == typed.npos ? "" : typed.substr(a, b - a + 1);
  if (s.rfind("git clone ", 0) == 0) return git_clone_source(s.substr(10));     // pasted from a web page
  if (s.rfind("~/", 0) == 0) return home_dir() + s.substr(1);
  size_t slash = s.find('/');
  const bool words = s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_./") == s.npos;
  if (words && slash != s.npos && slash && s[0] != '.' && slash + 1 < s.size() && s.find('/', slash + 1) == s.npos && s.substr(0, slash).find('.') == s.npos) return "https://github.com/" + s;
  return s;
}
std::string git_clone_name(const std::string& source) {
  std::string p = source; size_t at = p.find("://");
  if (at != p.npos) {
    size_t s = p.find('/', at + 3); if (s == p.npos) return "";
    p = p.substr(s); p = p.substr(0, p.find_first_of("?#"));
  } else if (size_t c = p.find(':'); c != p.npos && p.find('/') > c) p = p.substr(c + 1);   // git@host:path
  while (!p.empty() && p.back() == '/') p.pop_back();
  p = p.substr(p.rfind('/') == p.npos ? 0 : p.rfind('/') + 1);
  if (p.size() > 4 && p.compare(p.size() - 4, 4, ".git") == 0) p.resize(p.size() - 4);
  return p == "." || p == ".." || p == ".git" ? "" : p;
}
std::vector<std::string> git_clone_args(const std::string& source, const std::string& dest, bool latest, bool submodules) {
  Args a = {"clone", "--progress"};
  if (latest) { a.push_back("--depth"); a.push_back("1"); if (submodules) a.push_back("--shallow-submodules"); }
  if (submodules) a.push_back("--recurse-submodules");
  for (auto& s : {std::string("--"), source, dest}) a.push_back(s);
  return a;
}
}  // namespace tk

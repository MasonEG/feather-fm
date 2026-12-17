#include "harness.h"

static std::string T;
static GitResult git(const std::string& dir, std::vector<std::string> a) { GitResult r; bool d = false; git_run(dir, std::move(a), [&](GitResult x) { r = std::move(x); d = true; }); CHECK(pump([&] { return d; }, 30000)); return r; }
static GitStatus status(const std::string& dir, std::string* e = nullptr) { GitStatus r; bool d = false; git_status(dir, [&](GitStatus x, std::string err) { r = std::move(x); if (e) *e = err; d = true; }); CHECK(pump([&] { return d; })); return r; }
static std::vector<GitBranch> branches(const std::string& dir) { std::vector<GitBranch> r; bool d = false; git_branches(dir, [&](auto x, std::string e) { CHECK(e.empty()); r = x; d = true; }); CHECK(pump([&] { return d; })); return r; }
static std::vector<GitCommit> log(const std::string& dir, const std::string& p = "") { std::vector<GitCommit> r; bool d = false; git_log(dir, p, [&](auto x, std::string) { r = x; d = true; }); CHECK(pump([&] { return d; })); return r; }
static GitHead head(const std::string& p) { return git_head_wait(p, 5000); }
static const GitChange* change(const GitStatus& s, const std::string& p) { for (auto& c : s.changes) if (c.path == p) return &c; return nullptr; }

int main() {
  T = setup();
  if (system("git --version >/dev/null 2>&1")) { std::puts("git is not installed, skipped"); return finish(T); }
  put(T + "/home/.gitconfig", "[user]\n\tname = Test\n\temail = test@example.invalid\n[init]\n\tdefaultBranch = main\n");
  setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
  std::string a = T + "/w/source repo", sub = a + "/sub dir"; fs::create_directories(sub);

  // ---- finding a repository reads files only
  CHECK(!head(a)); CHECK(git(a, {"init", "-q"}).ok);
  CHECK(head(a).root == a && head(sub).root == a && head(a).branch == "main" && !head(a).detached);
  CHECK(!head(T + "/w") && !head("trash:") && !head(""));
  std::string e; auto s = status(a, &e); CHECK(e.empty() && s.unborn && s.branch == "main" && s.changes.empty());
  CHECK(log(a).empty() && branches(a).empty());

  // ---- status, with awkward names
  std::string odd = "a -> b \"q\" é\n.txt", magic = ":(top)x*";
  put(a + "/one.txt", "1\n"); put(a + "/" + odd, "x"); put(a + "/" + magic, "m"); put(a + "/xy", "y"); put(sub + "/two.txt", "2\n2\n2\n2\n");
  CHECK(git(a, {"add", "--", magic}).ok); s = status(a);
  CHECK(change(s, magic) && change(s, magic)->index == 'A' && change(s, "xy")->index == '?' && change(s, odd) && change(s, "sub dir/"));
  CHECK(git(a, {"reset", "-q", "--", magic}).ok && change(status(a), magic)->index == '?');   // also before the first commit
  CHECK(git(a, {"add", "-A"}).ok && git(a, {"commit", "-q", "-m", "first 'commit'"}).ok);
  CHECK(status(a).changes.empty() && !status(a).unborn);
  put(a + "/one.txt", "changed\n"); CHECK(git(a, {"mv", "sub dir/two.txt", "sub dir/new name.txt"}).ok); fs::remove(a + "/xy");
  s = status(a); auto* r = change(s, "sub dir/new name.txt");
  CHECK(r && r->index == 'R' && r->from == "sub dir/two.txt" && change(s, "one.txt")->work == 'M' && change(s, "one.txt")->index == '.' && change(s, "xy")->work == 'D');
  CHECK(git(a, {"diff", "HEAD", "--", "one.txt"}).out.find("+changed") != std::string::npos);
  CHECK(git(a, {"add", "-A"}).ok && git(a, {"commit", "-q", "-m", "second"}).ok);
  auto l = log(a); CHECK(l.size() == 2 && l[0].subject == "second" && l[1].subject == "first 'commit'" && l[0].author == "Test"); CHECK(log(a, "xy").size() == 2 && log(a, magic).size() == 1);

  // ---- clone
  CHECK(git_clone_source(" MasonEG/feather-fm ") == "https://github.com/MasonEG/feather-fm" && git_clone_source("git clone https://x.org/a/b.git\n") == "https://x.org/a/b.git");
  for (auto k : {"./a", "../b", "/abs/x", "git@github.com:a/b.git", "example.org/a", "a/b/c", "plain"}) CHECK(git_clone_source(k) == k);
  CHECK(git_clone_name("https://example.org/team/demo.git?foo=bar") == "demo" && git_clone_name("ssh://git@example.org:2222/team/demo.git/") == "demo" && git_clone_name("git@example.org:demo.git") == "demo" && git_clone_name("/var/mason demo.git/") == "mason demo");
  for (auto k : {"", "https://example.org", "https://example.org/..", "./", ".git"}) CHECK(git_clone_name(k).empty());
  std::string b = T + "/w/b"; CHECK(git(T + "/w", git_clone_args(a, b, false, false)).ok && head(b).branch == "main" && fs::exists(b + "/one.txt"));
  CHECK(!git(T + "/w", git_clone_args(a, b, false, false)).ok);                                        // never into a folder that has files
  auto bad = git(T + "/w", git_clone_args(T + "/none", T + "/w/c", false, false)); CHECK(!bad.ok && !bad.err.empty() && !fs::exists(T + "/w/c"));
  fs::remove(T + "/hit"); CHECK(!git(T + "/w", git_clone_args("ext::sh -c touch% " + T + "/hit", T + "/w/c", false, false)).ok && !fs::exists(T + "/hit"));
  CHECK(!git(T + "/w", git_clone_args("--upload-pack=touch " + T + "/hit", T + "/w/c", false, false)).ok && !fs::exists(T + "/hit"));

  // ---- branches and checkout
  CHECK(git(a, {"checkout", "-q", "-b", "feature/x"}).ok); put(a + "/one.txt", "feature\n"); CHECK(git(a, {"commit", "-qam", "on feature"}).ok);
  CHECK(git(b, {"fetch", "-q"}).ok); auto v = branches(b);
  CHECK(v.size() == 3 && v[0].name == "main" && v[0].current && !v[0].remote && v[1].remote && v[1].name == "origin/feature/x");
  put(b + "/one.txt", "my unsaved work\n");
  auto c = git(b, {"checkout", "--track", "origin/feature/x"}); CHECK(!c.ok && c.err.find("overwritten") != std::string::npos);
  CHECK(get(b + "/one.txt") == "my unsaved work\n" && head(b).branch == "main");                       // refused, nothing lost
  CHECK(git(b, {"stash", "-q"}).ok && git(b, {"checkout", "--track", "origin/feature/x"}).ok && head(b).branch == "feature/x");
  put(b + "/new", ""); CHECK(git(b, {"add", "-A"}).ok && git(b, {"commit", "-qm", "ahead"}).ok); s = status(b); CHECK(s.upstream == "origin/feature/x" && s.ahead == 1 && s.behind == 0);
  CHECK(git(b, {"checkout", "-q", "--detach"}).ok && head(b).detached && status(b).detached);

  // ---- a merge conflict
  CHECK(git(a, {"checkout", "-q", "main"}).ok); put(a + "/one.txt", "main\n"); CHECK(git(a, {"commit", "-qam", "on main"}).ok && !git(a, {"merge", "-q", "feature/x"}).ok);
  s = status(a); CHECK(s.state == "merge in progress" && change(s, "one.txt") && change(s, "one.txt")->conflict);

  // ---- linked worktree, inherited variables, settings that start programs
  CHECK(git(b, {"worktree", "add", "-q", T + "/w/wt"}).ok && head(T + "/w/wt").branch == "wt" && head(T + "/w/wt").root == T + "/w/wt");
  setenv("GIT_DIR", (a + "/.git").c_str(), 1); CHECK(status(b).detached); unsetenv("GIT_DIR");
  put(T + "/spy", "#!/bin/sh\ntouch '" + T + "/hit'\n"); chmod((T + "/spy").c_str(), 0755);
  CHECK(git(b, {"config", "core.fsmonitor", T + "/spy"}).ok); status(b); head(b); CHECK(!fs::exists(T + "/hit"));

  // ---- a password it cannot ask for, and stopping
  put(T + "/ssh", "#!/bin/sh\necho 'git@host: Permission denied (publickey).' >&2\nexit 255\n"); chmod((T + "/ssh").c_str(), 0755); setenv("GIT_SSH", (T + "/ssh").c_str(), 1);
  auto p = git(T + "/w", git_clone_args("git@host:a/b.git", T + "/w/d", false, false)); CHECK(!p.ok && p.auth && !fs::exists(T + "/w/d"));
  put(T + "/ssh", "#!/bin/sh\nsleep 60\n"); GitResult k; bool done = false;
  auto stop = git_run(T + "/w", git_clone_args("git@host:a/b.git", T + "/w/d", false, false), [&](GitResult x) { k = x; done = true; }); idle(300); CHECK(fs::exists(T + "/w/d")); stop->flag = true;
  CHECK(pump([&] { return done; }, 5000) && k.cancelled && !k.ok && !fs::exists(T + "/w/d"));
  return finish(T);
}

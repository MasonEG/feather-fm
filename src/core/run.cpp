// Running files: what a file is, which program runs it, and the terminal it runs in.
#include "internal_read.h"
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <dirent.h>
#include <elf.h>
#include <fcntl.h>
#include <glib.h>
#include <map>
#include <mutex>
#include <set>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tk {
namespace {
using Args = std::vector<std::string>;
struct Setup { std::mutex m; std::vector<RunRule> rules = run_default_rules(); std::string terminal; };
Setup& setup() { static auto* s = new Setup; return *s; }

bool is_dir(const std::string& p) { struct stat s; return !stat(p.c_str(), &s) && S_ISDIR(s.st_mode); }
bool is_program(const std::string& p) { struct stat s; return !stat(p.c_str(), &s) && S_ISREG(s.st_mode) && !access(p.c_str(), X_OK); }

// PATH, plus the usual places that only an interactive shell adds (a program started by the desktop lacks them).
std::string wide_path() {
  const char* e = getenv("PATH");
  std::string path = e && *e ? e : "/usr/local/bin:/usr/bin:/bin", home = home_dir();
  auto add = [&](const std::string& d) { if ((":" + path + ":").find(":" + d + ":") == std::string::npos && is_dir(d)) path += ":" + d; };
  for (auto d : {"/.local/bin", "/bin", "/.cargo/bin", "/go/bin", "/.bun/bin", "/.deno/bin"}) add(home + d);
  std::string nvm = home + "/.nvm/versions/node", best;
  if (DIR* d = opendir(nvm.c_str())) {
    while (dirent* f = readdir(d)) if (f->d_name[0] == 'v' && (best.empty() || strverscmp(f->d_name, best.c_str()) > 0)) best = f->d_name;
    closedir(d);
  }
  if (!best.empty()) add(nvm + "/" + best + "/bin");
  add("/usr/local/bin"); add("/usr/local/go/bin");
  return path;
}
// Full path of a program, or "". A name with a slash is taken relative to dir.
std::string find_program(const std::string& name, const std::string& path, const std::string& dir) {
  if (name.empty()) return "";
  if (name.find('/') != std::string::npos) {
    std::string p = name[0] == '/' ? name : name.rfind("~/", 0) == 0 ? home_dir() + name.substr(1) : join(dir, name);
    return is_program(p) ? p : "";
  }
  for (size_t i = 0; i <= path.size();) {
    size_t e = std::min(path.find(':', i), path.size());
    if (e > i && path[i] == '/') if (std::string p = path.substr(i, e - i) + "/" + name; is_program(p)) return p;
    i = e + 1;
  }
  return "";
}
Args split(const std::string& cmd) {  // words and quotes only; nothing is expanded
  char** v = nullptr; Args out;
  if (!g_shell_parse_argv(cmd.c_str(), nullptr, &v, nullptr)) return out;
  for (char** p = v; *p; ++p) out.push_back(*p);
  g_strfreev(v);
  return out;
}
std::string quote(const std::string& s) {
  if (s.find_first_of(" \t'\"\\$&;()<>|*?[]#~`!") == std::string::npos) return s;
  char* q = g_shell_quote(s.c_str()); std::string r = q; g_free(q); return r;
}
// The words to start command on file, or an error.
Args command_for(const std::string& command, const std::string& file, const std::string& path, std::string& err) {
  Args a = split(command); std::string dir = parent(file);
  if (a.empty()) return err = "Not a valid command: " + command, a;
  std::string prog = find_program(a[0], path, dir);
  if (prog.empty()) return err = a[0] + " is not installed", Args{};
  a[0] = prog;
  bool put = false;
  for (size_t i = 1; i < a.size(); ++i)
    if (size_t at = a[i].find("%f"); at != std::string::npos) a[i].replace(at, 2, file), put = true;
  if (!put) a.push_back(file);
  return a;
}

const std::map<std::string, Args>& known() {   // other programs worth offering
  static const auto* m = [] {
    auto* k = new std::map<std::string, Args>;
    auto set = [&](const Args& types, const Args& c) { for (auto& t : types) (*k)[t] = c; };
    set({"py", "pyw"}, {"python3", "uv run", "python", "pypy3", "ipython"});
    set({"sh", "bash", "command", "run"}, {"bash", "sh", "zsh"});
    set({"zsh"}, {"zsh"}); set({"fish"}, {"fish"}); set({"ksh"}, {"ksh"});
    set({"js", "mjs", "cjs"}, {"node", "bun", "deno run"});
    set({"ts", "mts", "cts", "tsx", "jsx"}, {"node", "bun", "deno run", "tsx"});
    set({"pl"}, {"perl"}); set({"rb"}, {"ruby"}); set({"php"}, {"php"}); set({"lua"}, {"lua", "luajit"});
    set({"r"}, {"Rscript"}); set({"jl"}, {"julia"}); set({"tcl"}, {"tclsh"}); set({"awk"}, {"awk -f"});
    set({"go"}, {"go run"}); set({"ps1"}, {"pwsh"}); set({"jar"}, {"java -jar"}); set({"exe", "msi", "bat"}, {"wine"});
    return k;
  }();
  return *m;
}
std::string type_of(const std::string& name) {
  size_t dot = name.rfind('.');
  return rd::fold(dot == std::string::npos || dot == 0 || dot + 1 == name.size() ? name : name.substr(dot + 1));
}
std::string rule_for(const std::string& type) {
  std::lock_guard l(setup().m);
  for (auto& r : setup().rules) {
    std::string t = " " + rd::fold(r.types) + " ";
    for (char& c : t) if (c == ',' || c == ';' || c == '.') c = ' ';
    if (t.find(" " + type + " ") != std::string::npos) return r.command;
  }
  return "";
}

// "#!/usr/bin/env -S python3 -u" -> interpreter words as they can be found here; missing says why it would not work.
Args shebang(const std::string& head, const std::string& path, std::string& missing) {
  std::string l = head.substr(2, head.find('\n') == std::string::npos ? head.npos : head.find('\n') - 2);
  bool dos = !l.empty() && l.back() == '\r';
  if (dos) l.pop_back();
  auto gone = [](const std::string& p) { return "Its #! line asks for " + to_utf8_display(p) + ", which is not installed."; };
  Args a;
  for (size_t i = 0; i < l.size();) {
    i = l.find_first_not_of(" \t", i); if (i == l.npos) break;
    size_t e = std::min(l.find_first_of(" \t", i), l.size()); a.push_back(l.substr(i, e - i)); i = e;
  }
  if (a.empty()) return missing = "Its #! line is empty.", a;
  if (basename_of(a[0]) == "env" && is_program(a[0])) {
    size_t i = 1;
    while (i < a.size() && (a[i][0] == '-' || a[i].find('=') != std::string::npos)) ++i;
    a.erase(a.begin(), a.begin() + long(i));
    if (a.empty()) return missing = "Its #! line is empty.", a;
    if (find_program(a[0], path, "/").empty()) return missing = gone(a[0]), Args{};
  } else if (!is_program(a[0])) return missing = gone(a[0]), Args{};
  if (dos) missing = "Its #! line ends in a Windows line break.";   // the system would look for "python3\r"
  return a;
}

RunInfo look(const std::string& file) {
  RunInfo r; std::string name = basename_of(file);
  int fd = open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
  struct stat st, ln; char buf[512]; ssize_t n = 0;
  if (stat(file.c_str(), &st) || !S_ISREG(st.st_mode)) { if (fd >= 0) close(fd); r.known = true; return r; }
  if (fd >= 0) { n = std::max<ssize_t>(0, pread(fd, buf, sizeof buf, 0)); close(fd); }
  std::string head(buf, size_t(n)), path = wide_path(), dir = parent(file);
  r.known = true; r.type = type_of(name); r.mode = st.st_mode;
  const bool x = st.st_mode & 0111, may = !access(file.c_str(), X_OK);

  bool binary = false;
  if (head.size() > sizeof(Elf32_Ehdr) && !memcmp(head.data(), ELFMAG, SELFMAG)) {
    uint16_t t; memcpy(&t, head.data() + 16, 2);                         // e_type has the same place in 32 and 64 bit files
    const bool library = r.type == "so" || name.find(".so.") != name.npos;
    binary = !library && (t == ET_EXEC || t == ET_DYN);
    r.gui = binary && !memcmp(head.data() + 8, "AI", 2);
    if (!binary) return r;
  }
  std::string missing; Args inter; bool script = head.rfind("#!", 0) == 0;
  if (script) inter = shebang(head, path, missing);
  std::string rule = rule_for(r.type), err;
  const bool rule_ok = !rule.empty() && !command_for(rule, file, path, err).empty();

  // Execute
  const bool self = binary || (script && missing.empty());
  if (!x || !may) {
    r.why = !x ? "It is not marked executable." : "You may not run programs from this location.";
    r.needs_x = !x && self && st.st_uid == geteuid() && !lstat(file.c_str(), &ln) && !S_ISLNK(ln.st_mode);   // never changes a link's target unseen
  } else if (self) r.can_execute = true;
  else if (script) r.why = missing;
  else if (rule_ok) r.can_execute = true, r.how = rule;
  else r.why = !rule.empty() ? err + "." : "It has no #! line, and no command is set for this type.";

  // Execute with
  std::set<std::string> seen;
  auto offer = [&](const std::string& c) { std::string e; if (!c.empty() && !command_for(c, file, path, e).empty() && seen.insert(c).second) r.commands.push_back(c); };
  if (!binary) {
    const bool python = r.type == "py" || r.type == "pyw" || (!inter.empty() && basename_of(inter[0]).rfind("python", 0) == 0);
    if (python) {                                                          // a virtual environment here or in a folder above
      std::string d = dir, home = home_dir();
      for (int up = 0; up < 5 && d.size() > 1 && d != home; ++up, d = parent(d))
        for (auto v : {".venv", "venv"})
          if (is_program(d + "/" + v + "/bin/python")) offer(up ? quote(d + "/" + v + "/bin/python") : std::string(v) + "/bin/python");
    }
    offer(rule);
    if (!inter.empty()) { std::string c; for (auto& w : inter) c += (c.empty() ? "" : " ") + quote(w); offer(c); }
    if (auto k = known().find(r.type); k != known().end()) for (auto& c : k->second) offer(c);
  }
  const bool plain = name.find('.', 1) == name.npos;
  r.offer = binary || script || !r.commands.empty() || !rule.empty() || (x && plain);
  if (r.offer && r.commands.empty() && !binary && rule.empty() && !known().count(r.type) && head.find('\0') == head.npos) { offer("bash"); offer("python3"); }
  return r;
}

// ---------- starting ----------
void detach(gpointer) { setsid(); }  // in the child, before exec
char** c_args(const Args& a) {
  char** v = g_new0(char*, a.size() + 1);
  for (size_t i = 0; i < a.size(); ++i) v[i] = g_strdup(a[i].c_str());
  return v;
}
std::string start(const std::string& dir, const Args& a, const std::string& path, GPid* pid) {
  char **v = c_args(a), **env = g_environ_setenv(g_get_environ(), "PATH", path.c_str(), TRUE);
  GError* e = nullptr; std::string err;
  auto flags = GSpawnFlags(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL | (pid ? G_SPAWN_DO_NOT_REAP_CHILD : 0));
  if (!g_spawn_async(dir.c_str(), v, env, flags, detach, nullptr, pid, &e)) { err = e->message; g_error_free(e); }
  g_strfreev(v); g_strfreev(env);
  return err;
}

// What goes between a terminal's own options and the command to run in it.
Args exec_option(const std::string& prog, bool has_args) {
  std::string n = basename_of(prog);
  if (n == "x-terminal-emulator")
    if (char* real = realpath(prog.c_str(), nullptr)) { n = basename_of(real); free(real); }
  static const std::map<std::string, Args> t = {
    {"cosmic-term", {"--"}}, {"gnome-terminal", {"--"}}, {"ptyxis", {"--"}}, {"kgx", {"--"}}, {"gnome-console", {"--"}}, {"mate-terminal", {"-x"}},
    {"xfce4-terminal", {"-x"}}, {"terminator", {"-x"}}, {"kitty", {}}, {"foot", {}}, {"footclient", {}}, {"xdg-terminal-exec", {}}, {"wezterm", {"start", "--"}},
    {"konsole", {"-e"}}, {"alacritty", {"-e"}}, {"ghostty", {"-e"}}, {"xterm", {"-e"}}, {"urxvt", {"-e"}}, {"st", {"-e"}}};
  if (auto i = t.find(n); i != t.end()) return i->second;
  return has_args ? Args{} : Args{"-e"};        // a terminal set with options of its own already says how
}
std::string start_terminal(const std::string& dir, const Args& command) {
  std::vector<std::string> tries;
  { std::lock_guard l(setup().m); if (!setup().terminal.empty()) tries.push_back(setup().terminal); }
  const bool chosen = !tries.empty();
  if (const char* t = getenv("TERMINAL"); t && *t) tries.push_back(t);
  for (auto t : {"cosmic-term", "x-terminal-emulator", "xdg-terminal-exec", "gnome-terminal", "konsole", "xfce4-terminal", "foot", "kitty", "alacritty", "xterm"}) tries.push_back(t);
  std::string path = wide_path(), err = "No terminal emulator found";
  for (size_t i = 0; i < tries.size(); ++i) {
    Args a = split(tries[i]);
    std::string prog = a.empty() ? "" : find_program(a[0], path, "/");
    if (prog.empty()) { if (chosen && !i) return "The terminal set in Run commands was not found: " + tries[0]; continue; }
    a[0] = prog;
    if (!command.empty()) {
      Args o = exec_option(prog, a.size() > 1);
      a.insert(a.end(), o.begin(), o.end()); a.insert(a.end(), command.begin(), command.end());
    }
    err = start(dir, a, path, nullptr);
    if (err.empty()) return "";
  }
  return err;
}
// Everything is passed as an argument: no name or path ever becomes shell text. Ctrl+C stops the program, not this script.
const char* kHold = R"(PATH=$1; export PATH; cd -- "$2" || exit; shift 2
trap : INT
"$@"; c=$?
if [ "$c" -eq 0 ]; then printf '\n[Finished. Press Enter to close]'; else printf '\n[Ended with code %d. Press Enter to close]' "$c"; fi
read -r _)";
std::string in_terminal(const std::string& dir, const Args& argv, const std::string& path) {
  Args a = {"/bin/sh", "-c", kHold, "feather-fm", path, dir};
  a.insert(a.end(), argv.begin(), argv.end());
  return start_terminal(dir, a);
}
// Without a terminal nobody sees a program fail, so watch its first moments.
std::string in_background(const std::string& dir, const Args& argv, const std::string& path) {
  static std::mutex m; static std::vector<GPid> old;
  {
    std::lock_guard l(m);
    std::erase_if(old, [](GPid p) { return waitpid(p, nullptr, WNOHANG) != 0; });
  }
  GPid pid = 0;
  if (std::string e = start(dir, argv, path, &pid); !e.empty()) return e;
  for (int i = 0, st; i < 30 && !rd::quitting(); ++i) {
    if (waitpid(pid, &st, WNOHANG) == pid) {
      if (WIFEXITED(st) && !WEXITSTATUS(st)) return "";
      return "It ended at once" + (WIFEXITED(st) ? " with code " + std::to_string(WEXITSTATUS(st)) : std::string()) + ". Run it in a terminal to see why";
    }
    usleep(50000);
  }
  std::lock_guard l(m);
  old.push_back(pid);
  return "";
}
}  // namespace

std::vector<RunRule> run_default_rules() {
  return {{"py pyw", "python3"}, {"sh bash", "bash"}, {"zsh", "zsh"}, {"fish", "fish"}, {"js mjs cjs", "node"}, {"ts mts", "node"}, {"pl", "perl"}, {"rb", "ruby"},
          {"php", "php"}, {"lua", "lua"}, {"r", "Rscript"}, {"go", "go run"}, {"jar", "java -jar"}, {"exe", "wine"}};
}
void run_setup(std::vector<RunRule> rules, std::string terminal) {
  std::lock_guard l(setup().m);
  setup().rules = std::move(rules); setup().terminal = std::move(terminal);
}
void run_info(const std::string& path, std::function<void(RunInfo)> done) {
  rd::Cb<RunInfo> cb(std::move(done));
  rd::submit(rd::Lane::Quick, path, [path, cb] { cb.once(nullptr, look(path)); });
}
RunInfo run_info_wait(const std::string& path, int ms) { return rd::wait_for<RunInfo>(path, ms, [path] { return look(path); }); }

void run_file(const std::string& file, const std::string& command, bool terminal, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  rd::submit(rd::Lane::Bulk, file, [=] {
    std::string path = wide_path(), err, how = command; Args a;
    if (how.empty()) {
      RunInfo i = look(file);
      if (!i.can_execute) return cb.once(nullptr, i.why.empty() ? "Not a program" : i.why);
      how = i.how;
    }
    a = how.empty() ? Args{file} : command_for(how, file, path, err);
    if (a.empty()) return cb.once(nullptr, err);
    cb.once(nullptr, terminal ? in_terminal(parent(file), a, path) : in_background(parent(file), a, path));
  });
}
void run_in_terminal(const std::string& dir, std::vector<std::string> argv, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  rd::submit(rd::Lane::Quick, dir, [=] { cb.once(nullptr, in_terminal(dir, argv, wide_path())); });
}
void open_terminal(const std::string& dir, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  rd::submit(rd::Lane::Quick, dir, [=] { cb.once(nullptr, start_terminal(dir, {})); });
}
void find_commands(std::vector<std::string> commands, std::function<void(std::vector<bool>)> done) {
  rd::Cb<std::vector<bool>> cb(std::move(done));
  rd::submit(rd::Lane::Quick, "/", [=] {
    std::vector<bool> out; std::string path = wide_path();
    for (auto& c : commands) { Args a = split(c); out.push_back(!a.empty() && !find_program(a[0], path, "/").empty()); }
    cb.once(nullptr, std::move(out));
  });
}
}  // namespace tk

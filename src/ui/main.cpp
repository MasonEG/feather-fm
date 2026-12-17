#include "sidebar.h"
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <glib.h>
#include <malloc.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>

using namespace tk; using namespace tk::ui;
namespace {
constexpr const char* kVersion = FEATHER_VERSION;

// ---------- poster ----------
// Callbacks wait in our own unbounded queue. Fl::awake only wakes the loop, so its fixed-size ring can be
// full without losing anything: the add_check handler drains the queue on every loop iteration as well.
struct Queue { std::mutex m; std::deque<Fn> q; bool woken = false; };
Queue& queue() { static auto* q = new Queue; return *q; }    // leaked: workers may post during exit
void drain(void* = nullptr) {
  Queue& q = queue(); gint64 until = g_get_monotonic_time() + 12000;
  { std::lock_guard l(q.m); q.woken = false; }
  for (;;) {
    Fn f;
    { std::lock_guard l(q.m); if (q.q.empty()) return; f = std::move(q.q.front()); q.q.pop_front(); }  // one at a time: f may run a nested loop
    f();
    if (g_get_monotonic_time() > until) break;               // let input and drawing in
  }
  { std::lock_guard l(q.m); if (q.q.empty() || q.woken) return; q.woken = true; }
  Fl::awake(drain, nullptr);
}
void poster(Fn f) {
  Queue& q = queue();
  { std::lock_guard l(q.m); q.q.push_back(std::move(f)); if (q.woken) return; q.woken = true; }
  Fl::awake(drain, nullptr);
}

// ---------- command line ----------
// Requests are resolved here, in the calling process, so the running instance does no blocking I/O:
// "D/path" folder, "S/path" file to show selected, "Uuri" remote location, "Lname" special location.
bool add_request(const std::string& arg, bool select, std::vector<std::string>& out) {
  if (arg.rfind("trash:", 0) == 0) { out.push_back("Ltrash:"); return true; }
  if (arg.rfind("recent:", 0) == 0) { out.push_back("Lrecent:"); return true; }
  if (is_remote_uri(arg)) { out.push_back("U" + arg); return true; }
  std::string p = arg.rfind("file:", 0) == 0 ? uri_to_path(arg) : arg;
  if (p.empty()) { fprintf(stderr, "feather-fm: bad location: %s\n", arg.c_str()); return false; }
  char* c = g_canonicalize_filename(p.c_str(), nullptr); p = c; g_free(c);
  struct stat st;
  if (stat(p.c_str(), &st) && lstat(p.c_str(), &st)) { fprintf(stderr, "feather-fm: %s: %s\n", p.c_str(), strerror(errno)); return false; }
  out.push_back((S_ISDIR(st.st_mode) && !select ? "D" : "S") + p);
  return true;
}
void open_requests(const std::vector<std::string>& r) {
  MainWindow* w = nullptr;                                    // the first opens a window, the rest become its tabs
  auto show = [&](const std::string& path) { if (w) w->new_tab(path); else w = MainWindow::open(path); };
  std::vector<std::pair<std::string, std::vector<std::string>>> files;
  for (auto& s : r) {
    if (s.size() < 2) continue;
    std::string v = s.substr(1);
    if (s[0] == 'S' && v[0] == '/') {
      std::string d = parent(v); bool hit = false;
      for (auto& f : files) if (f.first == d) { f.second.push_back(v); hit = true; }
      if (!hit) files.push_back({d, {v}});
    } else if (s[0] == 'D' && v[0] == '/') show(v);
    else if (s[0] == 'L' && (v == "trash:" || v == "recent:")) show(v);
    else if (s[0] == 'U' && is_remote_uri(v)) { show(home_dir()); connect_to(*w, v); }
  }
  for (auto& f : files) { show(f.first); w->view().select_paths(f.second); }
  if (!w) MainWindow::open(home_dir());
}
void usage() {
  puts("Usage: feather-fm [options] [folder, file or URI]...\n"
       "A folder opens in a window; a file opens its folder with the file selected.\n"
       "More than one location opens as tabs. A running feather-fm opens the window itself.\n\n"
       "  --select PATH   show PATH selected in its parent folder\n"
       "  --new-process   do not use or become the shared instance\n"
       "  --version       print the version\n"
       "  --help          print this help");
}
}  // namespace

int main(int argc, char** argv) {
  setlocale(LC_ALL, "");
  signal(SIGPIPE, SIG_IGN);
  bool own = false, bad = false, only_paths = false, given = false; std::vector<std::string> req;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (!only_paths && a.size() > 1 && a[0] == '-') {
      if (a == "--") only_paths = true;
      else if (a == "--help" || a == "-h") { usage(); return 0; }
      else if (a == "--version") { printf("feather-fm %s\n", kVersion); return 0; }
      else if (a == "--new-process") own = true;
      else if (a == "--select") { if (++i >= argc) { fputs("feather-fm: --select needs a path\n", stderr); return 2; } given = true; bad |= !add_request(argv[i], true, req); }
      else { fprintf(stderr, "feather-fm: unknown option %s (see --help)\n", a.c_str()); return 2; }
      continue;
    }
    given = true; bad |= !add_request(a, false, req);
  }
  if (given && req.empty()) return 1;
  if (!own && ipc_forward(req)) return bad;

  mallopt(M_ARENA_MAX, 2);                                    // worker threads would otherwise each grow a heap
  mallopt(M_TRIM_THRESHOLD, 256 * 1024);
  g_set_prgname("feather-fm");
  Fl_Window::default_xclass("feather-fm");
  Fl::lock();
  set_poster(poster);
  Fl::add_check(drain);
  theme_init();
  dialogs_install_op_hooks();
  run_load();
  Sidebar::start();
  if (!own) ipc_listen(open_requests);
  open_requests(req);

  while (!MainWindow::all().empty()) Fl::wait();

  conflicts_cancel_all();
  close_all_dialogs();
  Fl::check();                                                // unmap and free everything first: shutdown can wait on a dead mount
  core_shutdown();
  set_poster({});
  return bad;
}

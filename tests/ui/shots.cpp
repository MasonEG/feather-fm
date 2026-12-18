// Offscreen screenshots and behaviour checks for feather-fm's UI. No window is ever mapped: show() is wrapped.
//   shots [--size N] [--theme ID] [--only NAME] OUTDIR     write PNG files
//   shots --test                              run UI checks
// All files are invented and live in a temporary directory that is removed at the end.
#include "../../src/ui/dialogs_private.h"
#include "../../src/ui/theme_private.h"
#include <FL/Fl_Image_Surface.H>
#include <FL/Fl_PNG_Image.H>
#include <FL/Fl_Scroll.H>
#include <FL/fl_draw.H>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <ftw.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
using namespace tk; using namespace tk::ui;

static std::vector<Fl_Double_Window*> shown_list;
static std::vector<std::string> shown_names;
static std::function<void(Fl_Double_Window*)> on_modal;
static std::string root, demo, outdir, only;
static bool live = false;
extern "C" void __real__ZN16Fl_Double_Window4showEv(Fl_Double_Window* w);
extern "C" void __wrap__ZN16Fl_Double_Window4showEv(Fl_Double_Window* w) {
  if (live) __real__ZN16Fl_Double_Window4showEv(w);
  // Without a window manager FLTK shows a window again to focus it; count it once.
  if (!w->visible()) { shown_list.push_back(w); shown_names.push_back(w->label() ? w->label() : "(no title)"); }
  w->set_visible();
  if (w->modal() && on_modal) on_modal(w);
}
// Invented places: the real ones would show the user's disks and bookmarks.
std::vector<Place> wrapped_places() __asm__("__wrap__ZN2tk6placesEv");
std::vector<Place> wrapped_places() {
  return {{PlaceKind::Home, "Home", home_dir(), "", true, false}, {PlaceKind::Root, "Filesystem", "/", "", true, false}, {PlaceKind::Trash, "Trash", "trash:", "", true, false},
          {PlaceKind::Xdg, "Documents", demo + "/Documents", "", true, false}, {PlaceKind::Xdg, "Downloads", demo + "/Downloads", "", true, false}, {PlaceKind::Xdg, "Pictures", demo + "/Pictures", "", true, false},
          {PlaceKind::Bookmark, "orbit-sim", demo + "/orbit-sim", "", true, false}, {PlaceKind::Bookmark, "ledger", demo + "/ledger", "", true, false},
          {PlaceKind::Volume, "ARCHIVE-2T", "/media/archive", "v1", true, true}, {PlaceKind::Volume, "SDCARD", "", "v2", false, true},
          {PlaceKind::Network, "media on nas", "/net/nas", "n1", true, false}};
}
void wrapped_space(const std::string& p, std::function<void(Space)> f) __asm__("__wrap__ZN2tk10disk_spaceERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEESt8functionIFvNS_5SpaceEEE");
void wrapped_space(const std::string& p, std::function<void(Space)> f) {
  Space s = p == "/media/archive" ? Space{2000000000000ull, 61000000000ull} : Space{1000000000000ull, 412000000000ull};
  post([=] { f(s); });
}

static std::mutex qm; static std::deque<Fn> q;
static void pump(int ms) {
  for (int t = 0; t < ms; t += 5) {
    for (;;) { Fn f; { std::lock_guard l(qm); if (q.empty()) break; f = std::move(q.front()); q.pop_front(); } f(); }
    Fl::wait(0); usleep(5000);
  }
}
static void file(const std::string& rel, off_t size, int days_ago, mode_t mode = 0644) {
  std::string p = demo + "/" + rel; for (size_t i = demo.size() + 1; (i = p.find('/', i)) != std::string::npos; ++i) mkdir(p.substr(0, i).c_str(), 0755);
  int fd = open(p.c_str(), O_CREAT | O_WRONLY, mode); if (fd < 0) { perror(p.c_str()); return; }
  (void)!ftruncate(fd, size); fchmod(fd, mode); timespec t[2]; t[0].tv_sec = t[1].tv_sec = time(nullptr) - days_ago * 86400L - size % 80000; t[0].tv_nsec = t[1].tv_nsec = 0; futimens(fd, t); close(fd);
}
static void text(const std::string& rel, const std::string& s, int days) { file(rel, 0, days); std::ofstream(demo + "/" + rel) << s; }
static void picture(const std::string& rel, int k) {
  const int W = 320, H = 200 + 40 * (k % 3); std::vector<unsigned char> b(W * H * 3);
  for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
    double u = x / (double)W, v = y / (double)H, hill = 0.6 + 0.12 * sin(u * 7 + k) + 0.05 * sin(u * 19 + 2 * k), d = hypot(u - 0.2 - 0.06 * k, (v - 0.28) * 0.7);
    double r = 0.15 + 0.7 * v + 0.1 * (k % 4), g = 0.2 + 0.35 * v + 0.07 * (k % 5), c = 0.75 - 0.5 * v;
    if (d < 0.07) r = 1, g = 0.9, c = 0.6;
    if (v > hill) r = 0.08 + 0.05 * (k % 3), g = 0.25 - 0.2 * (v - hill) + 0.04 * (k % 4), c = 0.16;
    auto q8 = [](double z) { return (unsigned char)(255 * std::min(1.0, std::max(0.0, z))); };
    b[(y * W + x) * 3] = q8(r); b[(y * W + x) * 3 + 1] = q8(g); b[(y * W + x) * 3 + 2] = q8(c);
  }
  file(rel, 0, k * 3); fl_write_png((demo + "/" + rel).c_str(), b.data(), W, H, 3);
}
static void make_files() {
  file("orbit-sim/build/orbit", 1843200, 1, 0755); file("orbit-sim/data/ephemeris-2026.csv", 48211033, 4); file("orbit-sim/data/stations.json", 18233, 9);
  text("orbit-sim/src/integrator.cpp", "// Velocity Verlet step\n#include \"state.h\"\n\nvoid step(State& s, double dt) {\n  const Vec3 a0 = accel(s.pos);\n  s.pos += s.vel * dt + 0.5 * a0 * dt * dt;\n  const Vec3 a1 = accel(s.pos);\n  s.vel += 0.5 * (a0 + a1) * dt;\n}\n", 1);
  file("orbit-sim/src/state.h", 2210, 12); file("orbit-sim/src/main.cpp", 9120, 2); file("orbit-sim/docs/notes.pdf", 884211, 33);
  text("orbit-sim/README.md", "# orbit-sim\n\nSmall n-body integrator with CSV output.\n\n## Build\n\n    cmake -B build && cmake --build build\n\n## Run\n\n    build/orbit data/stations.json --days 30\n\nResults go to `out/`. Energy drift is printed\nevery 1000 steps.\n", 2);
  file("orbit-sim/CMakeLists.txt", 1204, 20); file("orbit-sim/LICENSE", 1071, 300); file("orbit-sim/run.sh", 412, 5, 0755); file("orbit-sim/results-may.tar.gz", 73400320, 44); file("orbit-sim/energy.log", 5120400, 0);
  file("orbit-sim/plot-drift.py", 3011, 7, 0755); file("orbit-sim/trajectory.mp4", 218103808, 15); file("orbit-sim/.gitignore", 40, 300); (void)!symlink("data/stations.json", (demo + "/orbit-sim/current.json").c_str());
  for (int i = 1; i <= 14; ++i) { char b[80]; snprintf(b, sizeof b, "Pictures/IMG_%04d.png", 2040 + i * 3); picture(b, i); }
  for (int i = 0; i < 26; ++i) { char b[80]; snprintf(b, sizeof b, "ledger/2026/statement-%02d.pdf", i + 1); file(b, 80000 + i * 7919, i * 9); }
  file("ledger/summary.ods", 48210, 3); file("ledger/receipts.zip", 9120044, 18);
  for (const char* n : {"field-recorder-manual.pdf", "keyboard-layout.svg", "ubuntu-desktop.iso", "font-specimen.zip", "invoice-0231.pdf", "soundtrack.flac", "tiles-survey.csv"}) file(std::string("Downloads/") + n, 40000 + (off_t)strlen(n) * 1931177, (int)strlen(n));
  file("Documents/plan.odt", 22000, 2); file("Documents/reading-list.md", 1800, 6); file("Documents/summary.ods", 51200, 1);
}
static void shot(const std::string& name, Fl_Widget* w) {
  if (!only.empty() && name != only) return;
  pump(60);
  int W = w->w(), H = w->h(); Fl_Image_Surface s(W, H, 1); Fl_Surface_Device::push_current(&s);
  w->clear_damage(FL_DAMAGE_ALL); s.draw(w); Fl_RGB_Image* im = s.image(); Fl_Surface_Device::pop_current();
  std::string p = outdir + "/" + name + ".png"; int r = fl_write_png(p.c_str(), im); delete im;
  printf("%s %s\n", r ? "FAILED" : "wrote", p.c_str());
}
static Fl_Double_Window* last_dialog() { return shown_list.empty() ? nullptr : shown_list.back(); }
static void done(Fl_Double_Window* w) { w->do_callback(); pump(20); }
static MainWindow* window(const std::string& path, int w = 1100, int h = 640) {
  cfg_set("win.w", std::to_string(w)); cfg_set("win.h", std::to_string(h)); auto* m = MainWindow::open(path); pump(350); return m;
}
static std::string D(const std::string& s) { return demo + "/" + s; }

// ---------- checks ----------
static int fails = 0;
#define CHECK(c) do { bool ok_ = (c); printf("%s  %s\n", ok_ ? "ok  " : "FAIL", #c); fails += !ok_; } while (0)
static void check_shown(size_t before, size_t more) {
  CHECK(shown_list.size() == before + more);
  if (shown_list.size() != before + more) for (size_t i = before; i < shown_names.size(); ++i) printf("      shown: %s\n", shown_names[i].c_str());
}
static bool exists(const std::string& p) { struct stat s; return !lstat(p.c_str(), &s); }
static int key(Fl_Window* w, int k, int state = 0, const char* t = "") {
  static char buf[8]; snprintf(buf, sizeof buf, "%s", t); Fl::e_keysym = Fl::e_original_keysym = k; Fl::e_state = state; Fl::e_text = buf; Fl::e_length = (int)strlen(buf);
  int r = Fl::handle(FL_KEYBOARD, w); pump(40); return r;
}
static void type(Fl_Window* w, const char* s) { for (; *s; ++s) { char t[2] = {*s, 0}; key(w, *s, 0, t); } }
static double lum(uint32_t c) {
  double v[3]; for (int i = 0; i < 3; ++i) { double s = (c >> (16 - 8 * i) & 255) / 255.0; v[i] = s <= 0.04045 ? s / 12.92 : pow((s + 0.055) / 1.055, 2.4); }
  return 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
}
static void theme_tests() {
  static const struct { const char *fg, *bg; double min; } pairs[] = {
    {"text", "bg", 7}, {"text", "panel", 7}, {"text", "row_alt", 7}, {"text", "bar", 4.5}, {"text", "section", 4.5}, {"dim", "bg", 4.5}, {"dim", "panel", 4.5}, {"dim", "row_alt", 4.5}, {"dim", "bar", 4.5},
    {"heading", "bar", 4.5}, {"heading", "section", 4.5}, {"heading", "bg", 4.5}, {"accent_fg", "accent_bg", 4.5}, {"sel_fg", "sel_bg", 4.5}, {"button_fg", "button", 4.5}, {"field_fg", "field", 4.5},
    {"menu_fg", "menu", 7}, {"good", "panel", 4.5}, {"good", "bar", 4.5}, {"bad", "panel", 4.5}, {"bad", "bar", 4.5}, {"accent", "bg", 3}, {"accent", "panel", 3}, {"cursor", "bg", 3},
    {"dir", "bg", 4.5}, {"link", "bg", 4.5}, {"exec", "bg", 4.5}, {"archive", "bg", 4.5}, {"image", "bg", 4.5}, {"media", "bg", 4.5}, {"doc", "bg", 4.5}, {"code", "bg", 4.5}, {"bad", "bg", 4.5}};
  for (auto& [id, body] : builtin_themes()) {
    ThemeDef d; std::string err; CHECK(theme_load(id, d, err) && err.empty() && !d.name.empty());
    for (int i = 0; i < kRoles; ++i) {
      static const char* names[] = {
#define X(f, n) n,
        TK_THEME_ROLES(X)
#undef X
      };
      if (std::string(body).find(std::string("\n") + names[i] + "=") == std::string::npos) { printf("FAIL  %s has no %s\n", id, names[i]); ++fails; }
    }
    for (auto& p : pairs) {
      double a = lum(d.rgb[(size_t)role_index(p.fg)]), b = lum(d.rgb[(size_t)role_index(p.bg)]), r = (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
      if (r < p.min) { printf("FAIL  %s: %s on %s is %.2f, needs %.1f\n", id, p.fg, p.bg, r, p.min); ++fails; }
    }
  }
  // choosing, following the system, live recolouring
  CHECK(theme_current() == "blender-dark"); uchar r, g, b;
  MainWindow* m = window(D("Pictures")); m->view().set_mode(ViewMode::Thumbs); pump(300);
  for (auto& t : theme_list()) { CHECK(theme_set(t.id)); pump(60); Fl_Image_Surface s(m->w(), m->h()); Fl_Surface_Device::push_current(&s); m->clear_damage(FL_DAMAGE_ALL); s.draw(m); Fl_Surface_Device::pop_current(); }
  CHECK(theme_set("bloomberg")); Fl::get_color(theme.bg, r, g, b); CHECK(r == 0 && g == 0 && b == 0); CHECK(theme_mode() == "dark");
  theme_toggle_light(); CHECK(theme.light); theme_toggle_light(); CHECK(theme_current() == "bloomberg");
  CHECK(!theme_set("nope")); CHECK(!theme_set("user:../../etc/passwd")); CHECK(theme_current() == "bloomberg");
  // the picker previews, and cancelling restores
  dlg_themes(); auto* d = static_cast<Dialog*>(last_dialog()); key(d, FL_Home); CHECK(theme_current() == "blender-dark"); key(d, FL_Escape); pump(50); CHECK(theme_current() == "bloomberg");
  // the font picker: choosing, filtering, size, cancelling
  {
    auto list_of = [](Dialog* f) { for (int i = 0; i < f->children(); ++i) if (auto* l = dynamic_cast<ListBox*>(f->child(i))) return l; return (ListBox*)nullptr; };
    const auto fams = font_families(false), monos = font_families(true); CHECK(!fams.empty()); CHECK(!monos.empty()); CHECK(monos.size() <= fams.size());
    theme_set("blender-dark"); const Fonts was = fonts_current();
    for (auto& n : {fams.front(), fams.back()}) { Fonts f = was; f.ui = n; fonts_preview(f); CHECK(std::string(Fl::get_font(theme.font)).find(n) == 0); }
    fonts_restore(); const std::string face = Fl::get_font(theme.font);
    dlg_fonts(); auto* f = static_cast<Dialog*>(last_dialog()); pump(50); CHECK(list_of(f)->count() == (int)fams.size() + 1);
    type(f, fams.back().c_str()); pump(50); CHECK(list_of(f)->count() >= 2 && list_of(f)->count() <= (int)fams.size() + 1); CHECK(Fl::get_font(theme.font) == face);
    key(f, FL_Page_Down); CHECK(fonts_current().ui == fams.back()); CHECK(cfg("ui_font", "") == "");
    key(f, FL_Escape); pump(50); CHECK(Fl::get_font(theme.font) == face); CHECK(fonts_current().ui.empty());
    dlg_fonts(); f = static_cast<Dialog*>(last_dialog()); key(f, FL_Down); key(f, FL_Down); const std::string picked = fonts_current().ui; CHECK(!picked.empty()); key(f, FL_Enter); pump(50);
    CHECK(cfg("ui_font", "") == picked); fonts_restore(); CHECK(fonts_current().ui == picked); CHECK(fonts_current().size == was.size);
    fonts_set(was); theme_set("bloomberg");
  }
  // user themes: inheritance, bad lines reported but harmless
  std::string td = root + "/config/feather-fm/themes"; mkdir((root + "/config/feather-fm").c_str(), 0700); mkdir(td.c_str(), 0700);
  std::ofstream(td + "/mine.theme") << "name=Mine\ninherit=salmon\nbg=#123\ntext=oops\n"; std::string err;
  CHECK(theme_set("user:mine", &err)); CHECK(err.find("line 4") != std::string::npos); Fl::get_color(theme.bg, r, g, b); CHECK(r == 0x11 && g == 0x22 && b == 0x33); CHECK(theme.light);
  CHECK(theme_list().size() == builtin_themes().size() + 1); CHECK(theme_list().back().user);
  unlink((td + "/mine.theme").c_str()); theme_restore(); CHECK(theme_current() == "blender-light");   // a deleted theme falls back
  // COSMIC's switch, when following the system
  std::string cd = root + "/config/cosmic/com.system76.CosmicTheme.Mode/v1"; for (size_t i = root.size() + 1; (i = cd.find('/', i)) != std::string::npos; ++i) mkdir(cd.substr(0, i).c_str(), 0700); mkdir(cd.c_str(), 0700);
  std::ofstream(cd + "/is_dark") << "true"; theme_mode_set("system"); CHECK(theme_current() == "bloomberg"); std::ofstream(cd + "/is_dark") << "false"; theme_restore(); CHECK(theme.light);
  cfg_set("theme_dark", "blender-dark"); theme_mode_set("dark"); mw_request_close(*m); pump(50);
}
// ---------- git and running files ----------
static int sh(const std::string& c) { return system(("cd '" + demo + "' && export GIT_CONFIG_NOSYSTEM=1 && { " + c + "; } >/dev/null 2>&1").c_str()); }
static bool make_repo() {
  std::ofstream(demo + "/.gitconfig") << "[user]\n\tname = Sam Reed\n\temail = sam@example.invalid\n[init]\n\tdefaultBranch = main\n";
  return !sh("cd orbit-sim && truncate -s 2000 data/ephemeris-2026.csv trajectory.mp4 results-may.tar.gz energy.log build/orbit && printf 'build/\\n*.mp4\\n' > .gitignore && git init -q && git add -A && git commit -qm 'Import the simulator'"
             " && git checkout -q -b adaptive-step && echo '// todo' >> src/state.h && git commit -qam 'Try an adaptive step size' && git checkout -q main && printf 'Units are km and days.\\n' >> README.md && git commit -qam 'Say which units are used'"
             " && git clone -q --bare . ../server.git && git remote add origin ../server.git && git fetch -q && git branch -q -u origin/main && git branch -q plot-labels && rm -f ../.hold");
}
static std::vector<TextIn*> inputs(Fl_Group* d) { std::vector<TextIn*> f; for (int i = 0; i < d->children(); ++i) if (auto* t = dynamic_cast<TextIn*>(d->child(i))) f.push_back(t); return f; }
static std::vector<ListBox*> lists(Fl_Group* d) { std::vector<ListBox*> f; for (int i = 0; i < d->children(); ++i) if (auto* t = dynamic_cast<ListBox*>(d->child(i))) f.push_back(t); return f; }
static Btn* button(Fl_Group* d, const char* l) { for (int i = 0; i < d->children(); ++i) if (auto* t = dynamic_cast<Btn*>(d->child(i))) if (t->label() && !strncmp(t->label(), l, strlen(l))) return t; return nullptr; }
static void put(TextIn* i, const std::string& s) { i->value(s.c_str()); i->do_callback(); pump(30); }
static std::string read_all(const std::string& p) { std::ifstream f(p); return std::string(std::istreambuf_iterator<char>(f), {}); }
static void wait_for(std::function<bool()> f, int ms = 8000) { for (int t = 0; t < ms && !f(); t += 20) pump(20); }
static void run_tests() {
  // A stand-in terminal, so nothing opens on the screen.
  std::ofstream(demo + "/term") << "#!/bin/sh\n[ \"$1\" = -e ] && shift\nexec \"$@\" </dev/null >\"" + root + "/screen\" 2>&1\n"; chmod((demo + "/term").c_str(), 0755);
  cfg_set("terminal", demo + "/term"); run_load(); mkdir(D("run").c_str(), 0755);
  text("run/hello.py", "import sys\nprint('hi', sys.argv[0])\n", 0); text("run/tool.sh", "#!/bin/sh\necho tool \"$PWD\"\n", 0); chmod(D("run/tool.sh").c_str(), 0755); text("run/plain.txt", "x", 0);
  MainWindow* m = window(D("run")); auto screen = [] { std::string s; wait_for([&] { s = read_all(root + "/screen"); return s.find("Press Enter") != s.npos; }); unlink((root + "/screen").c_str()); return s; };
  m->view().select_paths({D("run/tool.sh")}); pump(50); CHECK(run_action(*m, "execute")); CHECK(screen().find("tool " + D("run")) == 0);
  m->view().select_paths({D("run/hello.py")}); pump(50); CHECK(!run_action(*m, "execute"));                    // not marked executable
  size_t n = shown_list.size(); CHECK(run_action(*m, "execute_with", "python3")); CHECK(screen().find("hi " + D("run/hello.py")) == 0); check_shown(n, 0);
  CHECK(run_action(*m, "execute_with")); pump(300); check_shown(n, 1); auto* d = static_cast<Dialog*>(last_dialog()); CHECK(std::string(inputs(d)[0]->value()) == "python3");
  put(inputs(d)[0], "python3 -u"); key(d, FL_Enter); CHECK(screen().find("hi ") == 0);
  struct stat st; stat(D("run/hello.py").c_str(), &st); CHECK(!(st.st_mode & 0111));                              // running with a program changes nothing
  m->view().select_paths({D("run")}); run_action(*m, "execute_with"); m->view().select_paths({D("run/plain.txt")}); pump(50); CHECK(!run_action(*m, "execute"));
  // the commands window: a type belongs to one command only, and the choice is kept
  dlg_run_commands(); pump(100); d = static_cast<Dialog*>(last_dialog()); auto* l = lists(d)[0]; const int had = l->count(); CHECK(had == (int)run_default_rules().size());
  button(d, "New")->do_callback(); put(inputs(d)[0], ".PY, foo"); put(inputs(d)[1], "uv run --x %f"); d->def->do_callback(); pump(100); CHECK(l->count() == had + 1);
  CHECK(cfg("run_commands", "").find("pyw=python3\n") == 0); CHECK(cfg("run_commands", "").find("py foo=uv run --x %f\n") != std::string::npos); run_load(); CHECK(cfg("run_commands", "").find("py foo=") != std::string::npos);
  put(inputs(d)[1], ""); d->def->do_callback(); pump(50); CHECK(cfg("run_commands", "").find("py foo=uv") != std::string::npos);
  button(d, "Remove")->do_callback(); pump(50); CHECK(l->count() == had); done(d); cfg_set("run_commands", ""); run_load(); mw_request_close(*m); pump(50);
}
static void divider_tests() {
  const std::string keep = cfg("divider.bookmarks.items", ""); MainWindow* m = window(D("orbit-sim"));
  auto ids = [] { std::string s; for (auto& d : dividers()) s += d.id + " "; return s; };
  CHECK(ids() == "places bookmarks devices network ");
  CHECK(dividers()[0].items.front() == home_dir() && dividers()[0].items.back() == "trash:");   // Places starts with the usual folders
  // Add to: a folder with a space and a percent sign survives the settings file
  text("odd name 100%/x", "x", 0); const std::string odd = D("odd name 100%");
  m->view().go(demo); pump(300); m->view().select_paths({odd}); pump(50);
  CHECK(run_action(*m, "add_to", "places")); CHECK(dividers()[0].items.back() == odd);
  run_action(*m, "add_to", "places"); auto all = dividers(); CHECK(std::count(all[0].items.begin(), all[0].items.end(), odd) == 1);   // never twice
  // a divider of one's own goes before Devices, can be renamed, and deleted; the fixed three stay
  const std::string id = divider_new("Projects"); CHECK(ids() == "places bookmarks " + id + " devices network ");
  divider_add(id, odd); auto v = dividers(); CHECK(v[2].name == "Projects" && v[2].items.size() == 1);
  std::swap(v[0], v[3]); v[3].name = "Spots"; dividers_store(v); v = dividers(); CHECK(v[0].id == "devices" && v[3].id == "places" && v[3].name == "Spots");
  v.erase(v.begin() + 2); v.erase(v.begin() + 0); dividers_store(v); CHECK(ids() == "bookmarks places network devices ");   // the fixed ones come back
  divider_remove("places", odd); all = dividers(); CHECK(std::count(all[1].items.begin(), all[1].items.end(), odd) == 0);
  v = dividers(); v.erase(v.begin()); dividers_store(v); m->view().select_none(); CHECK(run_action(*m, "bookmark"));
  bool again = false; for (auto& x : dividers()) again |= x.name == "Bookmarks" && x.items.size() == 1 && x.items[0] == demo; CHECK(again);   // Ctrl+D makes it again
  dlg_dividers(); pump(100); auto* d = static_cast<Dialog*>(last_dialog()); CHECK(lists(d)[0]->count() == (int)dividers().size()); done(d);
  for (const std::string& k : std::vector<std::string>{"dividers", "divider.places.items", "divider.places.name", "divider." + id + ".items", "divider." + id + ".name"}) cfg_set(k, "");
  cfg_set("dividers", "places bookmarks devices network"); cfg_set("divider.bookmarks.items", keep);
  mw_request_close(*m); pump(50);
}
static void git_tests() {
  if (!git_installed()) { puts("git is not installed, skipped"); return; }
  CHECK(make_repo()); const std::string repo = D("orbit-sim"); MainWindow* m = window(repo); m->view().select_none(); pump(50);
  GitHead g = git_here(*m); CHECK(g.root == repo && g.branch == "main"); CHECK(!run_action(*m, "git_init") && !run_action(*m, "git_stage"));
  // a repository seen from the folder above is reached by selecting it
  m->view().go(demo); pump(700); CHECK(!git_here(*m)); m->view().select_paths({repo}); pump(50); CHECK(git_here(*m).root == repo); m->view().go(repo); pump(700);
  // stage from the list, commit
  { std::ofstream(repo + "/README.md", std::ios::app) << "more\n"; std::ofstream(repo + "/new file.txt") << "x\n"; } pump(700);
  m->view().select_paths({repo + "/new file.txt"}); pump(50); CHECK(run_action(*m, "git_stage")); pump(500);
  CHECK(run_action(*m, "git_status")); auto* d = static_cast<Dialog*>(last_dialog()); auto* l = lists(d)[0]; wait_for([&] { return l->count() == 2; }); CHECK(l->count() == 2); pump(300); CHECK(lists(d)[1]->count() > 4);
  CHECK(!d->def->active()); put(inputs(d)[0], "Add a file"); CHECK(d->def->active()); d->def->do_callback(); wait_for([&] { return l->count() == 1; }); CHECK(l->count() == 1); CHECK(!sh("cd orbit-sim && git log -1 --format=%s | grep -qx 'Add a file' && test \"$(git status --porcelain)\" = ' M README.md'"));
  l->take_focus(); l->select(0); key(d, ' ', 0, " "); wait_for([&] { return d->def->label() == std::string("Commit (1 file)"); }); CHECK(std::string(d->def->label()) == "Commit (1 file)"); key(d, ' ', 0, " "); wait_for([&] { return d->def->label() == std::string("Commit"); }); CHECK(std::string(d->def->label()) == "Commit");
  size_t n = shown_list.size(); dlg_git_status(g); CHECK(shown_list.size() == n); done(d);                          // one window for each repository
  // push, then checkout: refused when it would overwrite, done when it would not
  run_action(*m, "git_push"); wait_for([&] { return !sh("cd orbit-sim && test $(git rev-parse main) = $(git -C ../server.git rev-parse main)"); }); CHECK(!sh("cd orbit-sim && test $(git rev-parse main) = $(git -C ../server.git rev-parse main)"));
  { std::ofstream(repo + "/src/state.h", std::ios::app) << "mine\n"; } const std::string mine = read_all(repo + "/src/state.h");
  m->view().select_none(); n = shown_list.size(); run_action(*m, "git_checkout"); d = static_cast<Dialog*>(last_dialog()); l = lists(d)[0]; wait_for([&] { return l->count() >= 3; }); CHECK(l->count() == 3);
  put(inputs(d)[0], "adaptive-step"); CHECK(l->count() == 1); d->def->do_callback(); wait_for([&] { return shown_list.size() == n + 2; }); check_shown(n, 2); CHECK(git_head_wait(repo, 1000).branch == "main" && read_all(repo + "/src/state.h") == mine); done(last_dialog());
  put(inputs(d)[0], "-x"); d->def->do_callback(); pump(300); CHECK(d->shown() || d->visible()); put(inputs(d)[0], "try/new"); CHECK(l->count() == 2); d->def->do_callback(); wait_for([&] { return git_head_wait(repo, 1000).branch == "try/new"; });
  CHECK(git_head_wait(repo, 1000).branch == "try/new" && read_all(repo + "/src/state.h") == mine); pump(200);
  run_action(*m, "git_stash"); wait_for([&] { return read_all(repo + "/src/state.h") != mine; }); CHECK(read_all(repo + "/src/state.h") != mine); pump(300); run_action(*m, "git_unstash"); wait_for([&] { return read_all(repo + "/src/state.h") == mine; }); CHECK(read_all(repo + "/src/state.h") == mine); pump(300);
  run_action(*m, "git_log"); d = static_cast<Dialog*>(last_dialog()); wait_for([&] { return lists(d)[1]->count() > 5; }); CHECK(lists(d)[0]->count() == 3 && lists(d)[1]->count() > 5); done(d);
  // clone, and what it says when that fails
  m->view().go(D("Documents")); pump(700); dlg_git_clone(*m, D("Documents")); d = static_cast<Dialog*>(last_dialog()); CHECK(!d->def->active()); put(inputs(d)[0], demo + "/nothing.git"); CHECK(std::string(inputs(d)[2]->value()) == "nothing"); d->def->do_callback(); wait_for([&] { return d->def->active(); }); CHECK(!exists(D("Documents/nothing")) && git_clones() == 0);
  put(inputs(d)[0], demo + "/server.git"); CHECK(std::string(inputs(d)[2]->value()) == "server"); put(inputs(d)[2], "copy"); put(inputs(d)[0], demo + "/server.git/"); CHECK(std::string(inputs(d)[2]->value()) == "copy"); d->def->do_callback();
  wait_for([&] { return m->view().path() == D("Documents/copy"); }); CHECK(m->view().path() == D("Documents/copy") && exists(D("Documents/copy/README.md"))); mw_request_close(*m); pump(100);
}
static void tests() {
  MainWindow* m = window(D("orbit-sim")); FileView& v = m->view();
  CHECK(v.stats().total >= 10); CHECK(v.path() == D("orbit-sim"));
  v.take_focus(); CHECK(m->contains(Fl::focus()));
  // path bar with completion
  key(m, 'l', FL_CTRL); CHECK(dynamic_cast<Fl_Input*>(Fl::focus()) != nullptr);
  auto* in = dynamic_cast<Fl_Input*>(Fl::focus());
  in->value((demo + "/Docu").c_str()); in->insert_position(in->size()); in->do_callback(); key(m, FL_Tab); pump(200);
  CHECK(std::string(in->value()) == demo + "/Documents/");
  // Delete in a text field must not trash the selected file
  v.select_paths({D("orbit-sim/LICENSE")}); in->take_focus(); in->insert_position(in->size());
  key(m, FL_Delete); key(m, FL_Delete, FL_SHIFT); key(m, 'x', FL_CTRL); key(m, FL_F + 2); pump(300);
  CHECK(exists(D("orbit-sim/LICENSE"))); CHECK(m->contains(Fl::focus()));
  in->value((demo + "/Documents/").c_str()); key(m, FL_Enter); pump(400); CHECK(m->view().path() == D("Documents"));
  // a typed file opens its folder with the file selected
  key(m, 'l', FL_CTRL); in->value(D("orbit-sim/run.sh").c_str()); key(m, FL_Enter); pump(500);
  CHECK(m->view().path() == D("orbit-sim")); CHECK(m->view().selected_paths() == std::vector<std::string>{D("orbit-sim/run.sh")});
  key(m, FL_Left, FL_ALT); pump(300); CHECK(m->view().path() == D("Documents")); key(m, FL_Right, FL_ALT); pump(300);
  // filter and Escape
  key(m, '/', 0, "/"); type(m, "cmake"); pump(100); CHECK(m->view().stats().total == 1); key(m, FL_Escape); pump(100); CHECK(m->view().stats().total > 5);
  // palette
  key(m, 'p', FL_CTRL | FL_SHIFT); type(m, "split"); key(m, FL_Enter); pump(200); CHECK(m->other_view() != nullptr);
  key(m, FL_F + 3); pump(100); CHECK(m->other_view() == nullptr);
  // search
  key(m, 'f', FL_CTRL); type(m, "stations"); key(m, FL_Enter); pump(500); CHECK(m->view().source() == FileView::Source::Search); CHECK(m->view().stats().total == 1);
  op_rename({{D("orbit-sim/data/stations.json"), "places.json"}}); pump(700); CHECK(m->view().source() == FileView::Source::Search); CHECK(m->view().stats().total == 0); undo(); pump(700); CHECK(m->view().stats().total == 1);
  key(m, FL_Escape); pump(300); CHECK(m->view().source() == FileView::Source::Folder);
  // tabs
  key(m, 't', FL_CTRL); CHECK(mw_tab_count(*m) == 2); key(m, 'w', FL_CTRL); CHECK(mw_tab_count(*m) == 1); key(m, 't', FL_CTRL | FL_SHIFT); CHECK(mw_tab_count(*m) == 2); key(m, 'w', FL_CTRL);
  // permanent delete: Enter must cancel, only the explicit button deletes
  m->view().select_paths({D("orbit-sim/LICENSE")}); pump(50); m->view().take_focus();
  on_modal = [](Fl_Double_Window* w) { Fl::focus(nullptr); auto* d = static_cast<Dialog*>(w); d->def->take_focus(); CHECK(std::string(d->def->label()) == "Cancel"); key(w, FL_Enter); CHECK(!d->accepted); };
  key(m, FL_Delete, FL_SHIFT); pump(300); CHECK(exists(D("orbit-sim/LICENSE")));
  on_modal = [](Fl_Double_Window* w) { static_cast<Dialog*>(w)->accepted = true; };
  m->view().take_focus(); key(m, FL_Delete, FL_SHIFT); pump(600); CHECK(!exists(D("orbit-sim/LICENSE")));
  on_modal = nullptr;
  // new folder, undo
  run_action(*m, "new_folder", "fresh"); pump(500); CHECK(exists(D("orbit-sim/fresh"))); CHECK(m->view().selected_paths() == std::vector<std::string>{D("orbit-sim/fresh")});
  m->view().take_focus(); key(m, 'z', FL_CTRL); pump(700); CHECK(!exists(D("orbit-sim/fresh")));
  // conflicts queue, and closing a dialog answers CancelAll
  size_t before = shown_list.size();
  OpStatus last1, last2; op_copy({D("Documents/summary.ods")}, D("ledger"), [&](const OpStatus& s) { last1 = s; }); op_copy({D("Documents/summary.ods")}, D("ledger"), [&](const OpStatus& s) { last2 = s; });
  pump(500); check_shown(before, 1); CHECK(ops_running() == 2);
  done(shown_list.back()); pump(500); check_shown(before, 2); CHECK(last1.state == OpState::Cancelled);
  conflicts_cancel_all(); pump(500); CHECK(last2.state == OpState::Cancelled); CHECK(ops_running() == 0);
  struct stat st; stat(D("ledger/summary.ods").c_str(), &st); CHECK(st.st_size == 48210);
  // cancelling a waiting operation closes its prompt; another operation's prompt then appears
  before = shown_list.size(); uint64_t id = op_copy({D("Documents/summary.ods")}, D("ledger")); pump(300); op_copy({D("Documents/plan.odt")}, D("Documents/../ledger")); pump(300);
  check_shown(before, 1); op_cancel(id); pump(400); CHECK(ops_running() == 0); op_copy({D("Documents/summary.ods")}, D("ledger")); pump(400); check_shown(before, 2); conflicts_cancel_all(); pump(300);
  op_compress({D("Documents/plan.odt")}, D("ledger/receipts.zip")); pump(500); check_shown(before, 3); conflicts_cancel_all(); pump(300); stat(D("ledger/receipts.zip").c_str(), &st); CHECK(st.st_size == 9120044);
  // credentials: closing replies ok=false exactly once; Enter on a question is Cancel
  int replies = 0; bool ok = true; auto cb = [&](Credentials c) { ++replies; ok = c.ok; };
  ask_credentials("The identity of the server is unknown.\nOK means: Log In Anyway", "", cb); auto* d = static_cast<Dialog*>(last_dialog()); CHECK(std::string(d->def->label()) == "Cancel");
  key(d, FL_Enter); pump(50); CHECK(replies == 1 && !ok); ok = true; ask_credentials("Password", "sam", cb); done(last_dialog()); CHECK(replies == 2 && !ok);
  // batch rename detects collisions
  dlg_bulk_rename({D("ledger/2026/statement-01.pdf"), D("ledger/2026/statement-02.pdf")}); d = static_cast<Dialog*>(last_dialog()); pump(200);
  std::vector<TextIn*> f; for (int i = 0; i < d->children(); ++i) if (auto* t = dynamic_cast<TextIn*>(d->child(i))) f.push_back(t);
  f[0]->value("statement-01"); f[1]->value("statement-03"); f[0]->do_callback(); CHECK(!d->def->active());
  f[1]->value("january"); f[1]->do_callback(); CHECK(d->def->active()); d->def->do_callback(); pump(500); CHECK(exists(D("ledger/2026/january.pdf"))); CHECK(exists(D("ledger/2026/statement-02.pdf")));
  // a window closed while work is pending leaves nothing dangling
  MainWindow* w2 = MainWindow::open(D("Pictures")); dlg_properties({D("Pictures")}); connect_to(*w2, "nosuch-scheme://x"); mw_request_close(*w2); pump(400);
  CHECK(MainWindow::all().size() == 1);
  for (int i = 0; i < 20; ++i) { auto* w = MainWindow::open(D("ledger/2026")); w->toggle_split(); w->toggle_preview(); pump(10); mw_request_close(*w); }
  pump(1500); CHECK(MainWindow::all().size() == 1);
  // keys bound to the window under the mouse must not act on files while a dialog has focus
  dlg_shortcuts(); pump(20); m->view().select_paths({D("orbit-sim/run.sh")}); static_cast<Dialog*>(last_dialog())->def->take_focus(); Fl::e_keysym = FL_Delete; Fl::e_state = 0; Fl::e_length = 0; CHECK(!m->handle(FL_SHORTCUT)); pump(300); CHECK(exists(D("orbit-sim/run.sh")));
  for (auto& o : ops_log()) { printf("op %s state %d", o.title.c_str(), (int)o.state); for (auto& e : o.errors) printf(" | %s", e.c_str()); puts(""); }
  printf("%d failed\n", fails);
}

// Menus run their own event loop in real windows, so --menu shows one window for about a second.
static void menu_shot() {
  MainWindow* m = window(D("orbit-sim")); m->view().select_paths({D("orbit-sim/README.md")}); pump(300);
  for (int i = 0; i < 4; ++i) Fl::add_timeout(0.3 + 0.1 * i, [](void* p) { int k = (int)(intptr_t)p; Fl_Window* w = Fl::first_window();
    if (k < 3) { if (w) { Fl::e_keysym = FL_Down; Fl::e_state = 0; Fl::e_length = 0; Fl::handle(FL_KEYBOARD, w); } return; }
    if (w && !w->parent()) { Fl_Image_Surface s(w->w(), w->h(), 1); Fl_Surface_Device::push_current(&s); w->clear_damage(FL_DAMAGE_ALL); s.draw(w); Fl_RGB_Image* im = s.image(); Fl_Surface_Device::pop_current(); fl_write_png((outdir + "/menu.png").c_str(), im); delete im; }
    Fl::e_keysym = FL_Escape; Fl::handle(FL_KEYBOARD, w); }, (void*)(intptr_t)i);
  popup_context_menu(*m, true);
}
static void shots() {
  MainWindow* m = window(D("orbit-sim")); tk::ui::mw_ops_changed(nullptr); OpStatus none; mw_ops_changed(&none);
  m->toggle_preview(); m->view().select_paths({D("orbit-sim/README.md")}); pump(500); shot("main", m);
  m->focus_command(">"); if (auto* in = dynamic_cast<Fl_Input*>(Fl::focus())) { in->value("co"); in->do_callback(); } pump(50); shot("palette", m); mw_escape(*m);
  m->toggle_preview(); m->view().go(D("ledger")); m->new_tab(D("ledger/2026")); m->new_tab(D("Documents")); m->next_tab(-1);
  m->toggle_split(); m->view().go(D("orbit-sim")); pump(400); m->view().select_paths({D("orbit-sim/energy.log"), D("orbit-sim/results-may.tar.gz")}); shot("split-tabs", m);
  m->toggle_split(); mw_close_other_tabs(*m);
  m->view().go(D("Pictures")); m->view().set_mode(ViewMode::Thumbs); for (int i = 0; i < 2; ++i) { pump(700); Fl_Image_Surface pre(m->w(), m->h()); m->clear_damage(FL_DAMAGE_ALL); pre.draw(m); } /* drawing requests the images */ pump(700); shot("thumbnails", m); m->view().set_mode(ViewMode::List);
  std::vector<std::string> p; for (int i = 1; i <= 14; ++i) { char b[64]; snprintf(b, sizeof b, "Pictures/IMG_%04d.png", 2040 + i * 3); p.push_back(D(b)); }
  dlg_bulk_rename(p); auto* d = last_dialog(); std::vector<TextIn*> f; for (int i = 0; i < d->children(); ++i) if (auto* t = dynamic_cast<TextIn*>(d->child(i))) f.push_back(t);
  f[0]->value("IMG_"); f[1]->value("ridge-"); f[2]->value("[C]_[N][E]"); f[0]->do_callback(); pump(200); shot("batch-rename", d); done(d);
  op_copy({D("Documents/summary.ods")}, D("ledger")); pump(500); shot("conflict", last_dialog());
  dlg_themes(); pump(50); shot("themes", last_dialog()); done(last_dialog());
  dlg_fonts(); pump(50); shot("fonts", last_dialog()); done(last_dialog());
  dlg_operations(); pump(50); shot("operations", last_dialog()); done(last_dialog()); conflicts_cancel_all(); pump(200);
  dlg_properties({D("orbit-sim")}); pump(400); shot("properties", last_dialog()); done(last_dialog());
  dlg_properties({D("orbit-sim/run.sh")}); pump(300); key(last_dialog(), FL_Right); shot("permissions", last_dialog()); done(last_dialog());
  ask_credentials("The authenticity of host 'nas.example' can't be established.\nED25519 key fingerprint is SHA256:3vXo9n0wqk7Yc2Jt5LrFhZ8mQe1aUdPbGsKiTx4R6yM.\nIf this is not the key you expect, someone may be intercepting the connection.\nOK means: Log In Anyway", "", [](Credentials) {}); shot("host-key", last_dialog()); done(last_dialog());
  cfg_set("terminal", ""); run_load(); dlg_run_commands(); pump(200); shot("run-commands", last_dialog()); done(last_dialog());
  dlg_dividers(); pump(100); shot("dividers", last_dialog()); done(last_dialog());
  text("run/main.py", "print(1)\n", 0); execute_with(*m, D("run/main.py"), ""); pump(300); shot("execute-with", last_dialog()); done(last_dialog());
  if (make_repo()) {
    sh("cd orbit-sim && echo 'New: --days accepts fractions.' >> README.md && sed -i 's/dt \\* dt/h2/' src/integrator.cpp && git add src && echo x > src/kepler.cpp && rm LICENSE && echo a >> docs/notes.pdf && git add docs");
    m->view().go(D("orbit-sim")); pump(700); m->view().select_none(); shot("git-repo", m); GitHead g = git_here(*m);
    dlg_git_status(g); pump(600); for (int i = 0; i < 3; ++i) lists(last_dialog())[0]->key(FL_Down); pump(400); put(inputs(last_dialog())[0], "Use the squared step"); shot("git-status", last_dialog()); done(last_dialog());
    dlg_git_checkout(g); pump(400); shot("git-checkout", last_dialog()); put(inputs(last_dialog())[0], "plot"); shot("git-checkout-new", last_dialog()); done(last_dialog());
    dlg_git_log(g, ""); pump(600); shot("git-log", last_dialog()); done(last_dialog());
    dlg_git_clone(*m, D("Documents")); put(inputs(last_dialog())[0], "MasonEG/feather-fm"); shot("git-clone", last_dialog()); done(last_dialog());
  }
  dlg_shortcuts(); shot("shortcuts", last_dialog()); done(last_dialog());
  on_modal = [](Fl_Double_Window* w) { shot("confirm", w); }; dlg_confirm("Delete permanently", "Permanently delete 3 items?\nThey will not go to the trash and cannot be restored.", "Delete 3 items", true); on_modal = nullptr;
}

int main(int argc, char** argv) {
  bool test = false; std::string pick; const char* size = "14";
  for (int i = 1; i < argc; ++i) { std::string a = argv[i]; if (a == "--test") test = true; else if (a == "--menu") live = true; else if (a == "--theme" && i + 1 < argc) pick = argv[++i]; else if (a == "--size" && i + 1 < argc) size = argv[++i]; else if (a == "--only" && i + 1 < argc) only = argv[++i]; else outdir = a; }
  if (!test && outdir.empty()) { puts("usage: shots [--size N] [--only NAME] OUTDIR | shots --test"); return 2; }
  if (!test) mkdir(outdir.c_str(), 0755);
  const char* td = getenv("TMPDIR"); std::string tt = std::string(td && *td ? td : "/tmp") + "/demo-XXXXXX"; char* t = tt.data(); if (!mkdtemp(t)) return 1;
  root = t; demo = root + "/home"; mkdir(demo.c_str(), 0755); mkdir((root + "/run").c_str(), 0700);
  setenv("HOME", demo.c_str(), 1); setenv("XDG_CONFIG_HOME", (root + "/config").c_str(), 1); setenv("XDG_DATA_HOME", (root + "/data").c_str(), 1); setenv("XDG_CACHE_HOME", (root + "/cache").c_str(), 1); setenv("XDG_RUNTIME_DIR", (root + "/run").c_str(), 1);
  setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent", 1); setenv("GIO_USE_VFS", "local", 1);
  mkdir((root + "/config").c_str(), 0700); mkdir((root + "/data").c_str(), 0700); make_files();
  Fl::lock(); set_poster([](Fn f) { { std::lock_guard l(qm); q.push_back(std::move(f)); } Fl::awake(); });
  cfg_set("font_size", size); theme_init(); dialogs_install_op_hooks();
  cfg_set("divider.bookmarks.items", demo + "/orbit-sim " + demo + "/ledger");
  if (test) { theme_tests(); run_tests(); divider_tests(); git_tests(); tests(); } else { if (!pick.empty() && !theme_set(pick)) { puts("no such theme"); return 2; } live ? menu_shot() : shots(); }
  auto all = MainWindow::all(); for (auto* w : all) mw_request_close(*w);
  close_all_dialogs(); pump(50); core_shutdown(); set_poster({});
  nftw(root.c_str(), [](const char* p, const struct stat*, int, FTW*) { return remove(p); }, 32, FTW_DEPTH | FTW_PHYS);
  fflush(stdout); return fails != 0;
}

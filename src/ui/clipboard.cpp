#include "fileview_private.h"
#include <FL/Fl_Widget.H>
#include <FL/platform.H>
#include <unordered_set>

namespace tk::ui {
// These need our FLTK patch (patches/). They only affect the native Wayland backend.
void native_uris(bool on) {
#ifdef FLTK_USE_WAYLAND
  fl_wl_raw_uri_list = on;
#else
  (void)on;
#endif
}
namespace {
std::string& drag_text() { static auto* s = new std::string; return *s; }
void copy_text(const std::string& s, bool cut) {
#ifdef FLTK_USE_WAYLAND
  fl_wl_copy_is_cut = cut;
#else
  (void)cut;
#endif
  Fl::copy(s.data(), static_cast<int>(s.size()), 1);
#ifdef FLTK_USE_WAYLAND
  fl_wl_copy_is_cut = 0;
#endif
}
struct Clip { std::vector<std::string> paths; std::string text; bool cut = false; std::unordered_set<std::string> cut_set; };
Clip& clip() { static Clip* c = new Clip; return *c; }

void redraw_all() { for (Fl_Window* w = Fl::first_window(); w; w = Fl::next_window(w)) w->redraw(); }

bool inside(const std::string& dir, const std::string& tree) {       // dir == tree or below it
  return dir == tree || (dir.size() > tree.size() && !dir.compare(0, tree.size(), tree) && dir[tree.size()] == '/');
}

// Drops sources that would be copied/moved into themselves and, for moves, ones already in dir.
std::vector<std::string> sane(std::vector<std::string> v, const std::string& dir, bool move) {
  std::erase_if(v, [&](const std::string& p) { return p == "/" || inside(dir, p) || (move && parent(p) == dir); });
  return v;
}

// The system clipboard is the authority: whatever it holds now is compared with what we put there.
class Receiver : public Fl_Widget {
public:
  std::string dir;
  Receiver() : Fl_Widget(0, 0, 0, 0) {}
  void draw() override {}
  int handle(int e) override {
    if (e != FL_PASTE || dir.empty()) return 0;
    const std::string into = std::move(dir);
    dir.clear();
    const std::string text(Fl::event_text() ? Fl::event_text() : "", static_cast<size_t>(std::max(0, Fl::event_length())));
    Clip& c = clip();
    const bool ours = !c.paths.empty() && text == c.text;
    if (!ours && !c.paths.empty()) { c = Clip{}; redraw_all(); }      // someone else owns the clipboard: forget our stale cut
    bool cut = false;
    std::vector<std::string> src = ours ? c.paths : parse_uris(text, &cut);
    if (ours) cut = c.cut;
    src = sane(std::move(src), into, cut);
    if (src.empty()) return 1;
    if (!cut) { op_copy(std::move(src), into, select_results_in(into)); return 1; }
    c = Clip{};
    Fl::copy("", 0, 1);                                               // the originals are about to disappear
    redraw_all();
    op_move(std::move(src), into, select_results_in(into));
    return 1;
  }
};
Receiver& receiver() {
  static Receiver* r = [] { Fl_Group* g = Fl_Group::current(); Fl_Group::current(nullptr); auto* w = new Receiver; Fl_Group::current(g); return w; }();
  return *r;
}
}

// Accepts text/uri-list, the x-special/gnome-copied-files text form, and bare absolute paths, which is
// what FLTK's Wayland backend turns a text/uri-list into. Anything else in the text rejects all of it.
std::vector<std::string> parse_uris(const std::string& text, bool* cut) {
  std::vector<std::string> out;
  if (cut) *cut = false;
  bool first = true;
  for (size_t p = 0; p < text.size();) {
    size_t e = text.find('\n', p);
    if (e == std::string::npos) e = text.size();
    std::string line = text.substr(p, e - p);
    p = e + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\0')) line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    if (line.rfind("x-special/", 0) == 0) continue;
    if (first && (line == "copy" || line == "cut")) { if (cut) *cut = line == "cut"; first = false; continue; }
    first = false;
    std::string path = line.rfind("file://", 0) == 0 ? uri_to_path(line) : line;
    if (path.empty() || path[0] != '/') { if (cut) *cut = false; return {}; }
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    out.push_back(std::move(path));
  }
  return out;
}

void set_drag_text(const std::vector<std::string>& paths, std::string& out) {
  out.clear();
  for (const auto& p : paths) { if (!out.empty()) out += '\n'; out += path_to_uri(p); }
}

void remember_drag(const std::string& text) { drag_text() = text; }

void clip_set(const std::vector<std::string>& paths, bool cut) {
  if (paths.empty()) return;
  Clip& c = clip();
  c = Clip{};
  c.paths = paths;
  c.cut = cut;
  if (cut) c.cut_set.insert(paths.begin(), paths.end());
  set_drag_text(paths, c.text);
  copy_text(c.text, cut);
  redraw_all();
}

// Another application may have put files there without telling us, and asking is a blocking round trip
// on X11 that also discards events. Paste therefore stays available and does nothing without files.
bool clip_has_files() { return true; }

void clip_paste_into(const std::string& dir) {
  if (dir.empty() || dir[0] != '/') return;
  receiver().dir = dir;
  native_uris(true);
#ifdef FLTK_USE_WAYLAND
  fl_wl_paste_copied_files = 1;
#endif
  Fl::paste(receiver(), 1);
#ifdef FLTK_USE_WAYLAND
  fl_wl_paste_copied_files = 0;
#endif
  native_uris(false);
}

bool own_drag(const std::string& text) { return !drag_text().empty() && text == drag_text(); }

bool clip_is_cut(const std::string& path) {
  const Clip& c = clip();
  return c.cut && c.cut_set.count(path) != 0;
}

void drop_uris(const std::string& text, const std::string& dir, bool move) {
  if (dir.empty() || dir[0] != '/') return;
  auto src = sane(parse_uris(text), dir, move);
  if (src.empty()) return;
  if (move) op_move(std::move(src), dir, select_results_in(dir));
  else op_copy(std::move(src), dir, select_results_in(dir));
}
}

#include "sidebar.h"
#include <FL/Fl_Menu_Item.H>
#include <FL/fl_draw.H>
#include <algorithm>
#include <map>
#include <sys/stat.h>

namespace tk::ui {
namespace {
std::vector<Sidebar*> bars;
std::map<std::string, Space>& spaces() { static auto* m = new std::map<std::string, Space>; return *m; }
std::string target(const Place& p) { return p.kind == PlaceKind::Trash ? "trash:" : p.path; }
bool is_volume(const Place& p) { return p.kind == PlaceKind::Volume || p.kind == PlaceKind::Network; }
// Collapsed sections, by heading, shared by every window and remembered.
std::vector<std::string> collapsed() {
  std::vector<std::string> v; std::string s = cfg("sidebar.collapsed", "");
  for (size_t i = 0; i < s.size();) { size_t e = s.find(',', i); if (e == std::string::npos) e = s.size(); if (e > i) v.push_back(s.substr(i, e - i)); i = e + 1; }
  return v;
}
bool is_collapsed(const std::string& h) { auto v = collapsed(); return std::find(v.begin(), v.end(), h) != v.end(); }
int gap() { return theme.row_h / 2; }      // space above each section but the first
}

Sidebar::Sidebar(MainWindow& win, int x, int y, int w, int h) : Fl_Widget(x, y, w, h), win_(win) { bars.push_back(this); rebuild(); }
Sidebar::~Sidebar() { bars.erase(std::remove(bars.begin(), bars.end(), this), bars.end()); }

void Sidebar::start() {
  places_start([] { for (auto* b : bars) b->rebuild(); refresh_space(); });
  refresh_space();
  Fl::add_timeout(60, tick);
}
void Sidebar::tick(void*) { if (!bars.empty()) refresh_space(); Fl::repeat_timeout(60, tick); }
void Sidebar::refresh_space() {
  for (auto& p : places()) {
    if (!p.mounted || p.path.empty() || (p.kind != PlaceKind::Root && p.kind != PlaceKind::Volume)) continue;
    disk_space(p.path, [path = p.path](Space s) { spaces()[path] = s; for (auto* b : bars) b->redraw(); });
  }
}

void Sidebar::rebuild() {
  Row was; const bool had = key_ >= 0 && key_ < (int)rows_.size(); if (had) was = rows_[(size_t)key_];
  rows_.clear(); hover_ = key_ = drop_ = -1;
  auto all = places();
  bool hide = false;
  auto head = [&](const char* t) { Row r; r.header = true; r.label = t; rows_.push_back(r); hide = is_collapsed(t); };
  auto add = [&](const Place& p) { if (hide) return; Row r; r.label = p.label; r.place = p; rows_.push_back(r); };
  auto kind = [&](std::initializer_list<PlaceKind> ks) {
    for (auto& p : all) if (std::find(ks.begin(), ks.end(), p.kind) != ks.end()) add(p);
  };
  head("PLACES");
  kind({PlaceKind::Home});
  Place rec{PlaceKind::Xdg, "Recent", "recent:", ""}; add(rec);
  kind({PlaceKind::Xdg});
  bool trash = false; for (auto& p : all) trash |= p.kind == PlaceKind::Trash;
  if (trash) kind({PlaceKind::Trash}); else add(Place{PlaceKind::Trash, "Trash", "trash:", ""});
  head("BOOKMARKS");
  size_t before = rows_.size();
  kind({PlaceKind::Bookmark});
  if (rows_.size() == before && !hide) { Row r; r.hint = true; r.label = "Ctrl+D or drop a folder here"; rows_.push_back(r); }
  head("DEVICES");
  kind({PlaceKind::Root, PlaceKind::Volume});
  head("NETWORK");
  kind({PlaceKind::Network});
  add(Place{PlaceKind::Network, "Connect...", "", ""});
  if (had) for (int k = 0; k < (int)rows_.size() && key_ < 0; ++k) {   // keep the keyboard's place
    const Row& r = rows_[(size_t)k];
    if (r.header == was.header && r.hint == was.hint && r.label == was.label && r.place.path == was.place.path && r.place.id == was.place.id) key_ = k;
  }
  place_rows();
  clamp(); redraw();
}
void Sidebar::place_rows() {               // again whenever the text size changes
  laid_h_ = theme.row_h; int yy = 0;
  for (size_t i = 0; i < rows_.size(); ++i) {
    if (rows_[i].header && i) yy += gap();
    rows_[i].y = yy; rows_[i].h = rows_[i].header ? theme.row_h + 2 : theme.row_h; yy += rows_[i].h;
  }
}
int Sidebar::content_h() const { return rows_.empty() ? 0 : rows_.back().y + rows_.back().h; }
void Sidebar::reveal(int i) {
  if (i < 0 || i >= (int)rows_.size()) return;
  if (rows_[i].y < top_) top_ = rows_[i].y;
  else if (rows_[i].y + rows_[i].h > top_ + h()) top_ = rows_[i].y + rows_[i].h - h();
}
void Sidebar::toggle(int i) {
  const std::string l = rows_[i].label; auto v = collapsed();
  auto it = std::find(v.begin(), v.end(), l);
  if (it != v.end()) v.erase(it); else v.push_back(l);
  std::string s; for (auto& c : v) s += (s.empty() ? "" : ",") + c;
  cfg_set("sidebar.collapsed", s);
  for (auto* b : bars) b->rebuild();
  for (int k = 0; k < (int)rows_.size(); ++k) if (rows_[k].header && rows_[k].label == l) key_ = k;   // rebuild forgot it
}
void Sidebar::set_current(const std::string& p) { if (p != cur_) { cur_ = p; redraw(); } }
void Sidebar::clamp() { top_ = std::max(0, std::min(top_, content_h() - h())); }
int Sidebar::row_at(int yy) const {
  const int at = yy - y() + top_;
  if (yy < y()) return -1;
  for (int i = 0; i < (int)rows_.size(); ++i) if (at >= rows_[i].y && at < rows_[i].y + rows_[i].h) return i;
  return -1;
}

void Sidebar::draw() {
  if (laid_h_ != theme.row_h) place_rows();
  clamp();
  fl_push_clip(x(), y(), w(), h());
  fl_color(theme.panel); fl_rectf(x(), y(), w(), h());
  fl_font(theme.font, theme.size);
  int ch = std::max(5, str_w("0"));
  for (int i = 0; i < (int)rows_.size(); ++i) {
    Row& r = rows_[i]; const int ry = y() - top_ + r.y, rh = r.h;
    if (ry + rh <= y()) continue;
    if (ry >= y() + h()) break;
    if (r.header) {                        // a disclosure arrow, then the heading; the whole row folds the section
      const bool shut = is_collapsed(r.label), hot = i == hover_ || (i == key_ && Fl::focus() == this);
      theme.radius ? fill_box(x() + 2, ry + 1, w() - 4, rh - 2, theme.section) : fill_box(x(), ry, w(), rh, theme.section);
      const int ax = x() + (theme.radius ? 8 : 5), ay = ry + rh / 2, s = std::max(3, theme.size / 4);
      fl_color(hot ? theme.accent : theme.dim);
      if (shut) fl_polygon(ax, ay - s, ax + s, ay, ax, ay + s); else fl_polygon(ax - 1, ay - s / 2, ax + 2 * s - 1, ay - s / 2, ax + s - 1, ay + s / 2 + 1);
      draw_str(cap(r.label), ax + 2 * s + 4, ry, w() - 2 * s - 16, rh, i == drop_ ? theme.good : theme.heading);
      if (theme.lines || !theme.radius) { fl_color(theme.grid); fl_xyline(x(), ry + rh - 1, x() + w() - 1); }
      if (i == key_ && Fl::focus() == this) line_box(x(), ry, w(), rh, theme.accent);
      continue;
    }
    if (r.hint) { draw_str(r.label, x() + 8, ry, w() - 12, rh, theme.faint); continue; }
    const Place& p = r.place; bool cur = !cur_.empty() && target(p) == cur_ && p.mounted;
    if (cur) fill_row(x(), ry, w(), rh, theme.sel_bg);
    else if (i == hover_) fill_row(x(), ry, w(), rh, theme.section);
    int right = x() + w() - 4;
    if (p.mounted && p.can_eject) { const int ew = str_w("EJ"); draw_str("EJ", right - ew, ry, ew + 1, rh, cur ? theme.sel_fg : i == hover_ ? theme.accent : theme.dim); right -= ew + ch; }
    auto sp = spaces().find(p.path);
    if (p.mounted && (p.kind == PlaceKind::Root || p.kind == PlaceKind::Volume) && sp != spaces().end() && sp->second.total) {
      const Space& s = sp->second; std::string f = fmt_size(s.free); int fw = str_w(f);
      draw_str(f, right - fw, ry, fw + 1, rh, cur ? theme.sel_fg : s.free < s.total / 20 ? theme.bad : theme.dim); right -= fw + ch;
      double used = 1.0 - (double)s.free / (double)s.total;
      fl_color(theme.grid); fl_rectf(x() + 8, ry + rh - 2, w() - 12, 1);
      fl_color(used > 0.95 ? theme.bad : theme.accent); fl_rectf(x() + 8, ry + rh - 2, (int)((w() - 12) * used), 1);
    }
    draw_str(r.label, x() + 8, ry, right - x() - 8, rh, !p.mounted ? theme.dim : cur ? theme.sel_fg : theme.text);
    if (i == drop_ || (i == key_ && Fl::focus() == this)) line_box(x(), ry, w(), rh, theme.accent);
  }
  fl_pop_clip();
}

void Sidebar::focus_list() {
  want_focus_ = true; take_focus(); want_focus_ = false;
  if (key_ < 0) for (int i = 0; i < (int)rows_.size() && key_ < 0; ++i) if (!rows_[i].header && !rows_[i].hint) key_ = i;
  redraw();
}
void Sidebar::open(int i, bool new_tab) {
  Place p = rows_[i].place; MainWindow* w = &win_;
  if (p.kind == PlaceKind::Network && p.path.empty() && p.id.empty()) { dlg_connect(win_); return; }
  if (is_remote_uri(p.path)) {             // a bookmark on a server: connect first
    if (new_tab) w->new_tab(home_dir());
    connect_to(*w, p.path); return;
  }
  if (p.mounted) { if (new_tab) w->new_tab(target(p)); else { w->view().go(target(p)); w->view().take_focus(); } return; }
  w->flash("Mounting " + p.label + " ...");
  mount_place(p.id, [ref = weak_ref(w), new_tab](std::string path, std::string err) {
    MainWindow* w = ref(); if (!w) return;
    if (!err.empty()) { w->flash("Mount: " + err, true); return; }
    w->flash("Mounted"); new_tab ? w->new_tab(path) : w->view().go(path);
  });
}
void Sidebar::eject(int i) {
  Place p = rows_[i].place; win_.flash((p.can_eject ? "Ejecting " : "Unmounting ") + p.label + " ...");
  // Folders open on the volume would keep it busy, so move them home first.
  for (auto* w : MainWindow::all()) for (FileView* v : {&w->view(), w->other_view()})
    if (v && (v->path() == p.path || v->path().rfind(p.path + "/", 0) == 0)) v->go(home_dir());
  unmount_place(p.id, p.can_eject, [ref = weak_ref(&win_), l = p.label](std::string err) {
    if (auto* w = ref()) w->flash(err.empty() ? l + " can be removed safely" : "Eject: " + err, !err.empty());
  });
}
bool Sidebar::on_eject(int i) const {
  return i >= 0 && !rows_[i].header && rows_[i].place.mounted && rows_[i].place.can_eject && Fl::event_x() > x() + w() - 4 - 3 * std::max(5, theme.size * 6 / 10);
}

void Sidebar::header_menu(int i) {
  const bool marks = rows_[i].label == "BOOKMARKS", shut = is_collapsed(rows_[i].label);
  const std::string here = win_.view().path(); const bool can = marks && !here.empty() && here[0] == '/';
  Fl_Menu_Item m[3] = {};
  m[0].text = shut ? "Expand" : "Collapse"; m[1].text = "Bookmark this folder"; if (!can) m[1].flags = FL_MENU_INACTIVE;
  for (int k = 0; k < (marks ? 2 : 1); ++k) { m[k].labelfont_ = theme.font; m[k].labelsize_ = theme.size; m[k].labelcolor_ = theme.menu_fg; }
  if (!marks) m[1] = Fl_Menu_Item{};
  auto ref = weak_ref(this); auto wref = weak_ref(&win_); const std::string label = rows_[i].label;
  const Fl_Menu_Item* r = m->popup(Fl::event_x(), Fl::event_y(), nullptr, nullptr, menu_look());
  Sidebar* self = ref(); MainWindow* w = wref();
  if (!r || !self || !w) return;
  if (r == m + 1) { run_action(*w, "bookmark"); return; }
  for (int k = 0; k < (int)self->rows_.size(); ++k) if (self->rows_[k].header && self->rows_[k].label == label) { self->toggle(k); break; }
}
void Sidebar::menu(int i) {
  if (i < 0 || rows_[i].hint) return;
  if (rows_[i].header) { header_menu(i); return; }
  Place p = rows_[i].place; bool trash = p.kind == PlaceKind::Trash, vol = is_volume(p) && !p.id.empty(), real = p.mounted && !p.path.empty() && p.path[0] == '/';
  enum { Open = 1, Tab, Win, Mount, Unmount, Remove, Empty, Props };
  std::vector<Fl_Menu_Item> m;
  auto add = [&](const char* l, int id, bool on = true, bool line = false) {
    Fl_Menu_Item it{}; it.text = l; it.user_data_ = reinterpret_cast<void*>((intptr_t)id); it.flags = (on ? 0 : FL_MENU_INACTIVE) | (line ? FL_MENU_DIVIDER : 0);
    it.labelfont_ = theme.font; it.labelsize_ = theme.size; it.labelcolor_ = theme.menu_fg; m.push_back(it);
  };
  add("Open", Open); add("Open in new tab", Tab); add("Open in new window", Win, p.mounted, true);
  if (vol) p.mounted ? add(p.can_eject ? "Eject" : "Unmount", Unmount) : add("Mount", Mount);
  if (p.kind == PlaceKind::Bookmark) add("Remove bookmark", Remove);
  if (trash) add("Empty trash...", Empty);
  add("Properties", Props, real && !trash);
  m.push_back(Fl_Menu_Item{});
  auto ref = weak_ref(this); auto wref = weak_ref(&win_);
  const Fl_Menu_Item* r = m.data()->popup(Fl::event_x(), Fl::event_y(), nullptr, nullptr, menu_look());
  Sidebar* self = ref(); MainWindow* w = wref();
  if (!r || !self || !w) return;
  int j = -1;                              // rows may have been rebuilt while the menu was open
  for (int k = 0; k < (int)self->rows_.size(); ++k) { auto& q = self->rows_[k]; if (!q.header && q.place.kind == p.kind && q.place.path == p.path && q.place.id == p.id) { j = k; break; } }
  if (j < 0) return;
  switch ((int)(intptr_t)r->user_data_) {
    case Open: self->open(j, false); break;
    case Tab: self->open(j, true); break;
    case Win: MainWindow::open(target(p)); break;
    case Mount: self->open(j, false); break;
    case Unmount: self->eject(j); break;
    case Remove: remove_bookmark(p.path); break;
    case Empty: run_action(*w, "empty_trash"); break;
    case Props: dlg_properties({p.path}); break;
  }
}

void Sidebar::drop(int i, const std::string& text) {
  auto paths = uris_to_paths(text);
  if (paths.empty()) return;
  if (rows_[i].header || rows_[i].hint) {  // the BOOKMARKS heading or its hint: add folders
    bg([paths] { for (auto& p : paths) { struct stat st; if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) post([p] { add_bookmark(p); }); } });
    return;
  }
  const Place p = rows_[i].place;
  if (p.kind == PlaceKind::Trash) { op_trash(paths); return; }
  if (!p.mounted || p.path.empty() || p.path[0] != '/') return;
  if (Fl::event_ctrl()) { drop_uris(text, p.path, false); return; }
  if (Fl::event_shift()) { drop_uris(text, p.path, true); return; }
  if (!own_drag(text)) { drop_uris(text, p.path, false); return; }
  // Like Nautilus: move within one filesystem, copy between filesystems. stat may block, so not here.
  bg([text, src = paths[0], dst = p.path] {
    struct stat a, b; bool same = lstat(src.c_str(), &a) == 0 && stat(dst.c_str(), &b) == 0 && a.st_dev == b.st_dev;
    post([=] { drop_uris(text, dst, same); });
  });
}

int Sidebar::handle(int e) {
  if (laid_h_ != theme.row_h) place_rows();
  switch (e) {
    case FL_ENTER: case FL_MOVE: { int i = row_at(Fl::event_y()); if (i != hover_) { hover_ = i; redraw(); } return 1; }
    case FL_LEAVE: hover_ = -1; redraw(); return 1;
    case FL_FOCUS: if (!want_focus_) return 0; redraw(); return 1;
    case FL_UNFOCUS: redraw(); return 1;
    case FL_MOUSEWHEEL: if (!Fl::event_dy()) return 0; top_ += Fl::event_dy() * theme.row_h * 2; clamp(); redraw(); return 1;
    case FL_PUSH: {
      int i = row_at(Fl::event_y());
      if (i < 0 || rows_[i].hint) return 1;
      if (Fl::event_button() == FL_RIGHT_MOUSE) menu(i);
      else if (rows_[i].header) { if (Fl::event_button() == FL_LEFT_MOUSE) toggle(i); }
      else if (Fl::event_button() == FL_MIDDLE_MOUSE) open(i, true);
      else if (on_eject(i)) eject(i);
      else open(i, Fl::event_ctrl() != 0);
      return 1;
    }
    case FL_KEYBOARD: {
      int k = Fl::event_key(), d = k == FL_Down ? 1 : k == FL_Up ? -1 : 0;
      if (d) {
        for (int i = key_ + d; i >= 0 && i < (int)rows_.size(); i += d) if (!rows_[i].hint) { key_ = i; break; }
        reveal(key_); redraw(); return 1;
      }
      if (key_ < 0 || key_ >= (int)rows_.size()) return 0;
      if (rows_[key_].header) {
        const bool shut = is_collapsed(rows_[key_].label);
        if (k == FL_Enter || k == FL_KP_Enter || k == ' ' || (k == FL_Left && !shut) || (k == FL_Right && shut)) { toggle(key_); reveal(key_); redraw(); return 1; }
        if (k == FL_Menu) { menu(key_); return 1; }
        if (k == FL_Escape) { win_.view().take_focus(); return 1; }
        return 0;
      }
      if (k == FL_Enter || k == FL_KP_Enter) { open(key_, Fl::event_ctrl() != 0); return 1; }
      if (k == FL_Menu) { menu(key_); return 1; }
      if (k == FL_Delete) { if (rows_[key_].place.kind == PlaceKind::Bookmark) remove_bookmark(rows_[key_].place.path); return 1; }
      if (k == FL_Escape) { win_.view().take_focus(); return 1; }
      return 0;
    }
    case FL_DND_ENTER: case FL_DND_DRAG: {
      int i = row_at(Fl::event_y());
      bool ok = i >= 0 && (rows_[i].header || rows_[i].hint ? rows_[i].label == "BOOKMARKS" || rows_[i].hint : rows_[i].place.mounted && (rows_[i].place.kind == PlaceKind::Trash || (!rows_[i].place.path.empty() && rows_[i].place.path[0] == '/')));
      int n = ok ? i : -1; if (n != drop_) { drop_ = n; redraw(); }
      return 1;                            // keep receiving drag events over invalid rows too
    }
    case FL_DND_LEAVE: drop_ = -1; redraw(); return 1;
    case FL_DND_RELEASE: return drop_ >= 0;
    case FL_PASTE: {
      int i = drop_; drop_ = -1; redraw();
      if (i >= 0 && i < (int)rows_.size() && Fl::event_text()) drop(i, std::string(Fl::event_text(), (size_t)Fl::event_length()));
      return 1;
    }
  }
  return Fl_Widget::handle(e);
}
}  // namespace tk::ui

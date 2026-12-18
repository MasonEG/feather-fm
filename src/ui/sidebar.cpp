#include "sidebar.h"
#include <FL/Fl_Menu_Item.H>
#include <FL/fl_draw.H>
#include <algorithm>
#include <deque>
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
bool is_collapsed(const std::string& id) { for (auto& c : collapsed()) if (c == id || upper(id) == c) return true; return false; }
// What one entry of Places or a divider of folders looks like in the list.
Place entry(const std::string& item, const std::vector<Place>& all) {
  if (item == "recent:") return Place{PlaceKind::Xdg, "Recent", "recent:", ""};
  if (item == "trash:") { for (auto& p : all) if (p.kind == PlaceKind::Trash) return p; return Place{PlaceKind::Trash, "Trash", "trash:", ""}; }
  if (item == home_dir()) return Place{PlaceKind::Home, "Home", item, ""};
  for (auto& p : all) if ((p.kind == PlaceKind::Xdg || p.kind == PlaceKind::Home) && p.path == item) return p;
  std::string l = is_remote_uri(item) ? item : item == "/" ? "/" : basename_of(item);
  if (is_remote_uri(item)) { std::string t = item; while (t.size() > 1 && t.back() == '/') t.pop_back(); size_t s = t.rfind('/'); if (s != std::string::npos && s + 1 < t.size()) l = t.substr(s + 1); }
  return Place{PlaceKind::Bookmark, to_utf8_display(l), item, ""};
}
const Divider* find_div(const std::vector<Divider>& v, const std::string& id) { for (auto& d : v) if (d.id == id) return &d; return nullptr; }
int gap() { return theme.row_h / 2; }      // space above each section but the first
}

Sidebar::Sidebar(MainWindow& win, int x, int y, int w, int h) : Fl_Widget(x, y, w, h), win_(win) {
  static bool once = (dividers_on_change([] { for (auto* b : bars) b->rebuild(); }), true); (void)once;
  bars.push_back(this); rebuild();
}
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
  bool hide = false; std::string div;
  auto add = [&](const Place& p) { if (hide) return; Row r; r.label = p.label; r.place = p; r.div = div; rows_.push_back(r); };
  auto kind = [&](std::initializer_list<PlaceKind> ks) {
    for (auto& p : all) if (std::find(ks.begin(), ks.end(), p.kind) != ks.end()) add(p);
  };
  for (const Divider& d : dividers()) {
    div = d.id;
    Row h; h.header = true; h.label = d.name; h.div = d.id; rows_.push_back(h); hide = is_collapsed(d.id);
    if (d.kind == DivKind::Devices) kind({PlaceKind::Root, PlaceKind::Volume});
    else if (d.kind == DivKind::Network) { kind({PlaceKind::Network}); add(Place{PlaceKind::Network, "Connect...", "", ""}); }
    else {
      for (auto& i : d.items) add(entry(i, all));
      if (d.items.empty() && !hide) { Row r; r.hint = true; r.div = d.id; r.label = d.id == "bookmarks" ? "Ctrl+D or drop a folder here" : "Drop a folder here"; rows_.push_back(r); }
    }
  }
  if (had) for (int k = 0; k < (int)rows_.size() && key_ < 0; ++k) {   // keep the keyboard's place
    const Row& r = rows_[(size_t)k];
    if (r.header == was.header && r.hint == was.hint && r.div == was.div && r.label == was.label && r.place.path == was.place.path && r.place.id == was.place.id) key_ = k;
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
  const std::string l = rows_[i].div; auto v = collapsed();
  v.erase(std::remove_if(v.begin(), v.end(), [&](const std::string& c) { return c == upper(l); }), v.end());   // the old way of naming it
  auto it = std::find(v.begin(), v.end(), l);
  if (it != v.end()) v.erase(it); else v.push_back(l);
  std::string s; for (auto& c : v) s += (s.empty() ? "" : ",") + c;
  cfg_set("sidebar.collapsed", s);
  for (auto* b : bars) b->rebuild();
  for (int k = 0; k < (int)rows_.size(); ++k) if (rows_[k].header && rows_[k].div == l) key_ = k;   // rebuild forgot it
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
      const bool shut = is_collapsed(r.div), hot = i == hover_ || (i == key_ && Fl::focus() == this);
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

namespace {
struct Items {                             // a popup menu built as it goes, submenus included
  std::vector<Fl_Menu_Item> m; std::deque<std::string> texts;
  void add(const std::string& l, int id, bool on = true, bool line = false, int flags = 0) {
    texts.push_back(l); Fl_Menu_Item it{}; it.text = texts.back().c_str(); it.user_data_ = reinterpret_cast<void*>((intptr_t)id);
    it.flags = flags | (on ? 0 : FL_MENU_INACTIVE) | (line ? FL_MENU_DIVIDER : 0);
    it.labelfont_ = theme.font; it.labelsize_ = theme.size; it.labelcolor_ = theme.menu_fg; m.push_back(it);
  }
  void line() { if (!m.empty()) m.back().flags |= FL_MENU_DIVIDER; }
  void end() { m.push_back(Fl_Menu_Item{}); }
  int run() { end(); const Fl_Menu_Item* r = m.data()->popup(Fl::event_x(), Fl::event_y(), nullptr, nullptr, menu_look()); return r ? (int)(intptr_t)r->user_data_ : 0; }
};
enum { Open = 1, Tab, Win, Mount, Unmount, Remove, Empty, Props, Fold, AddHere, Rename, Delete, NewDiv, EditDivs, AddTo = 100 };
void rename_divider(MainWindow& w, const std::string& id) {
  auto v = dividers(); Divider* d = nullptr; for (auto& x : v) if (x.id == id) d = &x;
  if (!d || d->kind == DivKind::Devices || d->kind == DivKind::Network) return;
  std::string n = d->name;
  if (!dlg_text("Rename divider", "Name:", n)) return;
  while (!n.empty() && (n.back() == ' ' || n.back() == '\n')) n.pop_back();
  while (!n.empty() && n[0] == ' ') n.erase(0, 1);
  if (n.empty() || n.find('\n') != std::string::npos) return;
  v = dividers(); for (auto& x : v) if (x.id == id) { x.name = n; dividers_store(v); w.flash("Renamed to " + n); }
}
void delete_divider(MainWindow& w, const std::string& id) {
  auto v = dividers(); auto it = std::find_if(v.begin(), v.end(), [&](const Divider& x) { return x.id == id; });
  if (it == v.end() || it->fixed()) return;
  const std::string name = it->name;
  if (!it->items.empty() && !dlg_confirm("Delete divider", "Delete the divider \"" + name + "\" and its list of " + count_of(it->items.size(), "folder") + "?\nThe folders themselves are not touched.", "Delete", true)) return;
  v = dividers(); it = std::find_if(v.begin(), v.end(), [&](const Divider& x) { return x.id == id; });
  if (it == v.end()) return;
  cfg_set("divider." + id + ".items", ""); cfg_set("divider." + id + ".name", "");
  v.erase(it); dividers_store(v); w.flash("Deleted the divider " + name);
}
void new_divider(MainWindow& w) {
  std::string n = "New divider";
  if (!dlg_text("New divider", "Name:", n)) return;
  while (!n.empty() && n.back() == ' ') n.pop_back();
  while (!n.empty() && n[0] == ' ') n.erase(0, 1);
  if (n.empty() || n.find('\n') != std::string::npos) return;
  divider_new(n); w.flash("Made " + n + "; add folders with right-click > Add to");
}
}

void Sidebar::blank_menu() {
  Items m; m.add("New divider...", NewDiv); m.add("Edit dividers...", EditDivs);
  auto wref = weak_ref(&win_);
  int r = m.run(); MainWindow* w = wref(); if (!w) return;
  if (r == NewDiv) new_divider(*w); else if (r == EditDivs) dlg_dividers();
}
void Sidebar::header_menu(int i) {
  const std::string id = rows_[i].div; auto all = dividers(); const Divider* d = find_div(all, id);
  if (!d) return;
  const bool shut = is_collapsed(id), named = d->kind != DivKind::Devices && d->kind != DivKind::Network;
  const std::string here = win_.view().path(); const bool can = d->holds() && win_.view().source() == FileView::Source::Folder && !here.empty();
  Items m;
  m.add(shut ? "Expand" : "Collapse", Fold, true, true);
  if (d->holds()) m.add("Add this folder", AddHere, can);
  if (named) m.add("Rename...", Rename);
  if (!d->fixed()) m.add("Delete divider", Delete);
  m.line(); m.add("New divider...", NewDiv); m.add("Edit dividers...", EditDivs);
  auto ref = weak_ref(this); auto wref = weak_ref(&win_);
  int r = m.run();
  Sidebar* self = ref(); MainWindow* w = wref();
  if (!r || !self || !w) return;
  switch (r) {
    case Fold: for (int k = 0; k < (int)self->rows_.size(); ++k) if (self->rows_[k].header && self->rows_[k].div == id) { self->toggle(k); break; } break;
    case AddHere: w->flash(divider_add(id, w->view().path())); break;
    case Rename: rename_divider(*w, id); break;
    case Delete: delete_divider(*w, id); break;
    case NewDiv: new_divider(*w); break;
    case EditDivs: dlg_dividers(); break;
  }
}
void Sidebar::menu(int i) {
  if (i < 0) { blank_menu(); return; }
  if (rows_[i].header || rows_[i].hint) {
    for (int k = i; k >= 0; --k) if (rows_[k].header) { header_menu(k); return; }
    return;
  }
  Place p = rows_[i].place; const std::string div = rows_[i].div;
  bool trash = p.kind == PlaceKind::Trash, vol = is_volume(p) && !p.id.empty(), real = p.mounted && !p.path.empty() && p.path[0] == '/';
  auto all = dividers(); const Divider* here = find_div(all, div);
  Items m;
  m.add("Open", Open); m.add("Open in new tab", Tab); m.add("Open in new window", Win, p.mounted, true);
  if (vol) p.mounted ? m.add(p.can_eject ? "Eject" : "Unmount", Unmount) : m.add("Mount", Mount);
  const std::string item = trash ? "trash:" : p.path;
  std::vector<std::string> targets;
  if (!item.empty() && (real || trash || item == "recent:" || is_remote_uri(item))) {
    m.add("Add to", 0, true, false, FL_SUBMENU);
    for (auto& d : all) if (d.holds() && d.id != div) { targets.push_back(d.id); m.add(d.name, AddTo + (int)targets.size() - 1); }
    if (targets.empty()) m.add("(no other dividers)", 0, false);
    m.end();
  }
  if (here && here->holds()) m.add("Remove from " + here->name, Remove);
  if (trash) m.add("Empty trash...", Empty);
  m.add("Properties", Props, real && !trash);
  m.line(); m.add("Edit dividers...", EditDivs);
  auto ref = weak_ref(this); auto wref = weak_ref(&win_);
  int r = m.run();
  Sidebar* self = ref(); MainWindow* w = wref();
  if (!r || !self || !w) return;
  if (r >= AddTo) { size_t t = (size_t)(r - AddTo); if (t < targets.size()) w->flash(divider_add(targets[t], item)); return; }
  if (r == Remove) { divider_remove(div, item); return; }
  if (r == EditDivs) { dlg_dividers(); return; }
  int j = -1;                              // rows may have been rebuilt while the menu was open
  for (int k = 0; k < (int)self->rows_.size(); ++k) { auto& q = self->rows_[k]; if (!q.header && q.place.kind == p.kind && q.place.path == p.path && q.place.id == p.id) { j = k; break; } }
  if (j < 0) return;
  switch (r) {
    case Open: self->open(j, false); break;
    case Tab: self->open(j, true); break;
    case Win: MainWindow::open(target(p)); break;
    case Mount: self->open(j, false); break;
    case Unmount: self->eject(j); break;
    case Empty: run_action(*w, "empty_trash"); break;
    case Props: dlg_properties({p.path}); break;
  }
}

void Sidebar::drop(int i, const std::string& text) {
  auto paths = uris_to_paths(text);
  if (paths.empty()) return;
  if (rows_[i].header || rows_[i].hint) {  // a divider that holds folders: add them
    bg([paths, id = rows_[i].div, ref = weak_ref(&win_)] {
      std::vector<std::string> dirs; for (auto& p : paths) { struct stat st; if (stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) dirs.push_back(p); }
      post([dirs, id, ref] { std::string last; for (auto& d : dirs) last = divider_add(id, d); if (auto* w = ref(); w && !last.empty()) w->flash(dirs.size() == 1 ? last : "Added " + count_of(dirs.size(), "folder")); });
    });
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
      if (Fl::event_button() == FL_RIGHT_MOUSE) { menu(i); return 1; }
      if (i < 0 || rows_[i].hint) return 1;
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
        const bool shut = is_collapsed(rows_[key_].div);
        if (k == FL_Enter || k == FL_KP_Enter || k == ' ' || (k == FL_Left && !shut) || (k == FL_Right && shut)) { toggle(key_); reveal(key_); redraw(); return 1; }
        if (k == FL_Menu) { menu(key_); return 1; }
        if (k == FL_Escape) { win_.view().take_focus(); return 1; }
        return 0;
      }
      if (k == FL_Enter || k == FL_KP_Enter) { open(key_, Fl::event_ctrl() != 0); return 1; }
      if (k == FL_Menu) { menu(key_); return 1; }
      if (k == FL_Delete) {                // out of its divider; the folder itself stays
        auto all = dividers(); const Divider* d = find_div(all, rows_[key_].div); const Place& p = rows_[key_].place;
        if (d && d->holds()) divider_remove(d->id, p.kind == PlaceKind::Trash ? "trash:" : p.path);
        return 1;
      }
      if (k == FL_Escape) { win_.view().take_focus(); return 1; }
      return 0;
    }
    case FL_DND_ENTER: case FL_DND_DRAG: {
      int i = row_at(Fl::event_y());
      auto holds = [&](const std::string& id) { auto all = dividers(); const Divider* d = find_div(all, id); return d && d->holds(); };
      bool ok = i >= 0 && (rows_[i].header || rows_[i].hint ? holds(rows_[i].div) : rows_[i].place.mounted && (rows_[i].place.kind == PlaceKind::Trash || (!rows_[i].place.path.empty() && rows_[i].place.path[0] == '/')));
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

#include "commandbar.h"
#include "sidebar.h"
#include <glib.h>
#include <FL/Fl_Menu_Item.H>
#include <FL/fl_draw.H>
#include <algorithm>
#include <malloc.h>
#include <FL/platform.H>

namespace tk::ui {
namespace {
std::vector<MainWindow*>& windows() { static auto* v = new std::vector<MainWindow*>; return *v; }
MainWindow* last_active = nullptr;
int bar_h() { return theme.row_h + 6; }
void trim(void*) { malloc_trim(0); }
constexpr int kGap = 3;                    // draggable dividers
constexpr int kMark = 2;                   // line above each pane in split view; amber on the active one
bool folder_like(const FileView& v) { return v.source() == FileView::Source::Folder; }
}

struct Tab { FileView* v; std::string filter, filter_path; };

class TabStrip;
struct Pane { std::vector<Tab> tabs; int cur = 0; TabStrip* strip = nullptr; FileView* view() const { return tabs[(size_t)cur].v; } };

class StatusLine : public Fl_Widget {
public:
  StatusLine(MainWindow& w, int x, int y, int W, int h) : Fl_Widget(x, y, W, h), w_(w) {}
private:
  void draw() override; int handle(int) override;
  MainWindow& w_; int ops_x_ = 1 << 30, ops_end_ = 0;
};

// Holds every widget of a window. Its own class so the completion popup is always painted last.
class Root : public Fl_Group {
public:
  Root(MainWindow::Impl& d, int w, int h) : Fl_Group(0, 0, w, h), d_(d) { box(FL_NO_BOX); end(); }
  void resize(int x, int y, int w, int h) override;
private:
  void draw() override; int handle(int) override;
  int hit(int mx, int my) const;
  MainWindow::Impl& d_; int drag_ = 0;
};

struct MainWindow::Impl {
  MainWindow* w; Root* root = nullptr; CommandBar* bar = nullptr; Sidebar* side = nullptr; PreviewPane* prev = nullptr; StatusLine* status = nullptr;
  std::vector<std::unique_ptr<Pane>> panes; int focus = 0;
  std::vector<std::string> closed;
  double split = 0.5; int side_w = 0, prev_w = 0, laid_size = 0;
  std::string msg; bool msg_err = false, closing = false, pending = false;
  Space space; std::string space_path, shown;
  explicit Impl(MainWindow* win) : w(win) {}

  Pane& pane() { return *panes[(size_t)focus]; }
  FileView* add_view(Pane& p, const std::string& path, size_t at);
  void drop_view(FileView* v);
  void add_pane(const std::string& path);
  void remove_pane(size_t i);
  void activate(Pane& p, int i);
  void close_tab(Pane& p, int i);
  void layout();
  void relayout() { layout(); root->redraw(); schedule(); }
  void schedule() { if (!pending) { pending = true; Fl::add_timeout(0.015, do_refresh, this); } }
  void refresh();
  void ask_space(const std::string& path);
  void show_side(bool on), show_prev(bool on);
  void save_layout();
  static void clear_msg(void* v) { auto* d = static_cast<Impl*>(v); d->msg.clear(); d->status->redraw(); }
  static void do_refresh(void* v) { static_cast<Impl*>(v)->refresh(); }
  static void do_preview(void* v);
  static void do_layout(void* v) { static_cast<Impl*>(v)->relayout(); }
};
using Impl = MainWindow::Impl;

// ---------- tabs ----------
class TabStrip : public Fl_Widget {
public:
  TabStrip(Impl& d, Pane& p) : Fl_Widget(0, 0, 10, 10), d_(d), p_(p) {}
private:
  int cell() const { return std::max(40, std::min(w() / std::max<int>(1, (int)p_.tabs.size()), 28 * theme.size * 6 / 10)); }
  int at(int mx) const { int i = (mx - x()) / cell(); return mx >= x() && i < (int)p_.tabs.size() ? i : -1; }
  bool on_x(int i) const { return Fl::event_x() > x() + (i + 1) * cell() - 22; }
  void draw() override {
    fl_push_clip(x(), y(), w(), h());
    fl_color(theme.panel); fl_rectf(x(), y(), w(), h());
    fl_font(theme.font, theme.size);
    int c = cell();
    for (int i = 0; i < (int)p_.tabs.size(); ++i) {
      int tx = x() + i * c; bool on = i == p_.cur;
      fill_box(tx, y(), c - 1, h(), on ? theme.bg : theme.header_bg); if (theme.radius && on) fill_box(tx, y() + h() / 2, c - 1, h() - h() / 2, theme.bg, 0);
      if (on && !theme.radius) fill_box(tx, y(), c - 1, 2, theme.accent, 0);
      if (i == drop_) line_box(tx, y(), c - 1, h(), theme.accent);
      draw_str(p_.tabs[(size_t)i].v->title(), tx + 5, y() + 1, c - 28, h() - 1, on ? theme.text : theme.dim);
      draw_str("x", tx + c - 20, y(), 12, h() - 2, theme.dim, Al::Center);   // clear of the corner
    }
    fl_pop_clip();
  }
  int handle(int e) override {
    int i = at(Fl::event_x());
    switch (e) {
      case FL_ENTER: return 1;
      case FL_PUSH:
        drag_ = -1;
        if (i < 0) { if (Fl::event_clicks()) d_.w->new_tab(p_.view()->path()); return 1; }
        if (Fl::event_button() == FL_MIDDLE_MOUSE || (Fl::event_button() == FL_LEFT_MOUSE && on_x(i))) d_.close_tab(p_, i);
        else if (Fl::event_button() == FL_RIGHT_MOUSE) { d_.activate(p_, i); menu(); }
        else { d_.activate(p_, i); drag_ = i; }
        return 1;
      case FL_DRAG:
        if (drag_ < 0) return 1;
        if (torn_off() != tearing_) { tearing_ = !tearing_; if (window()) window()->cursor(tearing_ ? FL_CURSOR_MOVE : FL_CURSOR_DEFAULT); }
        if (!tearing_ && i >= 0 && i != drag_) { std::swap(p_.tabs[(size_t)i], p_.tabs[(size_t)drag_]); p_.cur = drag_ = i; redraw(); }
        return 1;
      case FL_RELEASE: {
        const int t = drag_; const bool off = tearing_; drag_ = -1; tearing_ = false;
        if (off) { if (window()) window()->cursor(FL_CURSOR_DEFAULT); tear_off(t); }
        return 1;
      }
      case FL_MOUSEWHEEL: if (Fl::event_dy()) { int n = (int)p_.tabs.size(); d_.activate(p_, (p_.cur + (Fl::event_dy() > 0 ? 1 : n - 1)) % n); } return 1;
      case FL_DND_ENTER: case FL_DND_DRAG: { int t = i >= 0 && folder_like(*p_.tabs[(size_t)i].v) ? i : -1; if (t != drop_) { drop_ = t; redraw(); } return 1; }
      case FL_DND_LEAVE: drop_ = -1; redraw(); return 1;
      case FL_DND_RELEASE: return drop_ >= 0;
      case FL_PASTE: {
        int t = drop_; drop_ = -1; redraw();
        if (t >= 0 && t < (int)p_.tabs.size() && Fl::event_text()) drop_uris(std::string(Fl::event_text(), (size_t)Fl::event_length()), p_.tabs[(size_t)t].v->path(), Fl::event_shift() != 0);
        return 1;
      }
    }
    return Fl_Widget::handle(e);
  }
  void menu() {
    Fl_Menu_Item m[5] = {};
    const char* l[] = {"New tab", "Close tab", "Close other tabs", "Reopen closed tab"}; const char* id[] = {"new_tab", "close_tab", "close_other_tabs", "reopen_tab"};
    for (int i = 0; i < 4; ++i) { m[i].text = l[i]; m[i].labelfont_ = theme.font; m[i].labelsize_ = theme.size; m[i].labelcolor_ = theme.menu_fg; }
    auto ref = weak_ref(d_.w);
    const Fl_Menu_Item* r = m->popup(Fl::event_x(), Fl::event_y(), nullptr, nullptr, menu_look());
    if (MainWindow* w = ref(); r && w) run_action(*w, id[r - m]);
  }
  // A tab dragged well away from the strip becomes a window of its own.
  bool torn_off() const {
    if ((size_t)drag_ >= p_.tabs.size() || p_.tabs.size() < 2 || p_.tabs[(size_t)drag_].v->source() == FileView::Source::Search) return false;   // results cannot move
    const int my = Fl::event_y(), m = 3 * h(); return my < y() - m || my > y() + h() + m || Fl::event_x() < x() - m || Fl::event_x() > x() + w() + m; }
  void tear_off(int i) {
    if (i < 0 || i >= (int)p_.tabs.size() || p_.tabs.size() < 2) return;
    FileView* v = p_.tabs[(size_t)i].v;
    const std::string path = v->path(); const auto sel = v->selected_paths(); const ViewMode mode = v->mode();
    const size_t before = d_.closed.size();
    d_.close_tab(p_, i);
    if (d_.closed.size() > before || (before == 20 && d_.closed.back() == path)) d_.closed.pop_back();   // moved, not closed
    MainWindow* n = MainWindow::open(path, sel);
    n->view().set_mode(mode);
  }
  Impl& d_; Pane& p_; int drag_ = -1, drop_ = -1; bool tearing_ = false;
};

// ---------- status line ----------
void StatusLine::draw() {
  Impl& d = *w_.d;
  fl_push_clip(x(), y(), w(), h());
  fl_color(theme.header_bg); fl_rectf(x(), y(), w(), h());
  fl_color(theme.grid); fl_xyline(x(), y(), x() + w() - 1);
  fl_font(theme.font, theme.size);
  int c = std::max(5, str_w("0")), right = x() + w() - c;
  ops_x_ = 1 << 30; ops_end_ = 0;
  if (d.space.total) {
    std::string s = cap("FREE ") + fmt_size(d.space.free); int sw = str_w(s);
    draw_str(s, right - sw, y(), sw + 1, h(), d.space.free < d.space.total / 20 ? theme.bad : theme.dim); right -= sw + 2 * c;
  }
  if (std::string o = ops_summary(); !o.empty()) {
    int ow = str_w(o); ops_end_ = right; ops_x_ = right - ow;
    draw_str(o, ops_x_, y(), ow + 1, h(), theme.good); right -= ow + 2 * c;
  }
  int avail = right - x() - c;
  if (!d.msg.empty()) draw_str(d.msg, x() + c, y(), avail, h(), d.msg_err ? theme.bad : theme.heading);
  else {
    auto s = w_.view().stats(); std::string t;
    if (!s.error.empty()) draw_str(s.error, x() + c, y(), avail, h(), theme.bad);
    else {
      t = count_of(s.total, "item") + "  " + fmt_size(s.bytes);
      if (s.selected) t += "  |  " + count_of(s.selected, "item").substr(0, count_of(s.selected, "item").find(' ')) + " selected  " + fmt_size(s.selected_bytes);
      if (mw_filtered(w_)) t += "  |  filter: " + d.pane().tabs[(size_t)d.pane().cur].filter + " (Esc clears)";
      if (s.loading) t += "  |  loading...";
      draw_str(t, x() + c, y(), avail, h(), s.selected ? theme.text : theme.dim);
    }
  }
  fl_pop_clip();
}
int StatusLine::handle(int e) {
  if (e == FL_ENTER) return 1;
  if (e == FL_PUSH) { if (Fl::event_x() >= ops_x_ && Fl::event_x() <= ops_end_) dlg_operations(); return 1; }
  return Fl_Widget::handle(e);
}

// ---------- root: layout, dividers ----------
void Root::resize(int x, int y, int w, int h) { Fl_Widget::resize(x, y, w, h); d_.layout(); }
void Root::draw() {
  if (damage() & ~FL_DAMAGE_CHILD) { fl_color(theme.grid); fl_rectf(x(), y(), w(), h()); }
  if (d_.panes.size() > 1) { FileView* v = d_.pane().view(); fl_color(theme.accent); fl_rectf(v->x(), bar_h(), v->w(), kMark); }
  Fl_Group::draw();
  if (ListBox* p = d_.bar ? d_.bar->popup() : nullptr) draw_child(*p);
  if (d_.laid_size != theme.size) { Fl::remove_timeout(Impl::do_layout, &d_); Fl::add_timeout(0, Impl::do_layout, &d_); }
}
int Root::hit(int mx, int my) const {
  if (my < bar_h() || my >= h() - bar_h()) return 0;
  auto near = [&](int edge) { return mx >= edge && mx < edge + kGap; };
  if (d_.side && near(d_.side->x() + d_.side->w())) return 1;
  if (d_.prev && near(d_.prev->x() - kGap)) return 2;
  if (d_.panes.size() > 1 && near(d_.panes[1]->view()->x() - kGap)) return 3;
  return 0;
}
int Root::handle(int e) {
  int mx = Fl::event_x();
  if (e == FL_MOVE || e == FL_ENTER) {
    int z = hit(mx, Fl::event_y());
    if (window()) window()->cursor(z ? FL_CURSOR_WE : FL_CURSOR_DEFAULT);
    if (z) return 1;
  }
  if (e == FL_PUSH && (drag_ = hit(mx, Fl::event_y()))) return 1;
  if (e == FL_DRAG && drag_) {
    if (drag_ == 1) d_.side_w = mx;
    else if (drag_ == 2) d_.prev_w = w() - mx;
    else { int l = d_.panes[0]->view()->x(), r = d_.panes[1]->view()->x() + d_.panes[1]->view()->w(); d_.split = std::clamp((double)(mx - l) / std::max(1, r - l), 0.15, 0.85); }
    d_.layout(); redraw(); return 1;
  }
  if (e == FL_RELEASE && drag_) { drag_ = 0; d_.save_layout(); return 1; }
  return Fl_Group::handle(e);
}

// resize() is private in some of the panes; the base class call is still virtual.
static void place(Fl_Widget* w, int x, int y, int W, int H) { w->resize(x, y, W, H); }
void Impl::layout() {
  if (!bar || !status || panes.empty()) return;
  laid_size = theme.size;
  int W = root->w(), H = root->h(), bh = bar_h(), sh = theme.row_h + 2, y = bh, h = std::max(1, H - bh - sh), x = 0, r = W;
  place(bar, 0, 0, W, bh); place(status, 0, H - sh, W, sh);
  if (side) { side_w = std::clamp(side_w, 80, std::max(80, W / 2)); place(side, 0, y, side_w, h); x = side_w + kGap; }
  if (prev) { prev_w = std::clamp(prev_w, 120, std::max(120, W / 2)); place(prev, W - prev_w, y, prev_w, h); r = W - prev_w - kGap; }
  int total = std::max(40, r - x), first = panes.size() > 1 ? (int)((total - kGap) * split) : total;
  for (size_t i = 0; i < panes.size(); ++i) {
    Pane& p = *panes[i]; int px = i ? x + first + kGap : x, pw = i ? total - first - kGap : first, top = panes.size() > 1 ? kMark : 0, py = y + top, ph = h - top;
    if (p.tabs.size() > 1) { place(p.strip, px, py, pw, theme.row_h + 3); p.strip->show(); py += theme.row_h + 3; ph -= theme.row_h + 3; } else p.strip->hide();
    for (size_t t = 0; t < p.tabs.size(); ++t) {
      FileView* v = p.tabs[t].v;
      if ((int)t == p.cur) { place(v, px, py, std::max(1, pw), std::max(1, ph)); v->show(); } else v->hide();
    }
  }
  if (bar->popup()) bar->place_popup();
}

// ---------- panes and tabs ----------
FileView* Impl::add_view(Pane& p, const std::string& path, size_t at) {
  FileView* from = panes.empty() || panes[0]->tabs.empty() ? nullptr : pane().tabs.empty() ? panes[0]->view() : pane().view();
  Fl_Group* cur = Fl_Group::current(); Fl_Group::current(nullptr);
  auto* v = new FileView(0, bar_h(), 100, 100);
  Fl_Group::current(cur);
  if (from) { v->set_mode(from->mode()); v->set_sort(from->sort()); v->set_show_hidden(from->show_hidden()); }
  v->hide();
  root->add(v);
  v->on_change = [this] { schedule(); };
  v->on_focus = [this, v] {
    for (size_t i = 0; i < panes.size(); ++i) for (auto& t : panes[i]->tabs) if (t.v == v && focus != (int)i) { focus = (int)i; root->redraw(); schedule(); }
    last_active = w;
  };
  v->on_open_in_new_tab = [this](const std::string& q) { w->new_tab(q); };
  p.tabs.insert(p.tabs.begin() + (long)at, Tab{v, "", ""});
  v->go(path);
  return v;
}
void Impl::drop_view(FileView* v) {
  // The view may be on the call stack (a key or menu handler), so it only goes away later.
  v->on_change = nullptr; v->on_open_in_new_tab = nullptr;
  v->hide(); root->remove(v); Fl::delete_widget(v);
}
void Impl::add_pane(const std::string& path) {
  panes.push_back(std::make_unique<Pane>()); Pane& p = *panes.back();
  Fl_Group* cur = Fl_Group::current(); Fl_Group::current(nullptr);
  p.strip = new TabStrip(*this, p); p.strip->hide();
  Fl_Group::current(cur);
  root->add(p.strip);
  add_view(p, path, 0);
}
void Impl::remove_pane(size_t i) {
  Pane* p = panes[i].release(); panes.erase(panes.begin() + (long)i);
  focus = 0;
  for (auto& t : p->tabs) drop_view(t.v);
  p->strip->hide(); root->remove(p->strip); Fl::delete_widget(p->strip);
  // The strip refers to the pane; release it after the deferred widget deletion.
  Fl::add_timeout(0.5, [](void* v) { delete static_cast<Pane*>(v); malloc_trim(0); }, p);
}
void Impl::activate(Pane& p, int i) {
  if (i < 0 || i >= (int)p.tabs.size()) return;
  p.cur = i;
  for (size_t k = 0; k < panes.size(); ++k) if (panes[k].get() == &p) focus = (int)k;
  relayout(); p.view()->take_focus();
}
void Impl::close_tab(Pane& p, int i) {
  if (i < 0 || i >= (int)p.tabs.size()) return;
  if (p.tabs.size() == 1) {
    if (panes.size() > 1) { remove_pane(panes[0].get() == &p ? 0 : 1); relayout(); w->view().take_focus(); } else mw_request_close(*w);
    return;
  }
  FileView* v = p.tabs[(size_t)i].v;
  if (v->source() != FileView::Source::Search) { closed.push_back(v->path()); if (closed.size() > 20) closed.erase(closed.begin()); }
  p.tabs.erase(p.tabs.begin() + i);
  if (p.cur > i || p.cur >= (int)p.tabs.size()) --p.cur;
  drop_view(v);
  relayout(); p.view()->take_focus();
}

// ---------- refresh ----------
void Impl::ask_space(const std::string& path) {
  space_path = path;
  disk_space(path, [ref = weak_ref(w), path](Space s) { if (auto* w = ref(); w && w->d->space_path == path) { w->d->space = s; w->d->status->redraw(); } });
}
void Impl::do_preview(void* v) {
  auto* d = static_cast<Impl*>(v);
  if (!d->prev) return;
  FileView& f = d->w->view();
  if (f.stats().selected == 1) { auto p = f.selected_paths(); if (p.size() == 1) { d->prev->show_path(p[0]); return; } }
  d->prev->clear_path();
}
void Impl::refresh() {
  pending = false;
  if (closing) return;
  FileView& v = w->view();
  Tab& t = pane().tabs[(size_t)pane().cur];
  if (!t.filter.empty() && t.filter_path != v.path()) t.filter.clear();
  std::string title = to_utf8_display(v.title()) + " - feather-fm";
  if (title != (w->label() ? w->label() : "")) w->copy_label(title.c_str());
  bar->set_location(v.path(), v.title(), v.source()); bar->redraw();
  for (auto& p : panes) if (p->strip->visible()) p->strip->redraw();
  if (side) side->set_current(v.path());
  status->redraw();
  std::string at = !v.path().empty() && v.path()[0] == '/' ? v.path() : home_dir();
  if (at != space_path) { space = {}; ask_space(at); }
  if (prev) { Fl::remove_timeout(do_preview, this); Fl::add_timeout(0.12, do_preview, this); }
}
void Impl::show_side(bool on) {
  if (on == (side != nullptr)) return;
  if (on) {
    Fl_Group* cur = Fl_Group::current(); Fl_Group::current(nullptr);
    side = new Sidebar(*w, 0, bar_h(), 100, 100);
    Fl_Group::current(cur); root->add(side);
  } else { side->hide(); root->remove(side); Fl::delete_widget(side); side = nullptr; }
}
void Impl::show_prev(bool on) {
  if (on == (prev != nullptr)) return;
  if (on) {
    Fl_Group* cur = Fl_Group::current(); Fl_Group::current(nullptr);
    prev = new PreviewPane(0, bar_h(), 100, 100);
    Fl_Group::current(cur); root->add(prev);
  } else { Fl::remove_timeout(do_preview, this); prev->hide(); root->remove(prev); Fl::delete_widget(prev); prev = nullptr; }
}
void Impl::save_layout() {
  if (w->shown() && !w->fullscreen_active() && !w->maximize_active()) { cfg_set("win.w", std::to_string(w->w())); cfg_set("win.h", std::to_string(w->h())); }
  cfg_set("win.max", w->maximize_active() ? "1" : "0");
  if (side) cfg_set("sidebar.w", std::to_string(side_w));
  if (prev) cfg_set("preview.w", std::to_string(prev_w));
  cfg_set("sidebar", side ? "1" : "0"); cfg_set("preview", prev ? "1" : "0");
  if (panes.size() > 1) cfg_set("split.at", std::to_string((int)(split * 100)));
}

// ---------- window ----------
static int cfg_int(const char* k, int def, int lo, int hi) { return std::clamp(atoi(cfg(k, std::to_string(def)).c_str()), lo, hi); }

MainWindow::MainWindow(const std::string& path)
    : Fl_Double_Window(cfg_int("win.w", 980, 320, 8000), cfg_int("win.h", 620, 200, 8000), "feather-fm"), d(std::make_unique<Impl>(this)) {
  end();
  Fl_Group* cur = Fl_Group::current(); Fl_Group::current(nullptr);
  box(FL_NO_BOX); color(theme.bg);
  d->side_w = cfg_int("sidebar.w", 15 * theme.size, 80, 2000);
  d->prev_w = cfg_int("preview.w", 25 * theme.size, 120, 4000);
  d->split = cfg_int("split.at", 50, 15, 85) / 100.0;
  d->root = new Root(*d, w(), h());
  d->bar = new CommandBar(*this, 0, 0, w(), bar_h());
  d->status = new StatusLine(*this, 0, h() - bar_h(), w(), bar_h());
  Fl_Group::current(cur);
  add(d->root); resizable(d->root);
  d->root->add(d->bar); d->root->add(d->status);
  size_range(320, 200);
  d->show_side(cfg("sidebar", "1") == "1");
  d->show_prev(cfg("preview", "0") == "1");
  d->add_pane(path);
  d->layout();
  callback([](Fl_Widget* w, void*) { mw_request_close(*static_cast<MainWindow*>(w)); });
  windows().push_back(this);
  if (!last_active) last_active = this;
  d->schedule();
}
MainWindow::~MainWindow() {
  auto& v = windows(); v.erase(std::remove(v.begin(), v.end(), this), v.end());
  if (last_active == this) last_active = v.empty() ? nullptr : v.back();
  d->closing = true;
  // Views must not call back into a half-destroyed window.
  for (auto& p : d->panes) for (auto& t : p->tabs) { t.v->on_change = nullptr; t.v->on_focus = nullptr; t.v->on_open_in_new_tab = nullptr; }
  Fl::remove_timeout(Impl::do_refresh, d.get()); Fl::remove_timeout(Impl::clear_msg, d.get()); Fl::remove_timeout(Impl::do_preview, d.get()); Fl::remove_timeout(Impl::do_layout, d.get());
  clear();                                 // delete children while d is still valid
}
const std::vector<MainWindow*>& MainWindow::all() { return windows(); }
MainWindow* MainWindow::open(const std::string& path, const std::vector<std::string>& select) {
  auto* w = new MainWindow(path);
  if (cfg("win.max", "0") == "1") w->maximize();
  w->show();
  if (titlebar_on()) w->border(0);         // after show: the desktop's frame stays, only hidden
  if (!select.empty()) w->view().select_paths(select);
  w->view().take_focus();
  last_active = w;
  return w;
}
FileView& MainWindow::view() { return *d->pane().view(); }
FileView* MainWindow::other_view() { return d->panes.size() > 1 ? d->panes[d->focus ? 0 : 1]->view() : nullptr; }
void MainWindow::new_tab(const std::string& path) {
  Pane& p = d->pane();
  d->add_view(p, path, (size_t)p.cur + 1);
  d->activate(p, p.cur + 1);
}
void MainWindow::close_tab() { d->close_tab(d->pane(), d->pane().cur); }
void MainWindow::next_tab(int dir) { Pane& p = d->pane(); int n = (int)p.tabs.size(); d->activate(p, ((p.cur + dir) % n + n) % n); }
void MainWindow::reopen_tab() {
  if (d->closed.empty()) { flash("No closed tabs"); return; }
  std::string p = d->closed.back(); d->closed.pop_back(); new_tab(p);
}
void MainWindow::toggle_split() {
  if (d->panes.size() > 1) d->remove_pane(d->focus ? 0 : 1);
  else { d->add_pane(view().path()); d->focus = 1; }
  d->relayout(); view().take_focus();
}
void MainWindow::focus_other_pane() { if (d->panes.size() > 1) { d->focus = !d->focus; view().take_focus(); d->root->redraw(); d->schedule(); } else toggle_split(); }
void MainWindow::toggle_sidebar() { d->show_side(!d->side); d->relayout(); d->save_layout(); }
void MainWindow::toggle_preview() { d->show_prev(!d->prev); d->relayout(); d->save_layout(); }
void MainWindow::focus_command(const std::string& p) { d->bar->begin(p); }
void MainWindow::focus_path() { d->bar->begin_path(); }
void MainWindow::flash(const std::string& m, bool err) {
  d->msg = m; d->msg_err = err; d->status->redraw();
  Fl::remove_timeout(Impl::clear_msg, d.get()); Fl::add_timeout(err ? 10 : 4, Impl::clear_msg, d.get());
}
// With our own title bar the window edges resize it. Thin, so the scrollbars at the edge stay usable.
static int edge_at(MainWindow& w, int x, int y) {
  if (!titlebar_on() || w.maximize_active() || w.fullscreen_active()) return 0;
  const int b = 3, c = 12;
  const bool l = x < b, r = x >= w.w() - b, t = y < b, bo = y >= w.h() - b;
  const bool cl = x < c, cr = x >= w.w() - c, ct = y < c, cb = y >= w.h() - c;
  if ((t && cl) || (l && ct)) return 4;
  if ((t && cr) || (r && ct)) return 7;
  if ((bo && cl) || (l && cb)) return 5;
  if ((bo && cr) || (r && cb)) return 8;
  return t ? 1 : bo ? 2 : l ? 3 : r ? 6 : 0;
}
int MainWindow::handle(int e) {
  if (e == FL_FOCUS) { last_active = this; d->schedule(); }
  if (e == FL_LEAVE && on_edge_) { on_edge_ = false; cursor(FL_CURSOR_DEFAULT); }
  if ((e == FL_MOVE || e == FL_ENTER || e == FL_PUSH) && !d->bar->over_controls(Fl::event_x(), Fl::event_y())) {
    static const Fl_Cursor cur[] = {FL_CURSOR_DEFAULT, FL_CURSOR_NS, FL_CURSOR_NS, FL_CURSOR_WE, FL_CURSOR_NWSE, FL_CURSOR_NESW, FL_CURSOR_WE, FL_CURSOR_NESW, FL_CURSOR_NWSE};
    const int edge = edge_at(*this, Fl::event_x(), Fl::event_y());
    if (edge) {
      if (e == FL_PUSH && Fl::event_button() == FL_LEFT_MOUSE) window_resize(*this, edge); else cursor(cur[edge]);
      on_edge_ = true; return 1;
    }
    if (on_edge_) { on_edge_ = false; cursor(FL_CURSOR_DEFAULT); }
  }
  int r = Fl_Double_Window::handle(e);
  if (r || (e != FL_KEYBOARD && e != FL_SHORTCUT)) return r;
  // FLTK also offers unhandled keys to the window under the mouse. Only act on our own keys, or a
  // Delete typed into a dialog could trash files here.
  if (Fl::focus() ? !contains(Fl::focus()) : (Fl::first_window() != this || Fl::modal())) return 0;
  if (Fl::event_key() == FL_Escape) { mw_escape(*this); return 1; }   // FLTK would close the window
  return dispatch_key(*this) ? 1 : 0;
}

// ---------- title bar ----------
namespace { bool g_titlebar = false, g_titlebar_read = false; }
bool titlebar_possible() {
#if FLTK_USE_WAYLAND
  return fl_wl_display() != nullptr;
#else
  return false;
#endif
}
bool titlebar_on() {
  if (!g_titlebar_read) { g_titlebar_read = true; g_titlebar = cfg("own_titlebar", "0") == "1"; }
  return g_titlebar && titlebar_possible();
}
void titlebar_set(bool on) {
  g_titlebar_read = true; g_titlebar = on; cfg_set("own_titlebar", on ? "1" : "0");
  for (auto* w : windows()) { w->border(!titlebar_on()); w->d->relayout(); }
}
void window_move(MainWindow& w) {
#if FLTK_USE_WAYLAND
  if (titlebar_on()) fl_wl_move_resize(&w, 0);
#else
  (void)w;
#endif
}
void window_resize(MainWindow& w, int edge) {
#if FLTK_USE_WAYLAND
  if (titlebar_on()) fl_wl_move_resize(&w, edge);
#else
  (void)w; (void)edge;
#endif
}
void window_menu(MainWindow& w) {
#if FLTK_USE_WAYLAND
  if (titlebar_on()) fl_wl_window_menu(&w);
#else
  (void)w;
#endif
}

// ---------- shared window helpers ----------
MainWindow* mw_active() { return last_active; }
void mw_goto_tab(MainWindow& w, int i) { w.d->activate(w.d->pane(), i); }
size_t mw_tab_count(MainWindow& w) { return w.d->pane().tabs.size(); }
void mw_close_other_tabs(MainWindow& w) { Pane& p = w.d->pane(); while (p.tabs.size() > 1) w.d->close_tab(p, p.cur ? 0 : 1); }
bool mw_filtered(MainWindow& w) { return !w.d->pane().tabs[(size_t)w.d->pane().cur].filter.empty(); }
void mw_set_filter(MainWindow& w, const std::string& f) {
  Tab& t = w.d->pane().tabs[(size_t)w.d->pane().cur];
  if (t.filter == f) return;
  t.filter = f; t.filter_path = t.v->path(); t.v->set_filter(f); w.d->schedule();
}
void mw_escape(MainWindow& w) {
  if (w.d->bar->editing()) { w.d->bar->finish(true); return; }
  if (mw_filtered(w)) mw_set_filter(w, "");
  else if (w.view().source() == FileView::Source::Search) w.view().end_search();
  else { w.view().select_none(); if (!w.d->msg.empty()) Impl::clear_msg(w.d.get()); }
  w.view().take_focus();
}
void mw_focus_sidebar(MainWindow& w) { if (!w.d->side) w.toggle_sidebar(); w.d->side->focus_list(); }
void mw_ops_changed(const OpStatus* ended) {
  for (auto* w : windows()) { w->d->status->redraw(); if (ended) w->d->ask_space(w->d->space_path.empty() ? home_dir() : w->d->space_path); }
  if (!ended) return;
  Sidebar::refresh_space();
  // Search results are not watched for changes.
  for (auto* w : windows()) for (auto& p : w->d->panes) for (auto& t : p->tabs) if (t.v->source() == FileView::Source::Search) t.v->reload();
}
OpDone select_when_done(MainWindow* w, const std::string& dir) {
  if (!w) return {};
  return [ref = weak_ref(&w->view()), dir](const OpStatus& s) {
    FileView* v = ref();
    if (v && !s.results.empty() && v->source() == FileView::Source::Folder && v->path() == dir) v->select_paths(s.results);
  };
}

static bool confirm_running() {
  if (git_clones() && !dlg_confirm("Cloning", "A repository is still being cloned. Quitting now cancels it and removes the unfinished folder.", "Quit", true)) return false;
  size_t n = ops_active().size();
  return !n || dlg_confirm("Operations running", count_of(n, "file operation") + (n == 1 ? " is" : " are") + " still running. Quitting now cancels " + (n == 1 ? "it." : "them.") + "\nFiles already finished stay where they are.", "Quit", true);
}
static void close_now(MainWindow& w) {
  if (w.d->closing) return;
  w.d->save_layout();
  w.d->closing = true;
  Fl::remove_timeout(Impl::clear_msg, w.d.get());
  w.hide();
  auto& v = windows(); v.erase(std::remove(v.begin(), v.end(), &w), v.end());
  if (last_active == &w) last_active = v.empty() ? nullptr : v.back();
  Fl::delete_widget(&w);                   // safe from inside this window's own handlers
  Fl::remove_timeout(trim); Fl::add_timeout(1.0, trim);
}
void mw_request_close(MainWindow& w) { if (windows().size() > 1 || confirm_running()) close_now(w); }
void mw_quit_all() {
  if (!confirm_running()) return;
  auto v = windows(); for (auto* w : v) close_now(*w);
}
}  // namespace tk::ui

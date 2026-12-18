#include "commandbar.h"
#include <FL/fl_draw.H>
#include <algorithm>
#include <cstring>
#include <glib.h>
#include <sys/stat.h>

namespace tk::ui {
class CommandBar::In : public TextIn {
public:
  In(CommandBar& b, int x, int y, int w, int h) : TextIn(x, y, w, h, [&b] { b.text_changed(); }), b_(b) {}
private:
  int handle(int e) override {
    if (e == FL_KEYBOARD && b_.editing_ && b_.key(Fl::event_key())) return 1;
    if (e == FL_UNFOCUS) { Fl::remove_timeout(blur_check, &b_); Fl::add_timeout(0, blur_check, &b_); }
    return TextIn::handle(e);
  }
  CommandBar& b_;
};

CommandBar::CommandBar(MainWindow& win, int x, int y, int w, int h) : Fl_Group(x, y, w, h), win_(win) {
  box(FL_NO_BOX);
  in_ = new In(*this, x, y, w, h);
  in_->hide();
  end(); resizable(nullptr);
}
CommandBar::~CommandBar() {
  *alive_ = false;
  if (listing_) listing_->flag = true;
  Fl::remove_timeout(search_timer, this); Fl::remove_timeout(blur_check, this);
}
static int cw() { return std::max(5, str_w("0")); }
int CommandBar::nav_w() const { fl_font(theme.font, theme.size); return cw() * 9; }
int CommandBar::menu_w() const { fl_font(theme.font, theme.size); return cw() * 6; }
int CommandBar::btn_w() const { return std::max(h() + 8, cw() * 5); }
int CommandBar::ctl_w() const { return titlebar_on() ? 3 * btn_w() : 0; }
int CommandBar::ctl_at(int mx) const { const int c0 = x() + w() - ctl_w(); return ctl_w() && mx >= c0 ? std::min(2, (mx - c0) / btn_w()) : -1; }
// Drawn, not letters, so they look the same in every font: a line, a square (two when maximized), a cross.
void CommandBar::draw_controls() {
  const int bw = btn_w(), c0 = x() + w() - ctl_w(), s = std::max(4, h() / 3) | 1, cy = y() + h() / 2;
  for (int i = 0; i < 3; ++i) {
    const int bx = c0 + i * bw, cx = bx + bw / 2;
    const bool hot = i == hot_, down = hot && i == down_;
    if (hot) fill_box(bx + 1, y() + 2, bw - 2, h() - 5, i == 2 ? theme.bad : down ? theme.accent_bg : theme.button);
    fl_color(hot && i == 2 ? theme.accent_fg : hot ? theme.button_fg : theme.dim);
    fl_line_style(FL_SOLID, std::max(1, theme.size / 12));
    if (i == 0) fl_xyline(cx - s / 2, cy + s / 2, cx + s / 2);
    else if (i == 1 && win_.maximize_active()) { fl_rect(cx - s / 2, cy - s / 2 + 2, s - 2, s - 2); fl_xyline(cx - s / 2 + 2, cy - s / 2, cx + s / 2); fl_yxline(cx + s / 2, cy - s / 2, cy + s / 2 - 2); }
    else if (i == 1) fl_rect(cx - s / 2, cy - s / 2, s, s);
    else { fl_line(cx - s / 2, cy - s / 2, cx + s / 2, cy + s / 2); fl_line(cx - s / 2, cy + s / 2, cx + s / 2, cy - s / 2); }
    fl_line_style(0);
  }
}
int CommandBar::label_w() const { fl_font(theme.font, theme.size); return cw() * 8; }
static const char* mode_name(CommandBar::Mode m, bool content) {
  switch (m) {
    case CommandBar::Mode::Path: return "GO";
    case CommandBar::Mode::Action: return "RUN";
    case CommandBar::Mode::Filter: return "FILTER";
    case CommandBar::Mode::Search: return content ? "GREP" : "FIND";
  }
  return "";
}
void CommandBar::resize(int X, int Y, int W, int H) {
  Fl_Widget::resize(X, Y, W, H);
  int l = menu_w() + nav_w() + label_w();
  in_->resize(X + l, Y + 1, std::max(20, W - l - ctl_w()), H - 2);
  if (popup()) place_popup();
}
void CommandBar::place_popup() {
  if (!pop_) return;
  int maxh = window() ? window()->h() - y() - h() - 8 : 200;
  int want = pop_->count() * theme.row_h + 2;
  pop_->resize(in_->x() - 5, y() + h(), std::min(in_->w() + 5, 100 * cw()), std::max(theme.row_h + 2, std::min({want, maxh, 18 * theme.row_h + 2})));
}

void CommandBar::set_location(const std::string& p, const std::string& t, FileView::Source s) {
  if (p == path_ && t == title_ && s == src_) return;
  path_ = p; title_ = t; src_ = s; redraw();
}

void CommandBar::draw() {
  fl_push_clip(x(), y(), w(), h());
  fl_color(theme.header_bg); fl_rectf(x(), y(), w(), h());
  fl_font(theme.font, theme.size);
  int c = cw(); FileView& v = win_.view();
  const int nx = x() + menu_w();                 // Menu first, then back / forward / up
  if (theme.radius) fill_box(x() + 3, y() + 2, menu_w() - 6, h() - 5, theme.button);
  draw_str(cap("MENU"), x(), y(), menu_w(), h(), theme.button_fg, Al::Center);
  draw_str("<", nx, y(), 3 * c, h(), v.can_back() ? theme.heading : theme.faint, Al::Center);
  draw_str(">", nx + 3 * c, y(), 3 * c, h(), v.can_forward() ? theme.heading : theme.faint, Al::Center);
  draw_str("^", nx + 6 * c, y(), 3 * c, h(), path_ != "/" ? theme.heading : theme.faint, Al::Center);
  if (ctl_w()) draw_controls();
  const int mx = x() + w() - ctl_w();            // where the path must end
  segs_.clear();
  if (editing_) {
    int lx = nx + nav_w();
    fill_box(lx, y() + 2, label_w() - c, h() - 4, theme.accent_bg);
    draw_str(cap(mode_name(mode_, content_)), lx, y(), label_w() - c, h(), theme.accent_fg, Al::Center);
    draw_child(*in_);
  } else {
    int px = nx + nav_w() + c, avail = mx - px - c;
    if (src_ != FileView::Source::Folder || path_.empty() || path_[0] != '/') {
      std::string pre = src_ == FileView::Source::Search ? cap("FIND  ") : "";
      draw_str(pre + title_, px, y(), avail, h(), theme.heading);
      crumbs_end_ = px + std::min(avail, str_w(pre + title_));
    } else {
      std::vector<std::pair<std::string, std::string>> parts;  // label, path
      parts.emplace_back("/", "/");
      for (size_t i = 1; i < path_.size();) {
        size_t e = path_.find('/', i); if (e == std::string::npos) e = path_.size();
        if (e > i) parts.emplace_back(to_utf8_display(path_.substr(i, e - i)), path_.substr(0, e));
        i = e + 1;
      }
      int sep = 3 * c, total = 0; size_t first = parts.size();
      while (first > 0) { int pw = str_w(parts[first - 1].first) + sep; if (total + pw > avail && first < parts.size()) break; total += pw; --first; }
      if (first) { draw_str("..", px, y(), 2 * c + 2, h(), theme.dim); px += sep; avail -= sep; }
      for (size_t i = first; i < parts.size(); ++i) {
        bool last = i + 1 == parts.size(); int pw = std::min(str_w(parts[i].first), mx - px - c);
        draw_str(parts[i].first, px, y(), pw + 1, h(), theme.caps ? last ? theme.text : theme.heading : last ? theme.heading : theme.dim);
        segs_.push_back({px - c, px + pw + c, parts[i].second});
        px += pw;
        if (!last) draw_str(">", px, y(), sep, h(), theme.faint, Al::Center);
        px += sep;
      }
      crumbs_end_ = px - sep;
    }
  }
  fl_color(theme.grid); fl_xyline(x(), y() + h() - 1, x() + w() - 1);
  fl_pop_clip();
}

int CommandBar::handle(int e) {
  if (e == FL_FOCUS && !editing_) return 0;
  if (e == FL_ENTER || e == FL_MOVE || e == FL_LEAVE) {
    const int h = e == FL_LEAVE ? -1 : ctl_at(Fl::event_x());
    if (h != hot_) { hot_ = h; redraw(); }
    Fl_Group::handle(e); return 1;
  }
  if (e == FL_DRAG && (grab_ || down_ >= 0)) {
    if (grab_ && std::abs(Fl::event_x() - grab_x_) + std::abs(Fl::event_y() - grab_y_) > 4) { grab_ = false; window_move(win_); }
    if (down_ >= 0) { const int h = Fl::event_inside(this) ? ctl_at(Fl::event_x()) : -1; if (h != hot_) { hot_ = h; redraw(); } }
    return 1;
  }
  if (e == FL_RELEASE && (grab_ || down_ >= 0)) {
    const int b = down_; down_ = -1; redraw();
    if (grab_) { grab_ = false; return 1; }   // a click, not a drag
    if (b != hot_) return 1;
    if (b == 0) win_.iconize();
    else if (b == 1) win_.maximize_active() ? win_.un_maximize() : win_.maximize();
    else win_.do_callback();               // asks first when something still runs, like the desktop's close button
    return 1;
  }
  if (e == FL_PUSH) {
    int mx = Fl::event_x(), c = cw(); fl_font(theme.font, theme.size);
    if (int b = ctl_at(mx); b >= 0) { if (Fl::event_button() == FL_LEFT_MOUSE) { down_ = hot_ = b; redraw(); } return 1; }
    const int nx = x() + menu_w();
    if (mx < nx) { popup_main_menu(win_, x(), y() + h()); return 1; }
    if (mx < nx + nav_w()) {
      int b = std::min(2, (mx - nx) / (3 * c));
      run_action(win_, b == 0 ? "back" : b == 1 ? "forward" : "up"); return 1;
    }
    if (editing_) {
      if (mx < in_->x()) {                 // the mode label cycles name / content search
        if (mode_ == Mode::Search) { content_ = !content_; run_search(); redraw(); }
        return 1;
      }
      return Fl_Group::handle(e);
    }
    for (auto& s : segs_) if (mx >= s.x0 && mx < s.x1) {
      std::string p = s.path;
      if (p == path_) break;
      if (Fl::event_button() == FL_MIDDLE_MOUSE || Fl::event_ctrl()) win_.new_tab(p); else win_.view().go(p);
      return 1;
    }
    if (titlebar_on() && mx > crumbs_end_ + 2 * c) {   // after the path the bar is a title bar: drag, double-click, right-click
      if (Fl::event_button() == FL_RIGHT_MOUSE) { window_menu(win_); return 1; }
      if (Fl::event_clicks()) { Fl::event_clicks(0); win_.maximize_active() ? win_.un_maximize() : win_.maximize(); return 1; }
      grab_ = true; grab_x_ = Fl::event_x(); grab_y_ = Fl::event_y(); return 1;
    }
    begin_path();
    return 1;
  }
  return Fl_Group::handle(e);
}

void CommandBar::begin(const std::string& p) {
  if (p.empty()) start(Mode::Path, "", false);
  else if (p[0] == '>') start(Mode::Action, p.substr(1), false);
  else if (p == "/" || (p[0] == '/' && p.size() > 1 && p.find('/', 1) == std::string::npos && p[1] == ' ')) start(Mode::Filter, p.size() > 2 ? p.substr(2) : "", false);
  else if (p[0] == '?') { content_ = p.size() > 1 && p[1] == '?'; start(Mode::Search, p.substr(content_ ? 2 : 1), false); }
  else start(Mode::Path, p, false);
}
void CommandBar::begin_path() {
  std::string p = src_ == FileView::Source::Folder || (!path_.empty() && path_[0] == '/') ? path_ : "";
  if (!p.empty() && p.back() != '/') p += '/';
  start(Mode::Path, p, true);
}
void CommandBar::start(Mode m, const std::string& t, bool all) {
  editing_ = true; mode_ = m; picked_ = false; want_tab_ = false;
  in_->value(t.c_str()); in_->insert_position(in_->size(), all ? 0 : in_->size());
  style_input(*in_); resize(x(), y(), w(), h());
  in_->show(); in_->take_focus();
  redraw(); refresh();
}
void CommandBar::finish(bool refocus) {
  if (!editing_) return;
  editing_ = false;
  Fl::remove_timeout(search_timer, this);
  if (listing_) listing_->flag = true;
  listing_.reset(); entries_.reset(); matches_.clear(); matches_.shrink_to_fit(); acts_.clear(); dir_.clear(); dir_ready_ = false;
  if (pop_) { pop_->hide(); if (parent()) parent()->redraw(); }
  in_->hide(); in_->value("");
  if (refocus) win_.view().take_focus();
  redraw();
}
void CommandBar::blur_check(void* v) {
  auto* b = static_cast<CommandBar*>(v);
  // No focus at all means the window was deactivated; keep the text for when it comes back.
  if (b->editing_ && Fl::focus() && Fl::focus() != b->in_) b->finish(false);
}
void CommandBar::escape() {
  if (mode_ == Mode::Filter) mw_set_filter(win_, "");
  if (mode_ == Mode::Search && win_.view().source() == FileView::Source::Search) win_.view().end_search();
  finish(true);
}

void CommandBar::text_changed() {
  std::string t = in_->value();
  if (mode_ == Mode::Path && !t.empty() && (t[0] == '>' || t[0] == '?')) {
    content_ = t.rfind("??", 0) == 0;
    mode_ = t[0] == '>' ? Mode::Action : Mode::Search;
    in_->value(t.substr(content_ ? 2 : 1).c_str()); in_->insert_position(in_->size()); redraw();
  } else if (mode_ == Mode::Search && !content_ && !t.empty() && t[0] == '?') {
    content_ = true; in_->value(t.substr(1).c_str()); in_->insert_position(in_->size()); redraw();
  }
  picked_ = false;
  refresh();
}
void CommandBar::refresh() {
  switch (mode_) {
    case Mode::Path: refresh_paths(); break;
    case Mode::Action: refresh_actions(); break;
    case Mode::Filter: show_popup(0); mw_set_filter(win_, in_->value()); break;
    case Mode::Search: show_popup(0); Fl::remove_timeout(search_timer, this); if (in_->size() >= 2) Fl::add_timeout(0.35, search_timer, this); break;
  }
}
void CommandBar::search_timer(void* v) { static_cast<CommandBar*>(v)->run_search(); }
void CommandBar::run_search() {
  Fl::remove_timeout(search_timer, this);
  if (!in_->size()) return;
  SearchOpts o; o.query = in_->value(); o.content = content_; o.hidden = win_.view().show_hidden();
  win_.view().start_search(o);
}

void CommandBar::show_popup(int rows) {
  if (!rows) { if (pop_ && pop_->visible()) { pop_->hide(); if (parent()) parent()->redraw(); } return; }
  if (!pop_) {
    if (!parent()) return;
    Fl_Group* cur = Fl_Group::current(); Fl_Group::current(nullptr);
    pop_ = new ListBox(x(), y() + h(), 100, 100); pop_->takes_focus = false; pop_->activate_on_click = true;
    pop_->on_activate = [this](int r) { take(r); };
    pop_->draw_row = [this](int r, int rx, int ry, int rw, int rh, bool s) {
      if (mode_ == Mode::Action && r < (int)acts_.size()) {
        const Action* a = acts_[(size_t)r]; bool on = !a->enabled || a->enabled(win_); int kw = std::min(rw / 2, str_w(a->keys));
        draw_str(a->label, rx, ry, rw - kw - 8, rh, !on ? theme.dim : s ? theme.sel_fg : theme.text);
        draw_str(a->keys, rx + rw - kw, ry, kw + 1, rh, s ? theme.sel_fg : theme.dim, Al::Right);
      } else if (mode_ == Mode::Path && r < (int)matches_.size()) {
        const Entry* e = matches_[(size_t)r];
        draw_str(e->name + (e->is_dir() ? "/" : ""), rx, ry, rw, rh, s ? theme.sel_fg : e->is_dir() ? theme.dir : theme.text);
      }
    };
    parent()->add(pop_);
    Fl_Group::current(cur);
  }
  int oh = pop_->h(); bool was = pop_->visible();
  pop_->set_count(rows); place_popup(); pop_->show(); pop_->redraw();
  if (was && pop_->h() < oh && parent()) parent()->redraw();
}

void CommandBar::refresh_actions() {
  std::string q = in_->value(); std::vector<std::pair<int, const Action*>> v;
  for (auto& a : actions()) {
    int s1 = 0, s2 = 0; bool m1 = fuzzy(q, a.label, s1), m2 = fuzzy(q, std::string(a.category) + " " + a.label, s2);
    if (m1 || m2) v.emplace_back(m1 ? s1 + 5 : s2, &a);
  }
  if (!q.empty()) std::stable_sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
  acts_.clear(); for (auto& p : v) acts_.push_back(p.second);
  show_popup((int)acts_.size());
  if (pop_ && !acts_.empty()) pop_->select(0, false);
}

void CommandBar::refresh_paths() {
  std::string t = in_->value(); size_t s = t.rfind('/');
  matches_.clear();
  if (t.empty() || t == "~" || (t.find("://") != std::string::npos && t.rfind("file://", 0) != 0)) { show_popup(0); return; }
  std::string head = s == std::string::npos ? "" : t.substr(0, s + 1), leaf = s == std::string::npos ? t : t.substr(s + 1);
  std::string base = !path_.empty() && path_[0] == '/' ? path_ : home_dir();
  std::string dir = head.empty() ? base : expand_path(head, base);
  if (dir != dir_) {
    if (listing_) listing_->flag = true;
    dir_ = dir; dir_ready_ = false; entries_.reset();
    auto a = alive_;
    listing_ = list_dir(dir, [this, a, dir](Entries es, std::string) {
      if (!*a || !editing_ || dir != dir_) return;
      entries_ = es; dir_ready_ = true;
      if (entries_) std::sort(entries_->begin(), entries_->end(), [](const Entry& x, const Entry& y) { return entry_less(x, y, Sort{}); });
      if (mode_ == Mode::Path) refresh_paths();
      if (want_tab_) { want_tab_ = false; if (mode_ == Mode::Path) complete(); }
    });
    show_popup(0);
    return;
  }
  if (!entries_) { show_popup(0); return; }
  for (auto& e : *entries_) {
    if (e.hidden() && (leaf.empty() || leaf[0] != '.')) continue;
    if (e.name.size() < leaf.size() || g_ascii_strncasecmp(e.name.c_str(), leaf.c_str(), leaf.size())) continue;
    matches_.push_back(&e);
    if (matches_.size() >= 500) break;
  }
  bool only_self = matches_.size() == 1 && matches_[0]->name == leaf && !matches_[0]->is_dir();
  show_popup(only_self ? 0 : (int)matches_.size());
  if (pop_) pop_->select(-1, false);
}

void CommandBar::complete() {
  if (mode_ == Mode::Action) return;
  if (mode_ != Mode::Path) return;
  if (!dir_ready_) { want_tab_ = listing_ != nullptr; return; }
  if (matches_.empty()) return;
  if (picked_ && pop_ && pop_->selected() >= 0) { take(pop_->selected()); return; }
  std::string t = in_->value(); size_t s = t.rfind('/'); std::string head = s == std::string::npos ? "" : t.substr(0, s + 1), leaf = t.substr(head.size());
  if (matches_.size() == 1) { take(0); return; }
  std::string common = matches_[0]->name;
  for (auto* e : matches_) { size_t n = 0; while (n < common.size() && n < e->name.size() && common[n] == e->name[n]) ++n; common.resize(n); }
  while (!common.empty() && !g_utf8_validate(common.c_str(), (gssize)common.size(), nullptr) && g_utf8_validate(matches_[0]->name.c_str(), -1, nullptr)) common.pop_back();
  if (common.size() > leaf.size()) { in_->value((head + common).c_str()); in_->insert_position(in_->size()); text_changed(); }
  else if (pop_) { pop_->select(0, false); picked_ = true; }
}
// Click, or Tab on a row: folders extend the path, files and actions run.
void CommandBar::take(int r) {
  if (mode_ == Mode::Action) {
    if (r < 0 || r >= (int)acts_.size()) return;
    const Action* a = acts_[(size_t)r]; finish(true);
    if (a->enabled && !a->enabled(win_)) { win_.flash(std::string(a->label) + ": not available here", true); return; }
    run_action(win_, a->id); return;
  }
  if (r < 0 || r >= (int)matches_.size()) return;
  std::string t = in_->value(); size_t s = t.rfind('/');
  std::string next = (s == std::string::npos ? "" : t.substr(0, s + 1)) + matches_[(size_t)r]->name + (matches_[(size_t)r]->is_dir() ? "/" : "");
  in_->value(next.c_str()); in_->insert_position(in_->size()); in_->take_focus();
  text_changed();
}
bool CommandBar::key(int k) {
  switch (k) {
    case FL_Escape: escape(); return true;
    case FL_Enter: case FL_KP_Enter: accept(); return true;
    case FL_Tab: complete(); return true;
    case FL_Up: case FL_Down: case FL_Page_Up: case FL_Page_Down:
      if (popup()) { if (k == FL_Up && pop_->selected() <= 0 && mode_ == Mode::Path) { pop_->select(-1, false); picked_ = false; } else { pop_->key(k); picked_ = true; } }
      else if (k == FL_Down && (mode_ == Mode::Search || mode_ == Mode::Filter)) finish(true);  // into the results
      return true;
    case FL_BackSpace:
      if (!in_->size() && mode_ != Mode::Path) { if (mode_ == Mode::Filter) mw_set_filter(win_, ""); mode_ = Mode::Path; redraw(); refresh(); return true; }
      return false;
  }
  return false;
}
void CommandBar::accept() {
  std::string t = in_->value();
  switch (mode_) {
    case Mode::Action: if (pop_ && !acts_.empty()) take(std::max(0, pop_->selected())); return;
    case Mode::Filter: finish(true); return;
    case Mode::Search: run_search(); finish(true); return;
    case Mode::Path:
      if (picked_ && popup() && pop_->selected() >= 0 && pop_->selected() < (int)matches_.size()) {
        size_t s = t.rfind('/'); t = (s == std::string::npos ? "" : t.substr(0, s + 1)) + matches_[(size_t)pop_->selected()]->name;
      }
      finish(true); if (!t.empty()) go_text(t);
      return;
  }
}
void CommandBar::go_text(const std::string& t) {
  if (is_remote_uri(t)) { connect_to(win_, t); return; }
  if (t == "trash:" || t.rfind("trash://", 0) == 0) { win_.view().go("trash:"); return; }
  if (t == "recent:" || t.rfind("recent://", 0) == 0) { win_.view().go("recent:"); return; }
  std::string p = expand_path(t, !path_.empty() && path_[0] == '/' ? path_ : home_dir());
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  bg([p, ref = weak_ref(&win_)] {         // ref is only called back on the UI thread
    struct stat st; int r = stat(p.c_str(), &st), err = errno; bool dir = r == 0 && S_ISDIR(st.st_mode);
    post([=] {
      MainWindow* w = ref(); if (!w) return;
      if (r) w->flash(p + ": " + g_strerror(err), true);
      else if (dir) w->view().go(p);
      else { w->view().go(tk::parent(p)); w->view().select_paths({p}); }
    });
  });
}
}  // namespace tk::ui

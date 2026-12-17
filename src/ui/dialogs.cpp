#include "dialogs_private.h"
#include <FL/Fl_Secret_Input.H>
#include <FL/fl_draw.H>
#include <FL/fl_utf8.h>
#include <algorithm>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <gio/gio.h>
#include <map>
#include <set>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace tk::ui {
// ===================================================================== helpers
int str_w(const std::string& s) { return (int)(fl_width(s.c_str(), (int)s.size()) + 0.5); }

void draw_str(const std::string& raw, int x, int y, int w, int h, Fl_Color c, Al al) {
  if (w <= 0 || raw.empty()) return;
  // A name can hold newlines or other control bytes; never let them reach the font code.
  std::string s = to_utf8_display(raw);
  for (char& ch : s) if ((unsigned char)ch < 32 || ch == 127) ch = ' ';
  int tw = str_w(s);
  if (tw > w) {
    size_t n = s.size();
    int dots = str_w("..");
    if (n > 2048) { n = 2048; while (n && ((unsigned char)s[n] & 0xC0) == 0x80) --n; }
    while (n && (int)fl_width(s.c_str(), (int)n) + dots > w) {
      --n;
      while (n && ((unsigned char)s[n] & 0xC0) == 0x80) --n;
    }
    s.resize(n); s += "..";
    tw = str_w(s);
    if (tw > w) return;
  }
  int tx = al == Al::Left ? x : al == Al::Right ? x + w - tw : x + (w - tw) / 2;
  fl_color(c);
  fl_draw(s.c_str(), (int)s.size(), tx, y + (h + fl_height()) / 2 - fl_descent());
}

std::vector<std::string> wrap_text(const std::string& raw, int w) {
  fl_font(theme.font, theme.size);
  std::string s = to_utf8_display(raw); std::vector<std::string> out;
  for (char& c : s) if (c == '\t' || c == '\r') c = ' ';
  size_t i = 0;
  while (i < s.size()) {
    size_t nl = std::min(s.find('\n', i), s.size()), cut = i; double used = 0;
    while (cut < nl) {
      size_t n = cut + 1; while (n < nl && ((unsigned char)s[n] & 0xC0) == 0x80) ++n;
      used += fl_width(s.c_str() + cut, (int)(n - cut));
      if (used > w - 2 && cut > i) break;
      cut = n;
    }
    size_t next = cut == nl ? nl + 1 : cut;
    if (cut < nl) { size_t sp = s.rfind(' ', cut); if (sp != std::string::npos && sp > i) { cut = sp; next = sp + 1; } }
    out.push_back(s.substr(i, cut - i));
    i = next;
  }
  if (out.empty()) out.push_back("");
  return out;
}

std::string upper(std::string s) { for (char& c : s) if (c >= 'a' && c <= 'z') c = (char)(c - 32); return s; }

bool fuzzy(const std::string& pat, const std::string& text, int& score) {
  score = 0;
  size_t t = 0; int run = 0;
  auto low = [](char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; };
  for (char pc : pat) {
    if (pc == ' ') { run = 0; continue; }
    bool hit = false;
    // Prefer the next word start, so "nf" finds "New Folder" before "uNFinished".
    for (size_t i = t; i < text.size() && !run; ++i)
      if (low(text[i]) == low(pc) && (i == 0 || text[i - 1] == ' ')) { score += 10; t = i + 1; run = 1; hit = true; break; }
    for (size_t i = t; i < text.size() && !hit; ++i) {
      if (low(text[i]) == low(pc)) { score += i == t && run ? 6 : 1; run = i == t ? run + 1 : 1; t = i + 1; hit = true; }
    }
    if (!hit) return false;
  }
  score -= (int)text.size() / 8;
  return true;
}

std::string count_of(uint64_t n, const char* noun) {
  std::string d = std::to_string(n);
  for (int i = (int)d.size() - 3; i > 0; i -= 3) d.insert((size_t)i, ",");
  return d + " " + noun + (n == 1 ? "" : "s");
}

void bg(std::function<void()> work) { std::thread(std::move(work)).detach(); }

std::vector<std::string> uris_to_paths(const std::string& text) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < text.size()) {
    size_t e = text.find_first_of("\r\n", i);
    if (e == std::string::npos) e = text.size();
    std::string l = text.substr(i, e - i);
    i = e + 1;
    if (l.empty() || l[0] == '#') continue;
    while (l.size() > 1 && (l.back() == '\0' || l.back() == '/')) l.pop_back();
    std::string p = l[0] == '/' ? l : l.rfind("file:", 0) == 0 ? uri_to_path(l) : "";
    if (!p.empty() && p[0] == '/') out.push_back(p);
  }
  return out;
}

bool is_remote_uri(const std::string& s) {
  size_t p = s.find("://");
  if (p == std::string::npos || p == 0) return false;
  for (size_t i = 0; i < p; ++i) if (!isalnum((unsigned char)s[i]) && s[i] != '+' && s[i] != '-' && s[i] != '.') return false;
  std::string sch = s.substr(0, p);
  return sch != "file" && sch != "trash" && sch != "recent";
}

Metrics metrics() {
  fl_font(theme.font, theme.size);
  Metrics m;
  m.ch = std::max(5, (int)(fl_width("0", 1) + 0.5));
  m.pad = theme.size; m.row = theme.row_h + 6; m.gap = 5;
  return m;
}

// ===================================================================== widgets
void Label::draw() {
  fl_color(parent() ? parent()->color() : theme.bg);
  fl_rectf(x(), y(), w(), h());
  fl_font(theme.font, theme.size);
  if (!wrap_) { draw_str(text_, x(), y(), w(), h(), c_, a_); return; }
  fl_push_clip(x(), y(), w(), h());
  int ly = y();
  for (auto& l : wrap_text(text_, w())) { draw_str(l, x(), ly, w(), theme.row_h, c_, a_); ly += theme.row_h; }
  fl_pop_clip();
}

Btn::Btn(int x, int y, int w, int h, const char* l, std::function<void()> f, bool danger)
    : Fl_Button(x, y, w, h), fn(std::move(f)), danger_(danger) {
  copy_label(l);
  callback([](Fl_Widget* w, void*) { auto f = static_cast<Btn*>(w)->fn; if (f) f(); });
}
void Btn::draw() {
  Dialog* d = dynamic_cast<Dialog*>(window());
  bool focus = Fl::focus() == this, on = value() && type() == 0;
  const bool def = d && d->def == this, solid = theme.radius && def && !danger_ && active_r();   // round themes fill the default button
  Fl_Color line = danger_ ? theme.bad : theme.accent, c = danger_ ? theme.bad : theme.button_fg;
  fl_color(parent() ? parent()->color() : theme.panel); fl_rectf(x(), y(), w(), h());
  fill_box(x(), y(), w(), h(), on ? (danger_ ? theme.bad : theme.accent_bg) : focus ? theme.sel_bg : solid ? theme.accent_bg : danger_ ? theme.field : theme.button);
  line_box(x(), y(), w(), h(), active_r() && (focus || def) ? line : theme.outline);
  fl_font(theme.font, theme.size);
  draw_str(label() ? label() : "", x() + 3, y(), w() - 6, h(), !active_r() ? theme.dim : on ? (danger_ ? theme.bg : theme.accent_fg) : focus ? theme.sel_fg : solid ? theme.accent_fg : c, Al::Center);
}
int Btn::handle(int e) {
  if (e == FL_KEYBOARD && Fl::focus() == this && (Fl::event_key() == FL_Enter || Fl::event_key() == FL_KP_Enter)) { do_callback(); return 1; }
  int r = Fl_Button::handle(e);
  if (e == FL_FOCUS || e == FL_UNFOCUS) redraw();
  return r;
}

void style_input(Fl_Input_& i) {
  i.box(field_box()); i.color(theme.field); i.textcolor(theme.field_fg); i.cursor_color(theme.accent);
  i.selection_color(theme.sel_bg); i.textfont(theme.font); i.textsize(theme.size);
}
TextIn::TextIn(int x, int y, int w, int h, std::function<void()> ch) : Fl_Input(x, y, w, h), changed(std::move(ch)) {
  style_input(*this);
  when(FL_WHEN_CHANGED);
  callback([](Fl_Widget* w, void*) { auto f = static_cast<TextIn*>(w)->changed; if (f) f(); });
}

ListBox::ListBox(int x, int y, int w, int h) : Fl_Widget(x, y, w, h) { set_visible_focus(); }
int ListBox::rows() const { return std::max(1, (h() - 2) / theme.row_h); }
void ListBox::clamp() { top_ = std::max(0, std::min(top_, n_ - rows())); }
void ListBox::set_count(int n) { n_ = n; if (sel_ >= n) sel_ = n - 1; clamp(); redraw(); }
void ListBox::select(int i, bool notify) {
  i = n_ ? std::max(-1, std::min(i, n_ - 1)) : -1;
  if (i >= 0) { if (i < top_) top_ = i; else if (i >= top_ + rows()) top_ = i - rows() + 1; }
  bool ch = i != sel_; sel_ = i; clamp(); redraw();
  if (ch && notify && on_select) on_select(i);
}
bool ListBox::key(int k) {
  if (!n_) return false;
  switch (k) {
    case FL_Up: select(std::max(0, sel_ - 1)); return true;
    case FL_Down: select(sel_ + 1); return true;
    case FL_Page_Up: select(std::max(0, sel_ - rows())); return true;
    case FL_Page_Down: select(sel_ + rows()); return true;
    case FL_Home: select(0); return true;
    case FL_End: select(n_ - 1); return true;
  }
  return false;
}
void ListBox::draw() {
  fl_color(theme.bg); fl_rectf(x(), y(), w(), h());
  fl_push_clip(x(), y(), w(), h());
  fl_font(theme.font, theme.size);
  bool bar = n_ > rows(); int rw = w() - 2 - (bar ? 7 : 0);
  clamp();
  for (int i = top_; i < n_ && i <= top_ + rows(); ++i) {
    int ry = y() + 1 + (i - top_) * theme.row_h; bool s = i == sel_;
    fl_color(i & 1 ? theme.row_alt : theme.bg); fl_rectf(x() + 1, ry, rw, theme.row_h);
    if (s) fill_row(x() + 1, ry, rw, theme.row_h, theme.sel_bg);
    if (draw_row) draw_row(i, x() + 5, ry, rw - 8, theme.row_h, s);
  }
  if (bar) {
    int th = std::max(12, (h() - 2) * rows() / n_), ty = y() + 1 + (int)((int64_t)(h() - 2 - th) * top_ / std::max(1, n_ - rows()));
    fl_color(theme.panel); fl_rectf(x() + w() - 8, y() + 1, 7, h() - 2);
    fill_box(x() + w() - 7, ty, 5, th, theme.scroll, theme.radius ? 2 : 0);
  }
  line_box(x(), y(), w(), h(), Fl::focus() == this ? theme.accent : theme.outline, 0);
  fl_pop_clip();
}
int ListBox::handle(int e) {
  switch (e) {
    case FL_FOCUS: case FL_UNFOCUS: if (!takes_focus) return 0; redraw(); return 1;
    case FL_ENTER: return 1;
    case FL_MOUSEWHEEL: if (!Fl::event_dy()) return 0; top_ += Fl::event_dy() * 3; clamp(); redraw(); return 1;
    case FL_PUSH: case FL_DRAG: {
      if (e == FL_PUSH) {
        if (takes_focus) Fl::focus(this);
        drag_ = n_ > rows() && Fl::event_x() >= x() + w() - 9;
      }
      if (drag_) { top_ = (int)((int64_t)(Fl::event_y() - y()) * n_ / std::max(1, h())) - rows() / 2; clamp(); redraw(); return 1; }
      if (e == FL_DRAG) return 1;
      int i = top_ + (Fl::event_y() - y() - 1) / theme.row_h;
      if (i < n_) {
        select(i);
        if (on_activate && (activate_on_click || Fl::event_clicks())) { Fl::event_clicks(0); on_activate(i); }
      }
      return 1;
    }
    case FL_RELEASE: drag_ = false; return 1;
    case FL_KEYBOARD: {
      int k = Fl::event_key();
      if ((k == FL_Enter || k == FL_KP_Enter) && on_activate && sel_ >= 0) { on_activate(sel_); return 1; }
      return key(k) ? 1 : 0;
    }
  }
  return Fl_Widget::handle(e);
}

// ===================================================================== dialog base
static std::set<Dialog*>& dialogs_open() { static auto* s = new std::set<Dialog*>; return *s; }
Dialog::Dialog(int w, int h, const std::string& title) : Fl_Double_Window(w, h) {
  box(FL_FLAT_BOX); color(theme.panel);
  copy_label(to_utf8_display(title).c_str());
  callback([](Fl_Widget* w, void*) { static_cast<Dialog*>(w)->dismiss(); });
}
std::function<void()> Dialog::guard(std::function<void()> f) {
  return [a = alive, f = std::move(f)] { if (*a) f(); };
}
void Dialog::dismiss() {
  hide();
  if (auto f = std::move(on_dismiss)) { on_dismiss = nullptr; f(); }
  dialogs_open().erase(this);
  if (!modal_run_) { *alive = false; Fl::delete_widget(this); }
}
void Dialog::present() { end(); dialogs_open().insert(this); show(); }
bool Dialog::run_modal() {
  modal_run_ = true;
  end(); set_modal(); show();
  while (shown()) Fl::wait();
  return accepted;
}
void close_all_dialogs() { auto all = dialogs_open(); for (Dialog* d : all) d->dismiss(); }
int Dialog::handle(int e) {
  int r = Fl_Double_Window::handle(e);
  if (r || (e != FL_KEYBOARD && e != FL_SHORTCUT)) return r;
  // Shortcut events also go to whatever is under the mouse: only react to our own keys.
  if (e == FL_SHORTCUT && (Fl::focus() ? !contains(Fl::focus()) : Fl::first_window() != this)) return 0;
  int k = Fl::event_key();
  if (k == FL_Escape) { do_callback(); return 1; }
  if ((k == FL_Enter || k == FL_KP_Enter) && def && def->active_r() && def->visible_r()) { def->do_callback(); return 1; }
  return 0;
}

namespace {
class Toggle : public Fl_Button {         // "[x] label"
public:
  Toggle(int x, int y, int w, int h, const char* l, bool on, std::function<void()> f = {}) : Fl_Button(x, y, w, h), fn(std::move(f)) {
    copy_label(l); type(FL_TOGGLE_BUTTON); value(on);
    callback([](Fl_Widget* w, void*) { auto f = static_cast<Toggle*>(w)->fn; if (f) f(); });
  }
  std::function<void()> fn;
private:
  void draw() override {
    const bool focus = Fl::focus() == this;
    fl_color(theme.panel); fl_rectf(x(), y(), w(), h());
    if (focus) fill_box(x(), y(), w(), h(), theme.sel_bg);
    fl_font(theme.font, theme.size);
    const Fl_Color c = !active_r() ? theme.dim : focus ? theme.sel_fg : value() && !theme.radius ? theme.accent : theme.text;
    const char* l = label() ? label() : "";
    if (!theme.radius) { draw_str(std::string(value() ? "[x] " : "[ ] ") + l, x() + 2, y(), w() - 4, h(), c); return; }
    const int s = theme.size + 1, bx = x() + 3, by = y() + (h() - s) / 2;      // a real check box for the rounder themes
    fill_box(bx, by, s, s, value() ? theme.accent_bg : theme.button, std::min(theme.radius, 4)); line_box(bx, by, s, s, theme.outline, std::min(theme.radius, 4));
    if (value()) { fl_color(theme.accent_fg); for (int i = 0; i < 2; ++i) { fl_line(bx + 3, by + s / 2 + i, bx + s / 2 - 1, by + s - 5 + i); fl_line(bx + s / 2 - 1, by + s - 5 + i, bx + s - 4, by + 3 + i); } }
    draw_str(l, bx + s + 5, y(), w() - s - 10, h(), c);
  }
  int handle(int e) override { int r = Fl_Button::handle(e); if (e == FL_FOCUS || e == FL_UNFOCUS) redraw(); return r; }
};

class Pick : public Fl_Widget {           // one of several options, shown side by side
public:
  Pick(int x, int y, int w, int h, std::vector<std::string> o, int cur, std::function<void(int)> f)
      : Fl_Widget(x, y, w, h), opts_(std::move(o)), cur_(cur), fn_(std::move(f)) { set_visible_focus(); }
  bool caps_ = false;                     // option names follow the theme's capitals
  void on_change(std::function<void(int)> f) { fn_ = std::move(f); }
  int value() const { return cur_; }
  void value(int i) { if (i != cur_ && i >= 0 && i < (int)opts_.size()) { cur_ = i; redraw(); if (fn_) fn_(i); } }
private:
  int cell() const { return w() / std::max<int>(1, (int)opts_.size()); }
  void draw() override {
    fl_font(theme.font, theme.size);
    int cw = cell();
    fl_color(theme.panel); fl_rectf(x(), y(), w(), h()); fill_box(x(), y(), w(), h(), theme.button);
    for (int i = 0; i < (int)opts_.size(); ++i) {
      if (i == cur_) fill_box(x() + i * cw, y(), cw, h(), theme.accent_bg);
      draw_str(caps_ ? cap(opts_[i]) : opts_[i], x() + i * cw + 2, y(), cw - 4, h(), i == cur_ ? theme.accent_fg : theme.button_fg, Al::Center);
    }
    line_box(x(), y(), w(), h(), Fl::focus() == this ? theme.accent : theme.outline);
  }
  int handle(int e) override {
    switch (e) {
      case FL_FOCUS: case FL_UNFOCUS: redraw(); return 1;
      case FL_PUSH: Fl::focus(this); value((Fl::event_x() - x()) / std::max(1, cell())); return 1;
      case FL_KEYBOARD:
        if (Fl::event_key() == FL_Left) { value(cur_ - 1); return 1; }
        if (Fl::event_key() == FL_Right) { value(cur_ + 1); return 1; }
        return 0;
    }
    return Fl_Widget::handle(e);
  }
  std::vector<std::string> opts_; int cur_; std::function<void(int)> fn_;
};

// Places widgets top to bottom with a label column.
struct Form {
  int x, y, w, lab; Metrics m = metrics();
  Form(int x_, int y_, int w_, int lab_chars) : x(x_), y(y_), w(w_), lab(0) { lab = lab_chars * m.ch; }
  int fx() const { return x + lab; }
  int fw() const { return w - lab; }
  void label(const char* t) { new Label(x, y, lab - m.ch, m.row, cap(t), theme.dim); }
  Label* info(const char* t, const std::string& v) { label(t); auto* l = new Label(fx(), y, fw(), m.row, v, theme.text); y += m.row; return l; }
  TextIn* input(const char* t, const std::string& v, std::function<void()> ch = {}) {
    label(t); auto* i = new TextIn(fx(), y + 1, fw(), m.row - 2, std::move(ch)); i->value(v.c_str()); y += m.row + m.gap; return i;
  }
  void next(int extra = 0) { y += m.row + extra; }
};

// Right-aligned row of buttons, first one rightmost.
struct Buttons {
  int right, y; Metrics m = metrics();
  Btn* add(const char* l, std::function<void()> f, bool danger = false) {
    int bw = std::max(9 * m.ch, (int)(strlen(l) + 3) * m.ch);
    right -= bw;
    auto* b = new Btn(right, y, bw, m.row + 2, l, std::move(f), danger);
    right -= m.gap;
    return b;
  }
};

std::string names_of(const std::vector<std::string>& p) {
  return p.size() == 1 ? basename_of(p[0]) : count_of(p.size(), "item");
}
// Shows all of msg: a label when it fits in max_lines, otherwise a scrolling list. Returns the height used.
int message_height(const std::string& msg, int w, int max_lines) { return std::min<int>(max_lines, (int)wrap_text(msg, w).size()) * theme.row_h + 4; }
void add_message(int x, int y, int w, int max_lines, const std::string& msg, Fl_Color c) {
  if ((int)wrap_text(msg, w).size() <= max_lines) { (new Label(x, y, w, message_height(msg, w, max_lines), msg, c))->wrap(true); return; }
  auto lines = std::make_shared<std::vector<std::string>>(wrap_text(msg, w - 24));
  auto* l = new ListBox(x, y, w, message_height(msg, w, max_lines));
  l->draw_row = [lines, c](int r, int rx, int ry, int rw, int rh, bool) { draw_str((*lines)[(size_t)r], rx, ry, rw, rh, c); };
  l->set_count((int)lines->size());
}
// The end of a path says more than its start; home is shown as ~.
std::string tail_of(std::string p, int w) {
  std::string h = home_dir();
  if (p == h || p.rfind(h + "/", 0) == 0) p = "~" + p.substr(h.size());
  p = to_utf8_display(p);
  if (str_w(p) <= w) return p;
  while (!p.empty() && str_w(".." + p) > w) { p.erase(0, 1); while (!p.empty() && ((unsigned char)p[0] & 0xC0) == 0x80) p.erase(0, 1); }
  return ".." + p;
}
void report(const std::string& msg, bool err) { if (MainWindow* w = mw_active()) w->flash(msg, err); }
}  // namespace

// ===================================================================== modal prompts
bool dlg_confirm(const std::string& title, const std::string& msg, const std::string& ok, bool danger) {
  Metrics m = metrics();
  int w = 62 * m.ch, th = message_height(msg, w - 2 * m.pad, 16), h = m.pad * 3 + th + m.row + 2;
  Dialog d(w, h, title);
  add_message(m.pad, m.pad, w - 2 * m.pad, 16, msg, theme.text);
  Buttons b{w - m.pad, h - m.pad - m.row - 2};
  Btn* go = b.add(ok.c_str(), [&] { d.accepted = true; d.dismiss(); }, danger);
  Btn* cancel = b.add("Cancel", [&] { d.dismiss(); });
  (void)go;
  d.def = cancel;                          // always: Enter must never confirm by accident
  cancel->take_focus();
  return d.run_modal();
}

bool dlg_text(const std::string& title, const std::string& label, std::string& value) {
  Metrics m = metrics();
  int w = 60 * m.ch, h = m.pad * 3 + m.row * 3 + 6;
  Dialog d(w, h, title);
  new Label(m.pad, m.pad, w - 2 * m.pad, m.row, label, theme.dim);
  auto* in = new TextIn(m.pad, m.pad + m.row, w - 2 * m.pad, m.row);
  in->value(value.c_str()); in->insert_position(0, in->size());
  Buttons b{w - m.pad, h - m.pad - m.row - 2};
  d.def = b.add("OK", [&] { if (in->size()) { d.accepted = true; d.dismiss(); } });
  b.add("Cancel", [&] { d.dismiss(); });
  in->take_focus();
  bool r = d.run_modal();
  if (r) value = in->value();
  return r;
}

// ===================================================================== operations: log, conflicts
namespace {
std::vector<OpStatus>& log_() { static auto* v = new std::vector<OpStatus>; return *v; }
class OpsDialog; OpsDialog* ops_dlg = nullptr; void ops_dlg_refresh();

// Guarantees exactly one answer: whatever drops the last reference cancels the operation.
struct Reply {
  std::function<void(ConflictAnswer)> fn;
  void send(ConflictAnswer a) { if (fn) { auto f = std::move(fn); fn = nullptr; f(a); } }
  ~Reply() { send({Conflict::CancelAll, true}); }
};
struct Pending { ConflictInfo info; std::shared_ptr<Reply> reply; uint64_t op = 0; };
std::deque<Pending>& pending() { static auto* q = new std::deque<Pending>; return *q; }
class ConflictDialog; ConflictDialog* conflict_dlg = nullptr;
void next_conflict();

class ConflictDialog : public Dialog {
public:
  explicit ConflictDialog(Pending p) : Dialog(78 * metrics().ch, 10, "File conflict"), op_(p.op), reply_(std::move(p.reply)) {
    Metrics m = metrics();
    const ConflictInfo& c = p.info;
    bool both_dirs = c.src_entry.kind == Kind::Dir && c.dst_entry.kind == Kind::Dir, archive = c.src == c.dst;
    int iw = w() - 2 * m.pad, yy = m.pad;
    new Label(m.pad, yy, iw, m.row, (archive ? "The archive \"" : "\"") + basename_of(c.dst) + "\" already exists in", theme.heading); yy += m.row;
    new Label(m.pad, yy, iw, m.row, parent_dir(c.dst), theme.dim); yy += m.row + m.gap;
    auto side = [&](const char* head, const std::string& path, const Entry& e, const Entry& o) {
      new Label(m.pad, yy, 11 * m.ch, m.row, cap(head), theme.dim);
      new Label(m.pad + 11 * m.ch, yy, 12 * m.ch, m.row, e.is_dir() ? "DIR" : fmt_size(e.size), e.size > o.size ? theme.heading : theme.text);
      new Label(m.pad + 23 * m.ch, yy, 18 * m.ch, m.row, fmt_time(e.mtime), e.mtime > o.mtime ? theme.heading : theme.text);
      new Label(m.pad + 42 * m.ch, yy, 8 * m.ch, m.row, cap(e.mtime > o.mtime ? "NEWER" : e.mtime < o.mtime ? "OLDER" : "SAME"), e.mtime > o.mtime ? theme.good : theme.dim);
      new Label(m.pad + 50 * m.ch, yy, iw - 50 * m.ch, m.row, tail_of(path, iw - 50 * m.ch), theme.dim); yy += m.row;
    };
    side("EXISTING", parent_dir(c.dst), c.dst_entry, c.src_entry);
    if (!archive) side("INCOMING", parent_dir(c.src), c.src_entry, c.dst_entry);
    const std::string note = both_dirs ? "Merge keeps both contents. Replace moves the old folder to the trash and is refused if there is no trash here."
                                       : "Replace moves the old item to the trash. If there is no trash here it is overwritten and cannot be undone.";
    int nh = message_height(note, iw, 4); add_message(m.pad, yy, iw, 4, note, theme.dim); yy += nh + m.gap;
    all_ = new Toggle(m.pad, yy, 40 * m.ch, m.row, both_dirs ? "Apply to all folder conflicts" : "Apply to all file conflicts", false); yy += m.row + m.pad;
    Buttons b{w() - m.pad, yy};
    if (both_dirs) b.add("Merge", [this] { answer(Conflict::Merge); });
    b.add("Replace", [this] { answer(Conflict::Replace); }, true);
    b.add("Keep both", [this] { answer(Conflict::KeepBoth); });
    def = b.add("Skip", [this] { answer(Conflict::Skip); });
    b.add("Cancel", [this] { answer(Conflict::CancelAll); });
    size(w(), yy + m.row + 2 + m.pad);
    callback([](Fl_Widget* w, void*) { static_cast<ConflictDialog*>(w)->answer(Conflict::CancelAll); });
    def->take_focus();
  }
  ~ConflictDialog() override { if (conflict_dlg == this) conflict_dlg = nullptr; }
  void answer(Conflict c) {
    if (!reply_) return;
    auto r = std::move(reply_);
    r->send({c, all_->value() != 0});
    if (conflict_dlg == this) conflict_dlg = nullptr;
    dismiss();
    next_conflict();
  }
private:
  static std::string parent_dir(const std::string& p) { return tk::parent(p); }
  uint64_t op_; std::shared_ptr<Reply> reply_; Toggle* all_;
public:
  uint64_t op() const { return op_; }
};
void next_conflict() {
  if (conflict_dlg || pending().empty()) return;
  Pending p = std::move(pending().front()); pending().pop_front();
  conflict_dlg = new ConflictDialog(std::move(p));
  conflict_dlg->present();
}

// ConflictInfo does not name its operation, so find the waiting one that has no prompt yet.
uint64_t waiting_op(const ConflictInfo& c) {
  uint64_t first = 0;
  for (auto& o : ops_active()) {
    if (o.state != OpState::Waiting || (conflict_dlg && conflict_dlg->op() == o.id)) continue;
    if (std::any_of(pending().begin(), pending().end(), [&](const Pending& p) { return p.op == o.id; })) continue;
    if (o.current == c.src || o.current == c.dst) return o.id;
    if (!first) first = o.id;
  }
  return first;
}
void drop_conflicts_of(uint64_t op) {
  auto& q = pending();
  q.erase(std::remove_if(q.begin(), q.end(), [&](const Pending& p) { return p.op == op; }), q.end());
  if (conflict_dlg && conflict_dlg->op() == op) conflict_dlg->answer(Conflict::CancelAll);
}

const char* kind_name(OpKind k) {
  static const char* n[] = {"COPY", "MOVE", "LINK", "TRASH", "RESTORE", "DELETE", "EMPTY TRASH", "RENAME", "NEW FOLDER", "NEW FILE", "CHMOD", "COMPRESS", "EXTRACT"};
  return (size_t)k < std::size(n) ? n[(size_t)k] : "OP";
}
const char* state_name(OpState s) {
  static const char* n[] = {"QUEUED", "RUNNING", "PAUSED", "WAITING", "DONE", "FAILED", "CANCELLED"};
  return (size_t)s < std::size(n) ? n[(size_t)s] : "?";
}
double op_fraction(const OpStatus& s) {
  if (s.state == OpState::Done) return 1;
  if (s.bytes_total) return std::min(1.0, (double)s.bytes_done / (double)s.bytes_total);
  if (s.files_total) return std::min(1.0, (double)s.files_done / (double)s.files_total);
  return 0;
}
void on_progress(const OpStatus& s) {
  auto& l = log_();
  auto it = std::find_if(l.begin(), l.end(), [&](const OpStatus& o) { return o.id == s.id; });
  if (it == l.end()) l.push_back(s);
  else if (!op_live(*it)) return;          // a late report must not revive a finished one
  else *it = s;
  bool ended = !op_live(s);
  if (ended) {
    OpStatus& kept = it == l.end() ? l.back() : *it;
    kept.results.clear(); kept.results.shrink_to_fit();
    if (kept.errors.size() > 500) kept.errors.resize(500);
    size_t done = (size_t)std::count_if(l.begin(), l.end(), [](const OpStatus& o) { return !op_live(o); });
    for (auto i = l.begin(); i != l.end() && done > 30;) if (!op_live(*i)) { i = l.erase(i); --done; } else ++i;
    if (!s.errors.empty()) {
      std::string t = std::string(kind_name(s.kind)) + ": " + s.errors[0];
      if (s.errors.size() > 1) t += "  (+" + std::to_string(s.errors.size() - 1) + " more, Ctrl+Shift+O)";
      report(t, true);
    } else if (s.state == OpState::Failed) report(std::string(kind_name(s.kind)) + " failed", true);
    else if (s.state == OpState::Cancelled) report(std::string(kind_name(s.kind)) + " cancelled", false);
    drop_conflicts_of(s.id);
    if (!ops_running() && ops_active().empty()) conflicts_cancel_all();
  }
  mw_ops_changed(ended ? &s : nullptr);
  ops_dlg_refresh();
}
}  // namespace

const std::vector<OpStatus>& ops_log() { return log_(); }
bool op_live(const OpStatus& s) { return s.state != OpState::Done && s.state != OpState::Failed && s.state != OpState::Cancelled; }
size_t ops_running() { return (size_t)std::count_if(log_().begin(), log_().end(), op_live); }
std::string ops_summary() {
  const OpStatus* s = nullptr; size_t n = 0;
  for (auto& o : log_()) if (op_live(o)) { ++n; if (!s || (s->state != OpState::Running && o.state == OpState::Running)) s = &o; }
  if (!s) return "";
  char b[160];
  snprintf(b, sizeof b, "%s %d%%", kind_name(s->kind), (int)(op_fraction(*s) * 100));
  std::string r = b;
  if (s->state != OpState::Running) r += std::string(" ") + state_name(s->state);
  else if (s->bytes_per_sec > 1) r += " " + fmt_size((uint64_t)s->bytes_per_sec) + "/s";
  if (n > 1) r += " +" + std::to_string(n - 1);
  return r;
}
void conflicts_cancel_all() {
  auto q = std::move(pending()); pending().clear();
  q.clear();                               // Reply's destructor answers
  if (conflict_dlg) conflict_dlg->answer(Conflict::CancelAll);
}
void dialogs_install_op_hooks() {
  OpHooks h;
  h.progress = on_progress;
  h.conflict = [](ConflictInfo i, std::function<void(ConflictAnswer)> r) {
    auto rp = std::make_shared<Reply>(); rp->fn = std::move(r);
    if (MainWindow::all().empty()) return;  // shutting down: rp answers CancelAll
    uint64_t op = waiting_op(i);
    pending().push_back({std::move(i), std::move(rp), op});
    next_conflict();
  };
  ops_set_hooks(std::move(h));
}

// ===================================================================== operations window
namespace {
class OpsDialog : public Dialog {
public:
  OpsDialog() : Dialog(86 * metrics().ch, 24 * theme.row_h, "Operations") {
    Metrics m = metrics();
    int iw = w() - 2 * m.pad, by = h() - m.pad - m.row - 2, lh = (by - 2 * m.pad) * 3 / 5;
    list_ = new ListBox(m.pad, m.pad, iw, lh);
    errs_ = new ListBox(m.pad, m.pad * 2 + lh, iw, by - m.pad * 3 - lh);
    list_->draw_row = [this](int r, int x, int y, int w, int h, bool s) { row(r, x, y, w, h, s); };
    list_->on_select = [this](int) { refresh(); };
    errs_->draw_row = [this](int r, int x, int y, int w, int h, bool s) {
      const OpStatus* o = cur();
      if (!o) return;
      if (o->errors.empty()) draw_str(o->current.empty() ? "No errors" : o->current, x, y, w, h, theme.dim);
      else if (r < (int)o->errors.size()) draw_str(o->errors[(size_t)r], x, y, w, h, s ? theme.sel_fg : theme.bad);
    };
    Buttons b{w() - m.pad, by};
    def = b.add("Close", [this] { dismiss(); });
    b.add("Clear finished", [this] {
      auto& l = log_(); l.erase(std::remove_if(l.begin(), l.end(), [](const OpStatus& o) { return !op_live(o); }), l.end());
      refresh();
    });
    cancel_ = b.add("Cancel op", [this] { if (auto* o = cur()) op_cancel(o->id); }, true);
    pause_ = b.add("Pause", [this] { if (auto* o = cur()) op_pause(o->id, o->state != OpState::Paused); });
    resizable(list_); size_range(w() / 2, h() / 2);
    refresh();
    list_->take_focus();
  }
  ~OpsDialog() override { if (ops_dlg == this) ops_dlg = nullptr; }
  void refresh() {
    list_->set_count((int)log_().size());
    if (list_->selected() < 0 && !log_().empty()) list_->select((int)log_().size() - 1, false);
    const OpStatus* o = cur();
    errs_->set_count(o ? std::max<int>(1, (int)o->errors.size()) : 0);
    bool live = o && op_live(*o);
    live ? cancel_->activate() : cancel_->deactivate();
    live ? pause_->activate() : pause_->deactivate();
    pause_->copy_label(o && o->state == OpState::Paused ? "Resume" : "Pause");
    pause_->redraw();
  }
private:
  const OpStatus* cur() const { int i = list_->selected(); return i >= 0 && i < (int)log_().size() ? &log_()[(size_t)i] : nullptr; }
  void row(int r, int x, int y, int w, int h, bool s) {
    if (r >= (int)log_().size()) return;
    const OpStatus& o = log_()[(size_t)r]; int c = metrics().ch;
    Fl_Color st = o.state == OpState::Failed || !o.errors.empty() ? theme.bad : o.state == OpState::Done ? theme.good : theme.accent;
    draw_str(cap(state_name(o.state)), x, y, 10 * c, h, s ? theme.sel_fg : st);
    int bx = x + 10 * c, bw = 12 * c;
    line_box(bx, y + 4, bw, h - 8, theme.outline, 0);
    fl_color(st); fl_rectf(bx + 1, y + 5, (int)((bw - 2) * op_fraction(o)), h - 10);
    char p[64]; snprintf(p, sizeof p, "%3d%%", (int)(op_fraction(o) * 100));
    draw_str(p, bx + bw + c, y, 4 * c, h, s ? theme.sel_fg : theme.text);
    std::string right = o.bytes_total ? fmt_size(o.bytes_done) + "/" + fmt_size(o.bytes_total) : o.files_total ? std::to_string(o.files_done) + "/" + std::to_string(o.files_total) : "";
    if (op_live(o) && o.bytes_per_sec > 1 && o.bytes_total > o.bytes_done) {
      uint64_t eta = (uint64_t)((double)(o.bytes_total - o.bytes_done) / o.bytes_per_sec);
      snprintf(p, sizeof p, " %s/s %llu:%02llu", fmt_size((uint64_t)o.bytes_per_sec).c_str(), (unsigned long long)(eta / 60), (unsigned long long)(eta % 60));
      right += p;
    }
    int tx = bx + bw + 6 * c, rw = std::min(str_w(right), w / 2);
    draw_str(o.title.empty() ? kind_name(o.kind) : o.title, tx, y, x + w - rw - c - tx, h, s ? theme.sel_fg : theme.text);
    draw_str(right, x + w - rw, y, rw, h, s ? theme.sel_fg : theme.dim, Al::Right);
  }
  ListBox *list_, *errs_; Btn *pause_, *cancel_;
};
void ops_dlg_refresh() { if (ops_dlg) ops_dlg->refresh(); }
}  // namespace
void dlg_operations() {
  if (!ops_dlg) { ops_dlg = new OpsDialog; ops_dlg->present(); } else ops_dlg->show();
}

// ===================================================================== open with
namespace {
// Application list with a filter; shared by "Open with" and the properties tab.
class AppList : public Fl_Group {
public:
  AppList(int x, int y, int w, int h, const std::string& path, std::function<void()> activate) : Fl_Group(x, y, w, h) {
    Metrics m = metrics();
    box(FL_FLAT_BOX); color(theme.panel);
    filter_ = new TextIn(x, y, w, m.row - 2, [this] { narrow(); });
    list_ = new ListBox(x, y + m.row + m.gap, w, h - m.row - m.gap);
    list_->draw_row = [this](int r, int rx, int ry, int rw, int rh, bool s) {
      const App& a = apps_[(size_t)shown_[(size_t)r]]; int tag = 9 * metrics().ch;
      draw_str(a.name, rx, ry, rw - tag, rh, s ? theme.sel_fg : theme.text);
      if (a.is_default) draw_str("DEFAULT", rx + rw - tag, ry, tag, rh, s ? theme.sel_fg : theme.good, Al::Right);
    };
    list_->on_activate = [activate](int) { activate(); };
    end(); resizable(list_);
    load(path);
  }
  ~AppList() override { *alive_ = false; }
  void load(const std::string& path) {
    apps_for(path, [this, a = alive_](std::vector<App> v) { if (*a) { apps_ = std::move(v); narrow(); } });
  }
  std::string chosen() const { int i = list_->selected(); return i >= 0 && i < (int)shown_.size() ? apps_[(size_t)shown_[(size_t)i]].id : ""; }
  void focus_filter() { filter_->take_focus(); }
private:
  int handle(int e) override {               // arrows in the filter move the list
    if (e == FL_KEYBOARD && Fl::focus() == filter_ && (Fl::event_key() == FL_Down || Fl::event_key() == FL_Up) && list_->key(Fl::event_key())) return 1;
    return Fl_Group::handle(e);
  }
  void narrow() {
    shown_.clear(); std::string q = upper(filter_->value());
    for (size_t i = 0; i < apps_.size(); ++i) if (q.empty() || upper(apps_[i].name).find(q) != std::string::npos) shown_.push_back((int)i);
    list_->set_count((int)shown_.size()); list_->select(shown_.empty() ? -1 : 0);
  }
  std::vector<App> apps_; std::vector<int> shown_; TextIn* filter_; ListBox* list_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
Done report_error(const std::string& what) { return [what](std::string err) { if (!err.empty()) report(what + ": " + err, true); }; }
}  // namespace

void dlg_open_with(const std::vector<std::string>& paths) {
  if (paths.empty()) return;
  Metrics m = metrics();
  auto* d = new Dialog(56 * m.ch, 24 * theme.row_h, "Open with: " + names_of(paths));
  int by = d->h() - m.pad - m.row - 2;
  auto go = std::make_shared<std::function<void()>>();
  auto* apps = new AppList(m.pad, m.pad, d->w() - 2 * m.pad, by - 2 * m.pad - m.row, paths[0], [go] { if (*go) (*go)(); });
  auto* dflt = new Toggle(m.pad, by - m.pad - m.row + m.gap, d->w() - 2 * m.pad, m.row, "Always use for this file type", false);
  *go = [=] {
    std::string id = apps->chosen();
    if (id.empty()) return;
    if (dflt->value()) set_default_app(paths[0], id, report_error("Set default"));
    open_files(paths, id, report_error("Open"));
    d->dismiss();
  };
  Buttons b{d->w() - m.pad, by};
  d->def = b.add("Open", [go] { auto f = *go; f(); });
  b.add("Cancel", [d] { d->dismiss(); });
  d->resizable(apps);
  apps->focus_filter();
  d->present();
}

// ===================================================================== properties
namespace {
struct StatInfo { bool ok = false; struct stat st{}; std::string link, err; };

class PropertiesDialog : public Dialog {
public:
  explicit PropertiesDialog(std::vector<std::string> p) : Dialog(72 * metrics().ch, 22 * (theme.row_h + 6), "Properties: " + names_of(p)), paths_(std::move(p)) {
    Metrics m = metrics();
    int iw = w() - 2 * m.pad, top = m.pad + m.row + m.gap * 2, by = h() - m.pad - m.row - 2, gh = by - top - m.pad;
    tabs_ = new Pick(m.pad, m.pad, iw, m.row, {"GENERAL", "PERMISSIONS", "OPEN WITH", "CHECKSUMS"}, 0, [this](int i) { show_tab(i); }); tabs_->caps_ = true;
    for (auto& g : pages_) { g = new Fl_Group(m.pad, top, iw, gh); g->box(FL_FLAT_BOX); g->color(theme.panel); g->end(); g->hide(); }
    general(); permissions();
    begin();
    Buttons b{w() - m.pad, by};
    def = b.add("Close", [this] { dismiss(); });
    show_tab(0); tabs_->take_focus();
    load();
  }
  ~PropertiesDialog() override {
    if (size_job_) size_job_->flag = true;
    sum_stop_->flag = true;
  }
private:
  void show_tab(int i) {
    for (int k = 0; k < 4; ++k) k == i ? pages_[k]->show() : pages_[k]->hide();
    if (i == 2 && !pages_[2]->children()) open_with();
    if (i == 3 && !pages_[3]->children()) checksums();
    redraw();
  }
  void general() {
    Fl_Group* g = pages_[0]; g->begin();
    Form f(g->x(), g->y(), g->w(), 13);
    bool one = paths_.size() == 1;
    f.info(one ? "NAME" : "ITEMS", names_of(paths_));
    type_ = f.info("TYPE", one ? "..." : "Multiple items");
    f.info("LOCATION", tk::parent(paths_[0]));
    size_ = f.info("SIZE", "calculating...");
    inside_ = f.info("CONTENTS", "");
    if (one) {
      link_ = f.info("LINK TO", ""); mod_ = f.info("MODIFIED", ""); acc_ = f.info("ACCESSED", ""); chg_ = f.info("CHANGED", "");
      own_ = f.info("OWNER", ""); modes_ = f.info("MODE", ""); inode_ = f.info("INODE", "");
    }
    vol_ = f.info("VOLUME", "");
    err_ = new Label(f.x, f.y, f.w, f.m.row, "", theme.bad);
    g->end();
  }
  void load() {
    auto a = alive;
    size_job_ = tree_size(paths_, [this, a](TreeSize t, bool fin) {
      if (!*a) return;
      size_->set(fmt_size(t.bytes) + "  (" + count_of(t.bytes, "byte") + ")" + (fin ? "" : " ..."));
      inside_->set(count_of(t.files, "file") + ", " + count_of(t.dirs, "folder"));
    });
    disk_space(paths_[0], [this, a](Space s) { if (*a && s.total) vol_->set(fmt_size(s.free) + " free of " + fmt_size(s.total)); });
    if (paths_.size() == 1) mime_of(paths_[0], [this, a](std::string mime, std::string desc) { if (*a) type_->set(desc + "  (" + mime + ")"); });
    bg([this, a, p = paths_[0]] {
      StatInfo i;
      if (lstat(p.c_str(), &i.st) == 0) i.ok = true; else i.err = g_strerror(errno);
      if (i.ok && S_ISLNK(i.st.st_mode)) {
        char b[4096]; ssize_t n = readlink(p.c_str(), b, sizeof b); if (n > 0) i.link.assign(b, (size_t)n);
        struct stat t; if (stat(p.c_str(), &t) == 0) i.st.st_mode = t.st_mode; else i.link += "  (broken)";
      }
      post([this, a, i] { if (*a) loaded(i); });
    });
  }
  void loaded(const StatInfo& i) {
    if (!i.ok) { err_->set(i.err); return; }
    if (paths_.size() == 1) {
      link_->set(i.link.empty() ? "-" : i.link);
      mod_->set(fmt_time(i.st.st_mtime)); acc_->set(fmt_time(i.st.st_atime)); chg_->set(fmt_time(i.st.st_ctime));
      own_->set(owner_name(i.st.st_uid) + " : " + group_name(i.st.st_gid)); modes_->set(fmt_mode(i.st.st_mode));
      inode_->set(std::to_string(i.st.st_ino) + "   links " + std::to_string(i.st.st_nlink));
    }
    regular_ = S_ISREG(i.st.st_mode); mode_known_ = true;
    set_mode(i.st.st_mode & 07777);
    who_->set(owner_name(i.st.st_uid) + " : " + group_name(i.st.st_gid) + (paths_.size() > 1 ? "   (shown for the first item)" : ""));
    bool mine = i.st.st_uid == getuid() || getuid() == 0;
    mine ? apply_->activate() : apply_->deactivate();
    if (!mine) pmsg_->set("Only the owner can change permissions.", theme.dim);
  }
  void permissions() {
    Fl_Group* g = pages_[1]; g->begin();
    Form f(g->x(), g->y(), g->w(), 13);
    who_ = f.info("OWNER", "...");
    const char* names[] = {"OWNER", "GROUP", "OTHERS"}; const char* rwx[] = {"Read", "Write", "Execute"};
    for (int r = 0; r < 3; ++r) {
      f.label(names[r]);
      for (int c = 0; c < 3; ++c) bits_[r * 3 + c] = new Toggle(f.fx() + c * 13 * f.m.ch, f.y, 12 * f.m.ch, f.m.row, rwx[c], false, [this] { from_bits(); });
      f.next();
    }
    f.next(-f.m.row + f.m.gap);
    octal_ = f.input("OCTAL", "", [this] { from_octal(); });
    octal_->size(8 * f.m.ch, octal_->h()); octal_->maximum_size(4);
    rec_ = new Toggle(f.fx(), f.y, f.fw(), f.m.row, "Apply to everything inside folders", false); f.next();
    new Label(f.fx(), f.y, f.fw(), f.m.row, "Folders get Execute wherever Read is set;", theme.dim); f.next(-4);
    new Label(f.fx(), f.y, f.fw(), f.m.row, "files keep it only if they already had it.", theme.dim); f.next(f.m.gap);
    apply_ = new Btn(f.fx(), f.y, 12 * f.m.ch, f.m.row, "Apply", [this] { apply(); });
    apply_->deactivate(); f.next(f.m.gap);
    pmsg_ = new Label(f.x, f.y, f.w, f.m.row, "", theme.text);
    g->end();
  }
  void set_mode(uint32_t m) {
    mode_ = m;
    for (int i = 0; i < 9; ++i) { bits_[i]->value((m >> (8 - i)) & 1); bits_[i]->redraw(); }
    char b[8]; snprintf(b, sizeof b, "%03o", m); octal_->value(b);
  }
  void from_bits() { uint32_t m = mode_ & 07000; for (int i = 0; i < 9; ++i) if (bits_[i]->value()) m |= 1u << (8 - i); set_mode(m); }
  bool from_octal() {
    std::string s = octal_->value();
    bool ok = s.size() >= 3 && s.find_first_not_of("01234567") == std::string::npos;
    octal_->textcolor(ok ? theme.text : theme.bad); octal_->redraw();
    if (!ok) return false;
    mode_ = (uint32_t)strtoul(s.c_str(), nullptr, 8);
    for (int i = 0; i < 9; ++i) { bits_[i]->value((mode_ >> (8 - i)) & 1); bits_[i]->redraw(); }
    return true;
  }
  void apply() {
    if (!mode_known_ || !from_octal()) return;
    if (rec_->value() && !dlg_confirm("Change permissions", "Change the permissions of " + names_of(paths_) + " and everything inside?", "Change", true)) return;
    pmsg_->set("Applying...", theme.dim);
    op_chmod(paths_, mode_, rec_->value() != 0, [this, a = alive](const OpStatus& s) {
      if (*a) s.errors.empty() && s.state == OpState::Done ? pmsg_->set("Permissions changed.", theme.good) : pmsg_->set(s.errors.empty() ? "Not changed." : s.errors[0], theme.bad);
    });
  }
  void open_with() {
    Fl_Group* g = pages_[2]; Metrics m = metrics(); g->begin();
    int by = g->y() + g->h() - m.row;
    auto open = [this] { std::string id = apps_->chosen(); if (!id.empty()) open_files(paths_, id, report_error("Open")); };
    apps_ = new AppList(g->x(), g->y(), g->w(), g->h() - m.row - m.gap, paths_[0], open);
    Buttons b{g->x() + g->w(), by - 2};
    b.add("Open", open);
    b.add("Set as default", [this] {
      std::string id = apps_->chosen();
      if (!id.empty()) set_default_app(paths_[0], id, [this, a = alive](std::string e) { if (!*a) return; if (e.empty()) apps_->load(paths_[0]); else report("Set default: " + e, true); });
    });
    g->end();
  }
  void checksums() {
    Fl_Group* g = pages_[3]; g->begin();
    Form f(g->x(), g->y(), g->w(), 10);
    md5_ = f.input("MD5", ""); sha_ = f.input("SHA-256", "");
    md5_->readonly(1); sha_->readonly(1);
    cmp_ = f.input("COMPARE", "", [this] { compare(); });
    smsg_ = new Label(f.x, f.y, f.w, f.m.row, "", theme.dim); f.next(f.m.gap);
    sum_ = new Btn(f.fx(), f.y, 14 * f.m.ch, f.m.row, "Calculate", [this] { run_sums(); });
    if (paths_.size() != 1 || !regular_) { sum_->deactivate(); smsg_->set("Checksums are available for a single regular file."); }
    g->end();
  }
  void run_sums() {
    sum_->deactivate(); smsg_->set("Reading...", theme.dim);
    bg([this, a = alive, stop = sum_stop_, p = paths_[0]] {
      std::string m, s, err; int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
      struct stat st{};
      if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) err = fd < 0 ? g_strerror(errno) : "Not a regular file";
      else {
        GChecksum *cm = g_checksum_new(G_CHECKSUM_MD5), *cs = g_checksum_new(G_CHECKSUM_SHA256);
        std::vector<guchar> buf(1 << 18); uint64_t done = 0; gint64 last = g_get_monotonic_time();
        for (;;) {
          if (stop->flag) { err = "Cancelled"; break; }
          ssize_t n = read(fd, buf.data(), buf.size());
          if (n < 0 && errno == EINTR) continue;
          if (n < 0) { err = g_strerror(errno); break; }
          if (!n) break;
          g_checksum_update(cm, buf.data(), n); g_checksum_update(cs, buf.data(), n); done += (uint64_t)n;
          if (g_get_monotonic_time() - last > 200000) {
            last = g_get_monotonic_time(); int pc = st.st_size ? (int)(done * 100 / (uint64_t)st.st_size) : 0;
            post([this, a, pc] { if (*a) smsg_->set("Reading... " + std::to_string(pc) + "%"); });
          }
        }
        m = g_checksum_get_string(cm); s = g_checksum_get_string(cs);
        g_checksum_free(cm); g_checksum_free(cs);
      }
      if (fd >= 0) close(fd);
      post([this, a, m, s, err] {
        if (!*a) return;
        sum_->activate();
        if (!err.empty()) { smsg_->set(err, theme.bad); return; }
        md5_->value(m.c_str()); sha_->value(s.c_str()); smsg_->set(""); compare();
      });
    });
  }
  void compare() {
    std::string c; for (const char* p = cmp_->value(); *p; ++p) if (!isspace((unsigned char)*p)) c += (char)tolower(*p);
    if (c.empty() || !*sha_->value()) return;
    bool ok = c == md5_->value() || c == sha_->value();
    smsg_->set(ok ? "MATCH" : "DOES NOT MATCH", ok ? theme.good : theme.bad);
  }
  std::vector<std::string> paths_; Pick* tabs_; Fl_Group* pages_[4]{};
  Label *type_{}, *size_{}, *inside_{}, *link_{}, *mod_{}, *acc_{}, *chg_{}, *own_{}, *modes_{}, *inode_{}, *vol_{}, *err_{}, *who_{}, *pmsg_{}, *smsg_{};
  Toggle *bits_[9]{}, *rec_{}; TextIn *octal_{}, *md5_{}, *sha_{}, *cmp_{}; Btn *apply_{}, *sum_{}; AppList* apps_{};
  uint32_t mode_ = 0; bool mode_known_ = false, regular_ = false;
  CancelPtr size_job_, sum_stop_ = std::make_shared<Cancel>();
};
}  // namespace
void dlg_properties(const std::vector<std::string>& paths) { if (!paths.empty()) (new PropertiesDialog(paths))->present(); }

// ===================================================================== batch rename
namespace {
class RenameDialog : public Dialog {
public:
  explicit RenameDialog(std::vector<std::string> p) : Dialog(92 * metrics().ch, 30 * theme.row_h + 60, "Rename " + count_of(p.size(), "item")), paths_(std::move(p)) {
    Metrics m = metrics();
    auto ch = [this] { update(); };
    Form f(m.pad, m.pad, w() - 2 * m.pad, 11);
    find_ = f.input("FIND", "", ch); repl_ = f.input("REPLACE", "", ch);
    regex_ = new Toggle(f.fx(), f.y, 12 * m.ch, m.row, "Regex", false, ch);
    icase_ = new Toggle(f.fx() + 13 * m.ch, f.y, 16 * m.ch, m.row, "Ignore case", false, ch);
    ext_ = new Toggle(f.fx() + 30 * m.ch, f.y, 24 * m.ch, m.row, "Include extension", false, ch);
    f.next(m.gap);
    f.label("CASE");
    case_ = new Pick(f.fx(), f.y, f.fw(), m.row, {"KEEP", "lower", "UPPER", "Title"}, 0, [this](int) { update(); }); f.next(m.gap);
    tmpl_ = f.input("TEMPLATE", "[N][E]", ch);
    f.label("COUNTER");
    auto small = [&](int c, const char* l, const char* v) {
      new Label(f.fx() + c * m.ch, f.y, 7 * m.ch, m.row, l, theme.dim);
      auto* i = new TextIn(f.fx() + (c + 7) * m.ch, f.y + 1, 7 * m.ch, m.row - 2, ch); i->type(FL_INT_INPUT); i->value(v); return i;
    };
    start_ = small(0, "start", "1"); step_ = small(16, "step", "1"); digits_ = small(32, "digits", "2"); f.next();
    new Label(f.fx(), f.y, f.fw(), m.row, "[N] name  [E] .ext  [C] counter  [D] date modified  [P] folder", theme.dim); f.next(m.gap);
    int by = h() - m.pad - m.row - 2;
    list_ = new ListBox(m.pad, f.y, w() - 2 * m.pad, by - f.y - m.pad);
    list_->draw_row = [this](int r, int x, int y, int w, int h, bool s) {
      const Row& o = rows_[(size_t)r]; int ww = o.warn.empty() ? 0 : std::min(w / 3, str_w(o.warn) + 8), half = (w - ww) / 2;
      draw_str(o.old_name, x, y, half - 20, h, s ? theme.sel_fg : theme.dim);
      draw_str(">", half + x - 14, y, 12, h, theme.faint);
      draw_str(o.new_name, x + half, y, half - 4, h, !o.warn.empty() ? theme.bad : s ? theme.sel_fg : o.new_name != o.old_name ? theme.heading : s ? theme.sel_fg : theme.text);
      if (ww) draw_str(o.warn, x + w - ww, y, ww, h, theme.bad, Al::Right);
    };
    msg_ = new Label(m.pad, by, w() / 2, m.row, "", theme.dim);
    Buttons b{w() - m.pad, by};
    def = go_ = b.add("Rename", [this] { commit(); });
    b.add("Cancel", [this] { dismiss(); });
    resizable(list_); size_range(w() * 2 / 3, h() * 2 / 3);
    rows_.resize(paths_.size());
    for (size_t i = 0; i < paths_.size(); ++i) { rows_[i].old_name = basename_of(paths_[i]); rows_[i].dir = tk::parent(paths_[i]); }
    list_->set_count((int)rows_.size());
    // Names already in the folders, for collision warnings; also tells which items are folders.
    std::set<std::string> dirs; for (auto& r : rows_) dirs.insert(r.dir);
    for (auto& d : dirs) list_dir(d, [this, a = alive, d](Entries es, std::string) {
      if (!*a || !es) return;
      std::map<std::string, size_t> mine; for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].dir == d) mine[rows_[i].old_name] = i;
      for (auto& e : *es) { auto it = mine.find(e.name); if (it == mine.end()) taken_.insert(join(d, e.name)); else { rows_[it->second].is_dir = e.kind == Kind::Dir; rows_[it->second].mtime = e.mtime; } }
      update();
    });
    update(); find_->take_focus();
  }
private:
  struct Row { std::string old_name, new_name, dir, warn; bool is_dir = false; int64_t mtime = 0; };
  static void split_ext(const Row& r, std::string& n, std::string& e) {
    n = r.old_name; e.clear();
    if (r.is_dir) return;
    size_t dot = n.rfind('.');
    if (dot == std::string::npos || dot == 0) return;
    if (dot > 4 && n.compare(dot - 4, 4, ".tar") == 0) dot -= 4;
    e = n.substr(dot); n.resize(dot);
  }
  static std::string recase(const std::string& s, int how) {
    if (!how || !g_utf8_validate(s.c_str(), (gssize)s.size(), nullptr)) return s;
    std::string out; bool start = true;
    for (const char* p = s.c_str(); *p; p = g_utf8_next_char(p)) {
      gunichar c = g_utf8_get_char(p); char b[6];
      gunichar n = how == 1 ? g_unichar_tolower(c) : how == 2 || start ? g_unichar_toupper(c) : g_unichar_tolower(c);
      out.append(b, (size_t)g_unichar_to_utf8(n, b)); start = !g_unichar_isalnum(c) && c != '\'';
    }
    return out;
  }
  void update() {
    std::string find = find_->value(), repl = repl_->value(), tmpl = tmpl_->value(), problem;
    GRegex* re = nullptr;
    if (!find.empty()) {
      GError* e = nullptr; gchar* pat = regex_->value() ? g_strdup(find.c_str()) : g_regex_escape_string(find.c_str(), -1);
      re = g_regex_new(pat, icase_->value() ? G_REGEX_CASELESS : (GRegexCompileFlags)0, (GRegexMatchFlags)0, &e);
      g_free(pat);
      if (!re) { problem = std::string("Bad pattern: ") + (e ? e->message : ""); g_clear_error(&e); }
    }
    long start = atol(start_->value()), step = atol(step_->value()); int digits = std::max(1, std::min(12, atoi(digits_->value())));
    std::map<std::string, int> seen; size_t changed = 0, bad = 0;
    for (size_t i = 0; i < rows_.size(); ++i) {
      Row& r = rows_[i]; std::string n, e; r.warn.clear();
      split_ext(r, n, e);
      if (ext_->value()) { n += e; e.clear(); }
      if (re) {
        if (!g_utf8_validate(n.c_str(), (gssize)n.size(), nullptr)) r.warn = "NOT UTF-8";
        else {
          GError* err = nullptr;
          gchar* o = regex_->value() ? g_regex_replace(re, n.c_str(), (gssize)n.size(), 0, repl.c_str(), (GRegexMatchFlags)0, &err)
                                     : g_regex_replace_literal(re, n.c_str(), (gssize)n.size(), 0, repl.c_str(), (GRegexMatchFlags)0, &err);
          if (o) n = o; else if (problem.empty()) problem = std::string("Bad replacement: ") + (err ? err->message : "");
          g_free(o); g_clear_error(&err);
        }
      }
      n = recase(n, case_->value());
      std::string out;
      for (size_t k = 0; k < tmpl.size(); ++k) {
        if (tmpl[k] == '[' && k + 2 < tmpl.size() && tmpl[k + 2] == ']') {
          char c = (char)toupper(tmpl[k + 1]); bool used = true; char b[64];
          if (c == 'N') out += n;
          else if (c == 'E') out += e;
          else if (c == 'C') { snprintf(b, sizeof b, "%0*ld", digits, start + step * (long)i); out += b; }
          else if (c == 'P') out += basename_of(r.dir);
          else if (c == 'D') { time_t t = (time_t)r.mtime; struct tm tm; localtime_r(&t, &tm); strftime(b, sizeof b, "%Y-%m-%d", &tm); out += b; }
          else used = false;
          if (used) { k += 2; continue; }
        }
        out += tmpl[k];
      }
      r.new_name = out;
      if (out.empty() || out == "." || out == "..") r.warn = "EMPTY NAME";
      else if (out.find('/') != std::string::npos) r.warn = "HAS /";
      else if (out.size() > 255) r.warn = "TOO LONG";
      else if (taken_.count(join(r.dir, out))) r.warn = "EXISTS";
      ++seen[join(r.dir, out)];
      changed += out != r.old_name;
    }
    if (re) g_regex_unref(re);
    for (auto& r : rows_) { if (r.warn.empty() && seen[join(r.dir, r.new_name)] > 1) r.warn = "DUPLICATE"; bad += !r.warn.empty(); }
    if (!problem.empty()) msg_->set(problem, theme.bad);
    else if (bad) msg_->set(count_of(bad, "problem"), theme.bad);
    else msg_->set(count_of(changed, "name") + " will change", changed ? theme.heading : theme.dim);
    problem.empty() && !bad && changed ? go_->activate() : go_->deactivate();
    list_->redraw();
  }
  void commit() {
    update();
    if (!go_->active()) return;
    std::vector<std::pair<std::string, std::string>> v;
    for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].new_name != rows_[i].old_name) v.emplace_back(paths_[i], rows_[i].new_name);
    op_rename(std::move(v), select_when_done(mw_active(), rows_[0].dir));
    dismiss();
  }
  std::vector<std::string> paths_; std::vector<Row> rows_; std::set<std::string> taken_;
  TextIn *find_, *repl_, *tmpl_, *start_, *step_, *digits_; Toggle *regex_, *icase_, *ext_; Pick* case_; ListBox* list_ = nullptr; Label* msg_ = nullptr; Btn* go_ = nullptr;
};
}  // namespace
void dlg_bulk_rename(const std::vector<std::string>& paths) { if (!paths.empty()) (new RenameDialog(paths))->present(); }

// ===================================================================== compress
void dlg_compress(const std::vector<std::string>& paths, const std::string& dir) {
  if (paths.empty()) return;
  static const std::vector<std::string> ext = {".zip", ".tar.gz", ".tar.xz", ".tar.zst", ".7z"};
  Metrics m = metrics();
  auto* d = new Dialog(64 * m.ch, m.pad * 3 + m.row * 5 + m.gap * 3, "Compress " + names_of(paths));
  Form f(m.pad, m.pad, d->w() - 2 * m.pad, 10);
  std::string base = paths.size() == 1 ? basename_of(paths[0]) : basename_of(dir);
  if (base.empty() || base == "/") base = "archive";
  auto* name = f.input("NAME", base);
  f.label("FORMAT");
  int cur = atoi(cfg("compress.format", "0").c_str());
  auto* fmt = new Pick(f.fx(), f.y, f.fw(), m.row, ext, cur >= 0 && cur < 5 ? cur : 0, {}); f.next(m.gap);
  auto* msg = new Label(f.x, f.y, f.w, m.row, "", theme.bad);
  Buttons b{d->w() - m.pad, d->h() - m.pad - m.row - 2};
  d->def = b.add("Compress", [=] {         // an existing archive raises the conflict prompt
    std::string n = name->value();
    if (n.empty() || n.find('/') != std::string::npos) { msg->set("Enter a name without /"); return; }
    n += ext[(size_t)fmt->value()];
    cfg_set("compress.format", std::to_string(fmt->value()));
    op_compress(paths, join(dir, n), select_when_done(mw_active(), dir));
    d->dismiss();
  });
  b.add("Cancel", [d] { d->dismiss(); });
  name->insert_position(0, name->size()); name->take_focus();
  d->present();
}

// ===================================================================== connect to server
void ask_credentials(const std::string& msg, const std::string& user, std::function<void(Credentials)> reply) {
  struct Cred : Dialog {                   // replies exactly once, also when closed or destroyed
    using Dialog::Dialog;
    std::function<void(Credentials)> r;
    void send(const Credentials& c) { if (r) { auto f = std::move(r); r = nullptr; f(c); } }
    ~Cred() override { send({}); }
  };
  Metrics m = metrics();
  // Core sends yes/no questions (an unknown host key, say) through the same callback.
  bool question = msg.find("OK means:") != std::string::npos;
  int w = (question ? 76 : 60) * m.ch, max_lines = question ? 20 : 10, mh = message_height(msg, w - 2 * m.pad, max_lines);
  auto* d = new Cred(w, m.pad * 3 + mh + (question ? m.row + 2 : m.row * 5 + m.gap * 5), question ? "Confirm connection" : "Authentication");
  d->r = std::move(reply);
  add_message(m.pad, m.pad, w - 2 * m.pad, max_lines, msg, theme.heading);
  d->callback([](Fl_Widget* w, void*) { static_cast<Cred*>(w)->send({}); static_cast<Cred*>(w)->dismiss(); });
  if (question) {
    Buttons b{w - m.pad, d->h() - m.pad - m.row - 2};
    b.add("OK", [d] { Credentials c; c.ok = true; d->send(c); d->dismiss(); }, true);
    d->def = b.add("Cancel", [d] { d->send({}); d->dismiss(); });
    d->def->take_focus();
    d->present();
    return;
  }
  Form f(m.pad, m.pad + mh + m.gap, w - 2 * m.pad, 11);
  auto* u = f.input("USER", user); auto* dom = f.input("DOMAIN", "");
  f.label("PASSWORD");
  auto* pw = new Fl_Secret_Input(f.fx(), f.y + 1, f.fw(), m.row - 2); style_input(*pw); f.next(m.gap);
  auto* anon = new Toggle(f.fx(), f.y, f.fw(), m.row, "Connect anonymously", false);
  Buttons b{w - m.pad, d->h() - m.pad - m.row - 2};
  d->def = b.add("Connect", [=] {
    Credentials c; c.ok = true; c.user = u->value(); c.domain = dom->value(); c.password = pw->value(); c.anonymous = anon->value() != 0;
    d->send(c); d->dismiss();
  });
  b.add("Cancel", [d] { d->send({}); d->dismiss(); });
  user.empty() ? (void)u->take_focus() : (void)pw->take_focus();
  d->present();
}

static std::string strip_password(const std::string& uri) {
  size_t s = uri.find("://"); if (s == std::string::npos) return uri;
  s += 3; size_t end = uri.find('/', s), at = uri.rfind('@', end == std::string::npos ? uri.size() : end);
  if (at == std::string::npos || at < s) return uri;
  size_t colon = uri.find(':', s);
  return colon != std::string::npos && colon < at ? uri.substr(0, colon) + uri.substr(at) : uri;
}

void connect_to(MainWindow& w, const std::string& uri) {
  w.flash("Connecting to " + strip_password(uri) + " ...");
  auto ref = weak_ref(&w);
  mount_uri(uri, ask_credentials, [ref, uri](std::string path, std::string err) {
    MainWindow* w = ref();
    if (!err.empty()) { if (w) w->flash(err, true); return; }
    std::string clean = strip_password(uri), old = cfg("servers", ""), next = clean; int n = 1; size_t i = 0;
    while (i < old.size() && n < 10) {
      size_t e = old.find(' ', i); if (e == std::string::npos) e = old.size();
      std::string one = old.substr(i, e - i); if (!one.empty() && one != clean) { next += " " + one; ++n; }
      i = e + 1;
    }
    if (clean.find(' ') == std::string::npos) cfg_set("servers", next);
    if (w) { w->flash("Connected"); w->view().go(path); }
  });
}

void dlg_connect(MainWindow& win) {
  Metrics m = metrics();
  auto* d = new Dialog(64 * m.ch, 18 * theme.row_h, "Connect to server");
  Form f(m.pad, m.pad, d->w() - 2 * m.pad, 10);
  auto* in = f.input("ADDRESS", "");
  new Label(f.x, f.y, f.w, m.row, "sftp://host/path  smb://host/share  ftp://  dav://", theme.dim); f.next();
  auto recent = std::make_shared<std::vector<std::string>>();
  std::string s = cfg("servers", ""); size_t i = 0;
  while (i < s.size()) { size_t e = s.find(' ', i); if (e == std::string::npos) e = s.size(); if (e > i) recent->push_back(s.substr(i, e - i)); i = e + 1; }
  int by = d->h() - m.pad - m.row - 2;
  auto* msg = new Label(m.pad, by, d->w() / 2, m.row, "", theme.bad);
  auto* list = new ListBox(m.pad, f.y, f.w, by - f.y - m.pad);
  list->draw_row = [recent](int r, int x, int y, int w, int h, bool sel) { draw_str((*recent)[(size_t)r], x, y, w, h, sel ? theme.sel_fg : theme.text); };
  list->set_count((int)recent->size());
  auto ref = weak_ref(&win);
  auto go = [=] {
    std::string uri = in->value();
    if (!is_remote_uri(uri)) { msg->set("Enter an address like sftp://host"); return; }
    if (MainWindow* w = ref()) connect_to(*w, uri);
    d->dismiss();
  };
  list->on_select = [=](int r) { if (r >= 0) in->value((*recent)[(size_t)r].c_str()); };
  list->on_activate = [=](int) { go(); };
  Buttons b{d->w() - m.pad, by};
  d->def = b.add("Connect", go);
  b.add("Cancel", [d] { d->dismiss(); });
  d->resizable(list);
  in->take_focus();
  d->present();
}

// ===================================================================== shortcuts
// Moving through the list restyles the whole app at once; Cancel, Escape and closing put the old theme back.
void dlg_themes() {
  static Dialog* open = nullptr;
  if (open) { open->show(); return; }
  Metrics m = metrics();
  auto all = std::make_shared<std::vector<ThemeInfo>>(theme_list());
  auto sw = std::make_shared<std::vector<std::vector<Fl_Color>>>();
  for (auto& t : *all) sw->push_back(theme_swatch(t.id));
  const int rows = std::clamp((int)all->size(), 8, 16), w = std::max(54 * m.ch, 400), lh = rows * theme.row_h + 2;
  auto* d = new Dialog(w, m.pad * 4 + lh + m.row * 3 + 4, "Theme");
  open = d;
  auto keep = std::make_shared<bool>(false);
  auto* list = new ListBox(m.pad, m.pad, w - 2 * m.pad, lh);
  list->draw_row = [all, sw](int r, int x, int y, int w, int h, bool s) {
    const ThemeInfo& t = (*all)[(size_t)r];
    draw_str(t.name, x + 2, y, w / 2, h, s ? theme.sel_fg : theme.text);
    draw_str(std::string(t.light ? "Light" : "Dark") + (t.user ? ", yours" : ""), x + w / 2, y, w / 4, h, s ? theme.sel_fg : theme.dim);
    const int b = h - 6; int bx = x + w - (int)(*sw)[(size_t)r].size() * b - 4;
    for (Fl_Color c : (*sw)[(size_t)r]) { fl_color(c); fl_rectf(bx, y + 3, b, b); bx += b; }
    line_box(x + w - (int)(*sw)[(size_t)r].size() * b - 5, y + 2, (int)(*sw)[(size_t)r].size() * b + 2, b + 2, s ? theme.sel_fg : theme.outline, 0);
  };
  int y = m.pad * 2 + lh;
  auto* follow = new Toggle(m.pad, y, w - 2 * m.pad, m.row, "Follow the system's light or dark setting", theme_mode() == "system");
  y += m.row;
  new Label(m.pad + 2, y, w - 2 * m.pad, m.row, "Light and dark each remember their own theme.", theme.dim);
  list->set_count((int)all->size());
  for (size_t i = 0; i < all->size(); ++i) if ((*all)[i].id == theme_current()) list->select((int)i, false);
  list->on_select = [all](int i) { if (i >= 0) theme_preview((*all)[(size_t)i].id); };
  auto use = [=] {
    const int i = list->selected();
    *keep = true;
    if (i >= 0) theme_set((*all)[(size_t)i].id);
    // Following the system keeps this theme for its own side, then shows whichever side the system wants.
    if (follow->value()) theme_mode_set("system"); else if (theme_mode() == "system") theme_mode_set(theme.light ? "light" : "dark");
    open = nullptr; d->dismiss();
  };
  d->on_dismiss = [=] { if (!*keep) { open = nullptr; theme_restore(); } };
  list->on_activate = [use](int) { use(); };
  Buttons b{w - m.pad, d->h() - m.pad - m.row - 2};
  d->def = b.add("Use theme", use);
  b.add("Cancel", [d] { d->dismiss(); });
  list->take_focus();
  d->present();
}

namespace {
class FontSample : public Fl_Widget {
public:
  FontSample(int x, int y, int w, int h) : Fl_Widget(x, y, w, h) {}
  bool mono = false;
private:
  void draw() override {
    fill_box(x(), y(), w(), h(), theme.bg); line_box(x(), y(), w(), h(), theme.outline);
    fl_push_clip(x() + 4, y() + 1, w() - 8, h() - 2);
    fl_font(mono ? theme.mono_font : theme.font, theme.size); fl_color(theme.text);
    const char* lines[] = {"The quick brown fox jumps over the lazy dog", "0123456789  Il1 O0  {}[]()  2026-12-17 14:05"};
    const int lh = h() / 2;
    for (int i = 0; i < 2; ++i) fl_draw(lines[i], x() + 6, y() + i * lh + (lh + fl_height()) / 2 - fl_descent());
    fl_pop_clip();
  }
};
class FilterIn : public TextIn {           // arrows move through the list while typing
public:
  FilterIn(ListBox* l, std::function<void()> f) : TextIn(0, 0, 10, 10, std::move(f)), list_(l) {}
private:
  int handle(int e) override {
    if (e == FL_KEYBOARD) for (int k : {FL_Up, FL_Down, FL_Page_Up, FL_Page_Down}) if (Fl::event_key() == k) return list_->key(k), 1;
    return TextIn::handle(e);
  }
  ListBox* list_;
};
}
// Like the theme picker: every choice shows in all windows at once, and anything but "Use font" puts the old one back.
void dlg_fonts() {
  static Dialog* open = nullptr;
  if (open) { open->show(); return; }
  struct State { Fonts now = fonts_current(); std::vector<std::string> all[2], shown; bool mono = theme.mono, kept = false, filling = false; };
  auto st = std::make_shared<State>();
  st->all[0] = font_families(false); st->all[1] = font_families(true);
  auto* d = new Dialog(400, 400, "Font");
  open = d;
  auto* kind = new Pick(0, 0, 10, 10, {"Interface", "Monospace"}, st->mono, {});
  auto* list = new ListBox(0, 0, 10, 10);
  auto* filter = new FilterIn(list, {});
  auto* find = new Label(0, 0, 10, 10, "Find", theme.dim);
  auto* sample = new FontSample(0, 0, 10, 10);
  auto* note = new Label(0, 0, 10, 10, "", theme.dim);
  auto* size_l = new Label(0, 0, 10, 10, "Size", theme.dim);
  auto* size_n = new Label(0, 0, 10, 10, "", theme.text, Al::Center);
  auto* less = new Btn(0, 0, 10, 10, "-", {});
  auto* more = new Btn(0, 0, 10, 10, "+", {});
  auto* cancel = new Btn(0, 0, 10, 10, "Cancel", [d] { d->dismiss(); });
  auto* use = new Btn(0, 0, 10, 10, "Use font", {});
  d->def = use; d->resizable(list);

  auto arrange = [=] {                     // the dialog itself changes font, so everything is placed again
    const Metrics m = metrics();
    const int w = 34 * theme.size, lh = 12 * theme.row_h + 2, x = m.pad, in = w - 2 * m.pad, bh = m.row + 2;
    d->size(w, 12 + m.pad + m.row * 4 + theme.row_h * 2 + 8 + lh + bh + m.gap * 6);
    // Fixed places, so the buttons stay under the pointer while the text grows.
    size_l->resize(12, 12, 60, m.row); less->resize(76, 12, 32, m.row); size_n->resize(112, 12, 40, m.row); more->resize(156, 12, 32, m.row);
    int y = 12 + m.row + m.gap;
    kind->resize(x, y, in, m.row); y += m.row + m.gap;
    const int fl = str_w("Find") + m.gap * 2;
    find->resize(x, y, fl, m.row); filter->resize(x + fl, y, in - fl, m.row); style_input(*filter); y += m.row + m.gap;
    list->resize(x, y, in, lh); y += lh + m.gap;
    sample->resize(x, y, in, theme.row_h * 2 + 8); y += theme.row_h * 2 + 8 + m.gap;
    note->resize(x, y, in, m.row); y += m.row + m.gap;
    int r = w - m.pad;
    for (Btn* b : {use, cancel}) { const int bw = std::max(9 * m.ch, str_w(b->label()) + 3 * m.ch); r -= bw; b->resize(r, y, bw, bh); r -= m.gap; }
    d->init_sizes(); d->redraw();
  };
  auto show_now = [=] {
    fonts_preview(st->now);
    size_n->set(std::to_string(theme.size));
    sample->mono = st->mono;
    note->set(!st->mono && theme.mono ? "This theme uses the monospace font everywhere." : st->mono && !theme.mono ? "Used for file previews and monospace themes." : "");
    arrange();
  };
  auto fill = [=] {                        // row 0 is always "Automatic"
    const std::string& cur = st->mono ? st->now.mono : st->now.ui;
    const std::string want = upper(filter->value());
    st->shown.assign(1, "");
    int at = cur.empty() ? 0 : -1;
    for (auto& f : st->all[st->mono]) if (want.empty() || upper(f).find(want) != std::string::npos) { if (!strcasecmp(f.c_str(), cur.c_str())) at = (int)st->shown.size(); st->shown.push_back(f); }
    st->filling = true;                    // narrowing the list must not change the font
    list->select(-1, false); list->set_count((int)st->shown.size()); if (at >= 0) list->select(at, false);
    st->filling = false; list->redraw();
  };
  list->draw_row = [st](int r, int x, int y, int w, int h, bool s) {
    const std::string& f = st->shown[(size_t)r];
    draw_str(f.empty() ? "Automatic (" + fonts_automatic(st->mono) + ")" : f, x + 2, y, w - 4, h, s ? theme.sel_fg : f.empty() ? theme.dim : theme.text);
  };
  list->on_select = [=](int i) { if (i < 0 || st->filling) return; (st->mono ? st->now.mono : st->now.ui) = st->shown[(size_t)i]; show_now(); };
  filter->changed = fill;
  auto resize = [=](int by) { st->now.size = std::clamp(theme.size + by, 9, 24); show_now(); };
  less->fn = [=] { resize(-1); }; more->fn = [=] { resize(1); };
  use->fn = [=] { st->kept = true; open = nullptr; st->now.size = theme.size; fonts_set(st->now); d->dismiss(); };
  list->on_activate = [use](int) { use->fn(); };
  d->on_dismiss = [=] { if (!st->kept) { open = nullptr; fonts_restore(); } };
  kind->on_change([=](int i) { st->mono = i == 1; filter->value(""); fill(); show_now(); });
  show_now(); fill();
  filter->take_focus();
  d->present();
}

void dlg_shortcuts() {
  Metrics m = metrics();
  auto* d = new Dialog(72 * m.ch, 34 * theme.row_h, "Shortcuts");
  struct R { const Action* a; const char* head; };
  auto rows = std::make_shared<std::vector<R>>();
  int by = d->h() - m.pad - m.row - 2;
  auto* list = new ListBox(m.pad, m.pad * 2 + m.row, d->w() - 2 * m.pad, by - m.pad * 3 - m.row);
  auto* q = new TextIn(m.pad, m.pad, d->w() - 2 * m.pad, m.row);
  list->draw_row = [rows](int r, int x, int y, int w, int h, bool s) {
    const R& o = (*rows)[(size_t)r];
    if (o.head) { draw_str(theme.caps ? upper(o.head) : o.head, x, y, w, h, theme.heading); return; }
    draw_str(o.a->label, x + 14, y, w / 2, h, s ? theme.sel_fg : theme.text);
    draw_str(o.a->keys, x + w / 2 + 14, y, w / 2 - 14, h, s ? theme.sel_fg : theme.dim);
  };
  auto fill = [=] {
    rows->clear(); std::string f = upper(q->value()); const char* cat = nullptr;
    for (auto& a : actions()) {
      if (!a.keys || !*a.keys) continue;
      if (!f.empty() && upper(std::string(a.label) + " " + a.keys).find(f) == std::string::npos) continue;
      if (!cat || strcmp(cat, a.category)) rows->push_back({nullptr, cat = a.category});
      rows->push_back({&a, nullptr});
    }
    list->set_count((int)rows->size());
  };
  q->changed = fill; fill();
  Buttons b{d->w() - m.pad, by};
  d->def = b.add("Close", [d] { d->dismiss(); });
  d->resizable(list);
  q->take_focus();
  d->present();
}
}  // namespace tk::ui

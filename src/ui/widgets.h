// Form widgets and layout helpers shared by the dialogs.
#pragma once
#include "dialogs_private.h"
#include <FL/fl_draw.H>
#include <algorithm>
#include <cstring>

namespace tk::ui {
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

inline std::string names_of(const std::vector<std::string>& p) {
  return p.size() == 1 ? basename_of(p[0]) : count_of(p.size(), "item");
}
// Shows all of msg: a label when it fits in max_lines, otherwise a scrolling list. Returns the height used.
inline int message_height(const std::string& msg, int w, int max_lines) { return std::min<int>(max_lines, (int)wrap_text(msg, w).size()) * theme.row_h + 4; }
inline void add_message(int x, int y, int w, int max_lines, const std::string& msg, Fl_Color c) {
  if ((int)wrap_text(msg, w).size() <= max_lines) { (new Label(x, y, w, message_height(msg, w, max_lines), msg, c))->wrap(true); return; }
  auto lines = std::make_shared<std::vector<std::string>>(wrap_text(msg, w - 24));
  auto* l = new ListBox(x, y, w, message_height(msg, w, max_lines));
  l->draw_row = [lines, c](int r, int rx, int ry, int rw, int rh, bool) { draw_str((*lines)[(size_t)r], rx, ry, rw, rh, c); };
  l->set_count((int)lines->size());
}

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

// The end of a path says more than its start; home is shown as ~.
inline std::string tail_of(std::string p, int w) {
  std::string h = home_dir();
  if (p == h || p.rfind(h + "/", 0) == 0) p = "~" + p.substr(h.size());
  p = to_utf8_display(p);
  if (str_w(p) <= w) return p;
  while (!p.empty() && str_w(".." + p) > w) { p.erase(0, 1); while (!p.empty() && ((unsigned char)p[0] & 0xC0) == 0x80) p.erase(0, 1); }
  return ".." + p;
}
inline void report(const std::string& msg, bool err) { if (MainWindow* w = mw_active()) w->flash(msg, err); }
inline Done report_error(const std::string& what) { return [what](std::string err) { if (!err.empty()) report(what + ": " + err, true); }; }
}

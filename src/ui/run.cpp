// Execute, Execute with, and the commands that run each type of file.
#include "widgets.h"
#include <FL/fl_draw.H>
#include <algorithm>

namespace tk::ui {
namespace {
std::vector<RunRule>& rules() { static auto* v = new std::vector<RunRule>; return *v; }
std::vector<std::string> words(const std::string& s) {
  std::vector<std::string> v; std::string w;
  for (char c : s + " ") if (strchr(" ,;", c)) { while (!w.empty() && (w[0] == '.' || w[0] == '*')) w.erase(0, 1); if (!w.empty()) v.push_back(w); w.clear(); } else w += (char)tolower((unsigned char)c);
  return v;
}
std::string joined(const std::vector<std::string>& v) { std::string s; for (auto& w : v) s += (s.empty() ? "" : " ") + w; return s; }
std::string one_line(std::string s) { for (char& c : s) if (c == '\n' || c == '\r') c = ' '; return s; }

void store() {                             // "py pyw=python3", one per line
  std::string t; for (auto& r : rules()) t += r.types + "=" + r.command + "\n";
  cfg_set("run_commands", t.empty() ? "none" : t);
  run_setup(rules(), cfg("terminal", ""));
}
// Gives these types to command. Other rules lose them, and a rule left without types goes away. Returns its row.
size_t set_rule(const std::string& types, const std::string& command, int replace = -1) {
  auto mine = words(types); auto& v = rules();
  if (replace >= 0 && replace < (int)v.size()) v[(size_t)replace] = {joined(mine), one_line(command)};
  else {
    replace = -1;
    for (size_t i = 0; i < v.size(); ++i) if (v[i].command == command) { auto all = words(v[i].types); for (auto& t : mine) if (std::find(all.begin(), all.end(), t) == all.end()) all.push_back(t); v[i].types = joined(all); replace = (int)i; }
    if (replace < 0) { v.push_back({joined(mine), one_line(command)}); replace = (int)v.size() - 1; }
  }
  size_t row = (size_t)replace;
  for (size_t i = v.size(); i-- > 0;) {
    if (i == row) continue;
    auto all = words(v[i].types); std::erase_if(all, [&](auto& t) { return std::find(mine.begin(), mine.end(), t) != mine.end(); });
    v[i].types = joined(all);
    if (all.empty()) { v.erase(v.begin() + (long)i); if (i < row) --row; }
  }
  store();
  return row;
}
std::string name_of(const std::string& path) { return to_utf8_display(basename_of(path)); }
Done tell(MainWindow& w, const std::string& path, const std::string& what) {
  return [ref = weak_ref(&w), path, what](std::string e) {
    MainWindow* m = ref(); if (!m) m = mw_active();
    if (m) e.empty() ? m->flash(what + name_of(path)) : m->flash(name_of(path) + ": " + e, true);
  };
}

void dlg_execute_with(MainWindow& w, const std::string& path, const RunInfo& info) {
  Metrics m = metrics();
  auto* d = new Dialog(64 * m.ch, 8 * theme.row_h + 8 * m.row + 3 * m.pad, "Execute with: " + name_of(path));
  auto cmds = std::make_shared<std::vector<std::string>>(info.commands);
  const bool fix = info.needs_x; const int W = d->w() - 2 * m.pad;
  int y = m.pad;
  new Label(m.pad, y, W, m.row, info.why.empty() ? "Choose a program, or type a command." : info.why, theme.dim); y += m.row;
  auto* list = new ListBox(m.pad, y, W, 8 * theme.row_h + 2); y += list->h() + m.gap;
  list->draw_row = [cmds, fix](int r, int x, int y, int w, int h, bool s) {
    const bool first = fix && !r;
    draw_str(first ? "Make executable and run" : (*cmds)[(size_t)(r - fix)], x, y, w, h, s ? theme.sel_fg : first ? theme.good : theme.text);
  };
  list->set_count((int)cmds->size() + fix);
  Form f(m.pad, y, W, 10);
  auto* in = f.input("COMMAND", "");
  new Label(f.fx(), f.y, f.fw(), m.row, "The file goes at the end, or where you put %f.", theme.dim); f.next();
  auto* term = new Toggle(f.fx(), f.y, f.fw(), m.row, "Run in a terminal window", !info.gui); f.next();
  const bool ext = name_of(path).find('.', 1) != std::string::npos;
  auto* always = new Toggle(f.fx(), f.y, f.fw(), m.row, (ext ? "Remember for ." + to_utf8_display(info.type) + " files" : "Remember for files named " + name_of(path)).c_str(), false); f.next();
  list->on_select = [=](int r) { if (r < 0) return; in->value(fix && !r ? "" : (*cmds)[(size_t)(r - fix)].c_str()); };
  auto go = [=, ref = weak_ref(&w), type = info.type] {
    std::string c = in->value(); MainWindow* win = ref(); if (!win) win = mw_active();
    if (!win) { d->dismiss(); return; }
    if (c.find_first_not_of(' ') == c.npos) {
      if (!(fix && list->selected() == 0)) { in->take_focus(); return; }
      make_executable_and_run(*win, path);
    } else {
      if (always->value() && type.find_first_of(" ,;=\n") == type.npos) set_rule(type, c);
      run_file(path, c, term->value(), tell(*win, path, "Started "));
    }
    d->dismiss();
  };
  list->on_activate = [go](int) { go(); };
  Buttons b{d->w() - m.pad, d->h() - m.pad - m.row - 2};
  d->def = b.add("Execute", go); b.add("Cancel", [d] { d->dismiss(); }); b.add("Run commands...", [] { dlg_run_commands(); });
  if (list->count()) list->select(0);
  if (cmds->empty()) in->take_focus(); else list->take_focus();
  d->present();
}
}  // namespace

void run_load() {
  std::string t = cfg("run_commands", "");
  rules().clear();
  if (t.empty()) rules() = run_default_rules();
  else if (t != "none")
    for (size_t i = 0; i < t.size();) {
      size_t e = std::min(t.find('\n', i), t.size()); std::string l = t.substr(i, e - i); i = e + 1;
      if (size_t q = l.find('='); q != l.npos && q && q + 1 < l.size()) rules().push_back({joined(words(l.substr(0, q))), l.substr(q + 1)});
    }
  run_setup(rules(), cfg("terminal", ""));
}

void execute(MainWindow& w, const std::string& path) {
  run_info(path, [ref = weak_ref(&w), path](RunInfo i) {
    MainWindow* m = ref(); if (!m) return;
    if (i.can_execute) run_file(path, "", !i.gui, tell(*m, path, "Started "));
    else dlg_execute_with(*m, path, i);
  });
}
void execute_with(MainWindow& w, const std::string& path, const std::string& command) {
  if (!command.empty()) { run_file(path, command, true, tell(w, path, "Started ")); return; }
  run_info(path, [ref = weak_ref(&w), path](RunInfo i) { if (MainWindow* m = ref()) dlg_execute_with(*m, path, i); });
}
void make_executable_and_run(MainWindow& w, const std::string& path) {
  run_info(path, [ref = weak_ref(&w), path](RunInfo i) {
    MainWindow* m = ref(); if (!m) return;
    if (!i.needs_x) { m->flash(name_of(path) + " would still not run by itself; use Execute with", true); return; }
    op_chmod({path}, (i.mode & 07777) | ((i.mode & 0444) >> 2), false, [ref, path](const OpStatus& s) {
      if (MainWindow* m = ref(); m && s.state == OpState::Done && s.errors.empty()) execute(*m, path);
    });
  });
}

void dlg_run_commands() {
  static Dialog* open = nullptr;
  if (open) { open->show(); return; }
  if (rules().empty() && cfg("run_commands", "").empty()) run_load();
  Metrics m = metrics();
  auto* d = open = new Dialog(72 * m.ch, 14 * theme.row_h + 8 * m.row + 4 * m.pad, "Run commands");
  struct State { std::vector<bool> found; int row = -1; };
  auto st = std::make_shared<State>(); const int W = d->w() - 2 * m.pad;
  int y = m.pad;
  new Label(m.pad, y, W, m.row, "Programs that run files which are not programs themselves.", theme.dim); y += m.row;
  auto* list = new ListBox(m.pad, y, W, 14 * theme.row_h + 2); y += list->h() + m.gap;
  list->draw_row = [st](int r, int x, int y, int w, int h, bool s) {
    const RunRule& o = rules()[(size_t)r]; int c = metrics().ch, a = 24 * c, t = 15 * c; bool gone = (size_t)r < st->found.size() && !st->found[(size_t)r];
    draw_str(o.types, x, y, a - c, h, s ? theme.sel_fg : theme.heading); draw_str(o.command, x + a, y, w - a - t, h, s ? theme.sel_fg : gone ? theme.dim : theme.text);
    if (gone) draw_str("not installed", x + w - t, y, t, h, s ? theme.sel_fg : theme.dim, Al::Right);
  };
  Form f(m.pad, y, W, 12);
  auto* types = f.input("FILE TYPES", ""); auto* cmd = f.input("COMMAND", "");
  auto* msg = new Label(f.fx(), f.y, f.fw(), m.row, "Types such as: py pyw. The file goes last, or where you put %f.", theme.dim); f.next(m.gap);
  auto refresh = [=] {
    list->set_count((int)rules().size());
    std::vector<std::string> c; for (auto& r : rules()) c.push_back(r.command);
    find_commands(c, [=, a = d->alive](std::vector<bool> v) { if (*a && v.size() == rules().size()) { st->found = v; list->redraw(); } });
  };
  auto show = [=](int r) { st->row = r; types->value(r < 0 ? "" : rules()[(size_t)r].types.c_str()); cmd->value(r < 0 ? "" : rules()[(size_t)r].command.c_str()); };
  list->on_select = show;
  list->on_activate = [=](int) { cmd->take_focus(); };
  auto save = [=] {
    std::string c = cmd->value(); size_t a = c.find_first_not_of(' '), z = c.find_last_not_of(' ');
    if (words(types->value()).empty()) { msg->set("Enter one or more file types.", theme.bad); types->take_focus(); return; }
    if (std::string(types->value()).find('=') != std::string::npos) { msg->set("A file type cannot hold \"=\".", theme.bad); types->take_focus(); return; }
    if (a == c.npos) { msg->set("Enter a command.", theme.bad); cmd->take_focus(); return; }
    int r = (int)set_rule(types->value(), c.substr(a, z - a + 1), st->row); st->found.clear(); refresh(); list->select(r, false); show(r); msg->set("Saved.", theme.good);
  };
  f.y += m.gap;
  auto* term = f.input("TERMINAL", cfg("terminal", ""));
  term->changed = [=] { cfg_set("terminal", one_line(term->value())); run_setup(rules(), cfg("terminal", "")); };
  new Label(f.fx(), f.y, f.fw(), m.row, "Leave empty to use $TERMINAL or the first one found.", theme.dim);
  Buttons b{d->w() - m.pad, d->h() - m.pad - m.row - 2};
  b.add("Close", [d] { d->dismiss(); }); d->def = b.add("Save", save);
  b.add("New", [=] { list->select(-1, false); show(-1); types->take_focus(); });
  b.add("Remove", [=] {
    if (st->row < 0 || st->row >= (int)rules().size()) return;
    int r = st->row; rules().erase(rules().begin() + r); store(); st->found.clear(); refresh(); list->select(std::min(r, (int)rules().size() - 1), false); show(list->selected()); msg->set("Removed.", theme.dim);
  });
  b.add("Defaults", [=] {
    if (!dlg_confirm("Run commands", "Replace this list with the built-in one?", "Replace", true)) return;
    rules() = run_default_rules(); store(); st->found.clear(); refresh(); list->select(0, false); show(0); msg->set("The built-in commands are back.", theme.good);
  });
  d->on_dismiss = [] { open = nullptr; };
  refresh(); list->select(0); list->take_focus();
  d->present();
}
}  // namespace tk::ui

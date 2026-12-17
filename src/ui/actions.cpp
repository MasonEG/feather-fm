#include "dialogs_private.h"
#include <FL/Fl_Menu_Item.H>
#include <algorithm>
#include <cstring>
#include <deque>

namespace tk::ui {
namespace {
using W = MainWindow&; using S = const std::string&; using Src = FileView::Source;

// ---------- conditions ----------
bool any(W) { return true; }
size_t nsel(W w) { return w.view().stats().selected; }
bool folder(W w) { return w.view().source() == Src::Folder; }
bool in_trash(W w) { return w.view().source() == Src::Trash; }
bool sel(W w) { return nsel(w) > 0; }
bool one(W w) { return nsel(w) == 1; }
bool real_sel(W w) { return sel(w) && !in_trash(w); }
bool sel_in_folder(W w) { return sel(w) && folder(w); }
bool to_other(W w) { FileView* o = w.other_view(); return o && real_sel(w) && o->source() == Src::Folder && !(folder(w) && o->path() == w.view().path()); }
bool archives(W w) { if (!real_sel(w) || nsel(w) > 100) return false; for (auto& p : w.view().selected_paths()) if (!is_archive(p)) return false; return true; }
bool one_dir(W w) { if (!one(w) || in_trash(w)) return false; auto e = w.view().selected_entries(); return e.size() == 1 && e[0].is_dir(); }
bool real_dir(W w) { return folder(w) && !w.view().path().empty() && w.view().path()[0] == '/'; }

// ---------- helpers ----------
std::string home_of(W w) { return real_dir(w) ? w.view().path() : home_dir(); }
Done fail(W w, std::string what) {
  return [ref = weak_ref(&w), what](std::string e) { if (auto* m = ref(); m && !e.empty()) m->flash(what + ": " + e, true); };
}
std::string what_is(const std::vector<std::string>& p) { return p.size() == 1 ? "\"" + to_utf8_display(basename_of(p[0])) + "\"" : count_of(p.size(), "item"); }
bool bad_name(W w, const std::string& n) {
  if (!n.empty() && n != "." && n != ".." && n.find('/') == std::string::npos && n.size() <= 255) return false;
  w.flash("Not a valid name: " + n, true); return true;
}
void transfer(W w, const std::vector<std::string>& p, const std::string& dst, bool move) {
  if (p.empty()) return;
  OpDone done = select_when_done(w.other_view() && w.other_view()->path() == dst ? nullptr : &w, dst);
  move ? op_move(p, dst, done) : op_copy(p, dst, done);
}
void transfer_prompt(W w, bool move) {
  auto p = w.view().selected_paths(); std::string cwd = home_of(w), to = w.other_view() && w.other_view()->source() == Src::Folder ? w.other_view()->path() : cwd;
  if (dlg_text(move ? "Move to" : "Copy to", (move ? "Move " : "Copy ") + what_is(p) + " to folder:", to)) transfer(w, p, expand_path(to, cwd), move);
}
void remove_permanently(W w) {
  auto p = w.view().selected_paths();
  if (p.empty()) return;
  if (dlg_confirm("Delete permanently", "Permanently delete " + what_is(p) + "?\n" + (p.size() == 1 ? "It" : "They") + " will not go to the trash and cannot be restored.", "Delete " + (p.size() == 1 ? std::string("1 item") : count_of(p.size(), "item")), true))
    op_delete_permanently(p);
}
void trash(W w) {
  if (in_trash(w)) { remove_permanently(w); return; }
  auto p = w.view().selected_paths();
  op_trash(p, [ref = weak_ref(&w), n = p.size()](const OpStatus& s) { if (auto* m = ref(); m && s.state == OpState::Done && s.errors.empty()) m->flash(count_of(n, "item") + " moved to trash (Ctrl+Z to undo)"); });
}
void make(W w, bool dir, S arg) {
  std::string n = arg.empty() ? (dir ? "New folder" : "new file") : arg, at = w.view().path();
  if (arg.empty() && !dlg_text(dir ? "New folder" : "New file", "Name:", n)) return;
  if (bad_name(w, n)) return;
  dir ? op_mkdir(at, n, select_when_done(&w, at)) : op_mkfile(at, n, select_when_done(&w, at));
}
void extract(W w, bool ask) {
  auto p = w.view().selected_paths(); std::string cwd = home_of(w), to = cwd;
  if (ask) {
    if (w.other_view() && w.other_view()->source() == Src::Folder) to = w.other_view()->path();
    if (!dlg_text("Extract to", "Extract " + what_is(p) + " to folder:", to)) return;
    to = expand_path(to, cwd);
  }
  for (auto& a : p) { std::string dst = ask || folder(w) ? to : parent(a); op_extract(a, dst, select_when_done(&w, dst)); }
}
void sort_by(W w, SortKey k) { Sort s = w.view().sort(); s.desc = s.key == k ? !s.desc : false; s.key = k; w.view().set_sort(s); }
void open_dirs(W w, bool window) {
  auto e = w.view().selected_entries(); auto p = w.view().selected_paths(); size_t n = 0;
  for (size_t i = 0; i < p.size() && i < e.size() && n < 12; ++i) if (e[i].is_dir()) { ++n; window ? (void)MainWindow::open(p[i]) : w.new_tab(p[i]); }
  if (!n) { std::string at = w.view().path(); window ? (void)MainWindow::open(at) : w.new_tab(at); }
}
uint64_t newest_op() {
  uint64_t id = 0;
  for (auto& o : ops_log()) id = std::max(id, o.id);
  for (auto& o : ops_active()) id = std::max(id, o.id);
  return id;
}
// The clipboard answers later and silently when it holds no files, so look for the operation it should have started.
void paste(W w, const std::string& dir) {
  struct Check { std::function<MainWindow*()> win; uint64_t before; };
  auto* c = new Check{weak_ref(&w), newest_op()};
  clip_paste_into(dir);
  Fl::add_timeout(0.8, [](void* v) {
    std::unique_ptr<Check> c(static_cast<Check*>(v));
    if (auto* m = c->win(); m && newest_op() == c->before) m->flash("Nothing to paste here");
  }, c);
}
void undo_redo(W w, bool redo_) {
  std::string l = redo_ ? redo_label() : undo_label(); bool can = redo_ ? can_redo() : can_undo();
  if (!can) { w.flash(redo_ ? "Nothing to redo" : "Nothing to undo"); return; }
  OpDone d = [ref = weak_ref(&w), l, redo_](const OpStatus& s) { if (auto* m = ref(); m && s.errors.empty() && s.state == OpState::Done) m->flash((redo_ ? "Redone: " : "Undone: ") + l); };
  redo_ ? redo(d) : undo(d);
}

// ---------- the table ----------
std::vector<Action> build() {
  std::vector<Action> a;
  auto add = [&](const char* id, const char* label, const char* keys, const char* cat, std::function<bool(W)> en, std::function<void(W, S)> run) { a.push_back({id, label, keys, cat, std::move(en), std::move(run)}); };
  const char* F = "File";
  add("open", "Open", "Alt+Down", F, sel, [](W w, S) { w.view().activate(); });
  add("open_tab", "Open in new tab", "Ctrl+Enter", F, sel, [](W w, S) { open_dirs(w, false); });
  add("open_window", "Open in new window", "Shift+Enter", F, sel, [](W w, S) { open_dirs(w, true); });
  add("open_with", "Open with...", "Ctrl+Shift+Enter", F, real_sel, [](W w, S) { dlg_open_with(w.view().selected_paths()); });
  add("show_in_folder", "Show in its folder", "Ctrl+Alt+O", F, [](W w) { return one(w) && (w.view().source() == Src::Search || w.view().source() == Src::Recent); },
      [](W w, S) { auto p = w.view().selected_paths(); if (p.size() == 1) { w.view().go(parent(p[0])); w.view().select_paths(p); } });
  add("new_folder", "New folder...", "Ctrl+Shift+N", F, real_dir, [](W w, S s) { make(w, true, s); });
  add("new_file", "New file...", "Ctrl+Alt+N", F, real_dir, [](W w, S s) { make(w, false, s); });
  add("rename", "Rename", "F2", F, real_sel, [](W w, S) { if (one(w)) w.view().begin_inline_rename(); else dlg_bulk_rename(w.view().selected_paths()); });
  add("batch_rename", "Batch rename...", "Ctrl+F2", F, real_sel, [](W w, S) { dlg_bulk_rename(w.view().selected_paths()); });
  add("trash", "Move to trash", "Delete", F, sel, [](W w, S) { trash(w); });
  add("delete", "Delete permanently...", "Shift+Delete", F, sel, [](W w, S) { remove_permanently(w); });
  add("restore", "Restore from trash", "", F, [](W w) { return in_trash(w) && sel(w); }, [](W w, S) { op_restore(w.view().selected_paths()); });
  add("empty_trash", "Empty trash...", "", F, any, [](W w, S) {
    list_trash([ref = weak_ref(&w)](std::vector<TrashItem> v) {
      if (v.empty()) { if (auto* m = ref()) m->flash("The trash is already empty"); return; }
      if (dlg_confirm("Empty trash", "Permanently delete " + count_of(v.size(), "item") + " from the trash?\nThis cannot be undone.", "Delete " + count_of(v.size(), "item"), true)) op_empty_trash();
    });
  });
  add("compress", "Compress...", "Ctrl+Alt+C", F, real_sel, [](W w, S) { auto p = w.view().selected_paths(); dlg_compress(p, real_dir(w) ? w.view().path() : parent(p[0])); });
  add("extract_here", "Extract here", "Ctrl+Alt+E", F, archives, [](W w, S) { extract(w, false); });
  add("extract_to", "Extract to...", "", F, archives, [](W w, S) { extract(w, true); });
  add("properties", "Properties", "Alt+Enter, Ctrl+I", F, [](W w) { return sel(w) || real_dir(w); }, [](W w, S) { auto p = w.view().selected_paths(); if (p.empty()) p = {w.view().path()}; dlg_properties(p); });

  const char* E = "Edit";
  add("undo", "Undo", "Ctrl+Z", E, [](W) { return can_undo(); }, [](W w, S) { undo_redo(w, false); });
  add("redo", "Redo", "Ctrl+Shift+Z, Ctrl+Y", E, [](W) { return can_redo(); }, [](W w, S) { undo_redo(w, true); });
  add("cut", "Cut", "Ctrl+X", E, real_sel, [](W w, S) { auto p = w.view().selected_paths(); clip_set(p, true); w.flash(count_of(p.size(), "item") + " cut"); });
  add("copy", "Copy", "Ctrl+C", E, real_sel, [](W w, S) { auto p = w.view().selected_paths(); clip_set(p, false); w.flash(count_of(p.size(), "item") + " copied"); });
  add("paste", "Paste", "Ctrl+V", E, [](W w) { return real_dir(w) && clip_has_files(); }, [](W w, S) { paste(w, w.view().path()); });
  add("paste_into", "Paste into folder", "", E, [](W w) { return one_dir(w) && clip_has_files(); }, [](W w, S) { auto p = w.view().selected_paths(); if (p.size() == 1) paste(w, p[0]); });
  add("duplicate", "Duplicate", "Ctrl+Shift+D", E, sel_in_folder, [](W w, S) { transfer(w, w.view().selected_paths(), w.view().path(), false); });
  add("link", "Make link", "Ctrl+M", E, sel_in_folder, [](W w, S) { op_link(w.view().selected_paths(), w.view().path(), select_when_done(&w, w.view().path())); });
  add("copy_path", "Copy path", "Ctrl+Shift+C", E, any, [](W w, S) {
    auto p = w.view().selected_paths(); if (p.empty()) p = {w.view().path()};
    std::string t; for (auto& s : p) { if (!t.empty()) t += '\n'; t += s; }
    Fl::copy(t.data(), (int)t.size(), 1); w.flash(p.size() == 1 ? "Path copied" : count_of(p.size(), "path") + " copied");
  });
  add("copy_to", "Copy to...", "", E, real_sel, [](W w, S) { transfer_prompt(w, false); });
  add("move_to", "Move to...", "", E, real_sel, [](W w, S) { transfer_prompt(w, true); });
  add("copy_other", "Copy to other pane", "F7", E, to_other, [](W w, S) { transfer(w, w.view().selected_paths(), w.other_view()->path(), false); });
  add("move_other", "Move to other pane", "F8", E, to_other, [](W w, S) { transfer(w, w.view().selected_paths(), w.other_view()->path(), true); });

  const char* L = "Select";
  add("select_all", "Select all", "Ctrl+A", L, any, [](W w, S) { w.view().select_all(); });
  add("select_none", "Select none", "Ctrl+Shift+A", L, sel, [](W w, S) { w.view().select_none(); });
  add("select_invert", "Invert selection", "Ctrl+Shift+I", L, any, [](W w, S) { w.view().select_invert(); });
  add("select_glob", "Select matching...", "Ctrl+S", L, any, [](W w, S s) { std::string g = s.empty() ? "*." : s; if (!s.empty() || dlg_text("Select matching", "Pattern, such as *.jpg or IMG_??.png:", g)) w.view().select_glob(g); });

  const char* V = "View";
  add("view_list", "List view", "Ctrl+1", V, any, [](W w, S) { w.view().set_mode(ViewMode::List); });
  add("view_compact", "Compact view", "Ctrl+2", V, any, [](W w, S) { w.view().set_mode(ViewMode::Compact); });
  add("view_thumbs", "Thumbnail view", "Ctrl+3", V, any, [](W w, S) { w.view().set_mode(ViewMode::Thumbs); });
  add("hidden", "Show hidden files", "Ctrl+H", V, any, [](W w, S) { w.view().set_show_hidden(!w.view().show_hidden()); });
  add("sort_name", "Sort by name", "", V, any, [](W w, S) { sort_by(w, SortKey::Name); });
  add("sort_size", "Sort by size", "", V, any, [](W w, S) { sort_by(w, SortKey::Size); });
  add("sort_type", "Sort by type", "", V, any, [](W w, S) { sort_by(w, SortKey::Type); });
  add("sort_modified", "Sort by date modified", "", V, any, [](W w, S) { sort_by(w, SortKey::Modified); });
  add("dirs_first", "Folders first", "", V, any, [](W w, S) { Sort s = w.view().sort(); s.dirs_first = !s.dirs_first; w.view().set_sort(s); });
  add("sidebar", "Sidebar", "F9", V, any, [](W w, S) { w.toggle_sidebar(); });
  add("preview", "Preview pane", "Ctrl+P", V, any, [](W w, S) { w.toggle_preview(); });
  add("split", "Split view", "F3", V, any, [](W w, S) { w.toggle_split(); });
  add("zoom_in", "Zoom in", "Ctrl++", V, any, [](W, S) { theme_zoom(1); });
  add("zoom_out", "Zoom out", "Ctrl+-", V, any, [](W, S) { theme_zoom(-1); });
  add("theme", "Theme...", "Ctrl+Shift+Y", V, any, [](W w, S s) {
    if (s.empty()) { dlg_themes(); return; }
    std::string err; const bool ok = theme_set(s, &err);
    if (!err.empty()) w.flash("Theme: " + err, true); else if (ok) w.flash("Theme applied");
  });
  add("font", "Font...", "Ctrl+Shift+G", V, any, [](W, S) { dlg_fonts(); });
  add("toggle_light", "Switch light / dark", "Ctrl+Shift+L", V, any, [](W, S) { theme_toggle_light(); });
  add("zoom_reset", "Normal size", "Ctrl+0", V, any, [](W, S) { theme_zoom(12 - theme.size); });
  add("reload", "Reload", "F5, Ctrl+R", V, any, [](W w, S) { w.view().reload(); });

  const char* G = "Go";
  add("back", "Back", "Alt+Left", G, [](W w) { return w.view().can_back(); }, [](W w, S) { w.view().back(); });
  add("forward", "Forward", "Alt+Right", G, [](W w) { return w.view().can_forward(); }, [](W w, S) { w.view().forward(); });
  add("up", "Parent folder", "Alt+Up", G, any, [](W w, S) { w.view().up(); });
  add("home", "Home folder", "Alt+Home", G, any, [](W w, S) { w.view().go(home_dir()); });
  add("go_trash", "Trash", "", G, any, [](W w, S) { w.view().go("trash:"); });
  add("go_recent", "Recent files", "", G, any, [](W w, S) { w.view().go("recent:"); });
  add("focus_path", "Enter a location", "Ctrl+L", G, any, [](W w, S) { w.focus_path(); });
  add("search", "Search by name", "Ctrl+F, ?", G, any, [](W w, S s) { w.focus_command("?" + s); });
  add("search_content", "Search file contents", "Ctrl+Shift+F", G, any, [](W w, S s) { w.focus_command("??" + s); });
  add("filter", "Filter this list", "/", G, any, [](W w, S) { w.focus_command("/"); });
  add("bookmark", "Bookmark this folder", "Ctrl+D", G, real_dir, [](W w, S) { add_bookmark(w.view().path()); w.flash("Bookmark added"); });
  add("connect", "Connect to server...", "", G, any, [](W w, S) { dlg_connect(w); });

  const char* N = "Window";
  add("new_window", "New window", "Ctrl+N", N, any, [](W w, S) { MainWindow::open(w.view().source() == Src::Search ? home_dir() : w.view().path()); });
  add("new_tab", "New tab", "Ctrl+T", N, any, [](W w, S) { w.new_tab(w.view().source() == Src::Search ? home_dir() : w.view().path()); });
  add("close_tab", "Close tab", "Ctrl+W", N, any, [](W w, S) { w.close_tab(); });
  add("close_other_tabs", "Close other tabs", "", N, [](W w) { return mw_tab_count(w) > 1; }, [](W w, S) { mw_close_other_tabs(w); });
  add("reopen_tab", "Reopen closed tab", "Ctrl+Shift+T", N, any, [](W w, S) { w.reopen_tab(); });
  add("next_tab", "Next tab", "Ctrl+PageDown, Ctrl+Tab", N, [](W w) { return mw_tab_count(w) > 1; }, [](W w, S) { w.next_tab(1); });
  add("prev_tab", "Previous tab", "Ctrl+PageUp, Ctrl+Shift+Tab", N, [](W w) { return mw_tab_count(w) > 1; }, [](W w, S) { w.next_tab(-1); });
  add("other_pane", "Other pane", "F6", N, any, [](W w, S) { w.focus_other_pane(); });
  add("focus_sidebar", "Focus sidebar", "Shift+F9", N, any, [](W w, S) { mw_focus_sidebar(w); });
  add("close_window", "Close window", "Ctrl+Shift+W", N, any, [](W w, S) { mw_request_close(w); });
  add("quit", "Quit", "Ctrl+Q", N, any, [](W, S) { mw_quit_all(); });

  const char* T = "Tools";
  add("palette", "Command palette", "Ctrl+Shift+P, >", T, any, [](W w, S) { w.focus_command(">"); });
  add("terminal", "Open terminal here", "F4", T, real_dir, [](W w, S) { open_terminal(w.view().path(), fail(w, "Terminal")); });
  add("operations", "File operations", "Ctrl+Shift+O", T, any, [](W, S) { dlg_operations(); });
  add("shortcuts", "Keyboard shortcuts", "F1", T, any, [](W, S) { dlg_shortcuts(); });
  add("menu", "Menu", "F10", T, any, [](W w, S) { popup_main_menu(w, 8, theme.row_h * 2); });
  add("context_menu", "Context menu", "Menu, Shift+F10", T, any, [](W w, S) { popup_context_menu(w, sel(w)); });
  return a;
}

// ---------- keys ----------
struct Key { int state = 0, key = 0; const Action* action = nullptr; };
int key_code(const std::string& n) {
  static const std::pair<const char*, int> names[] = {{"Left", FL_Left}, {"Right", FL_Right}, {"Up", FL_Up}, {"Down", FL_Down}, {"Home", FL_Home}, {"End", FL_End},
    {"PageUp", FL_Page_Up}, {"PageDown", FL_Page_Down}, {"Delete", FL_Delete}, {"Enter", FL_Enter}, {"Tab", FL_Tab}, {"Menu", FL_Menu}};
  for (auto& p : names) if (n == p.first) return p.second;
  if (n.size() > 1 && n[0] == 'F') return FL_F + atoi(n.c_str() + 1);
  return n.empty() ? 0 : tolower((unsigned char)n[0]);
}
const std::vector<Key>& keys() {
  static const auto* v = [] {
    auto* out = new std::vector<Key>;
    for (auto& a : actions()) {
      std::string all = a.keys; size_t i = 0;
      while (i < all.size()) {
        size_t e = all.find(", ", i); if (e == std::string::npos) e = all.size();
        std::string k = all.substr(i, e - i); i = e + 2; Key r; r.action = &a;
        for (auto [p, st] : {std::pair{"Ctrl+", FL_CTRL}, {"Shift+", FL_SHIFT}, {"Alt+", FL_ALT}}) {
          size_t at = k.find(p); if (at != std::string::npos && k.size() > at + strlen(p)) { r.state |= st; k.erase(at, strlen(p)); }
        }
        r.key = key_code(k); out->push_back(r);
      }
    }
    return out;
  }();
  return *v;
}
bool key_matches(const Key& k, int ev, int st) {
  if (k.key < 128 && ispunct(k.key)) {       // punctuation sits on different keys and shift levels per layout
    if ((st & ~FL_SHIFT) != (k.state & ~FL_SHIFT)) return false;
    if (!k.state) return Fl::event_length() == 1 && Fl::event_text()[0] == k.key;
    if (k.key == '+') return ev == '+' || ev == '=' || ev == FL_KP + '+';
    return ev == k.key || ev == FL_KP + k.key;
  }
  if (ev == FL_KP_Enter) ev = FL_Enter;
  if (k.key >= '0' && k.key <= '9' && ev == FL_KP + k.key) ev = k.key;
  return ev == k.key && st == k.state;
}
// Safe while a text field, the sidebar or the preview has the focus: none of these act on files.
bool window_level(const char* id) {
  static const char* ok[] = {"focus_path", "search", "search_content", "palette", "new_window", "new_tab", "close_tab", "reopen_tab", "next_tab", "prev_tab", "other_pane", "focus_sidebar",
    "close_window", "quit", "operations", "shortcuts", "menu", "sidebar", "preview", "split", "zoom_in", "zoom_out", "zoom_reset", "theme", "font", "toggle_light", "reload", "back", "forward", "up", "home", "terminal", "view_list", "view_compact", "view_thumbs"};
  for (auto* s : ok) if (!strcmp(s, id)) return true;
  return false;
}

// ---------- menus ----------
class Menu {
public:
  void add(W w, const char* id, const char* label = nullptr) {
    const Action* a = find_action(id); if (!a) return;
    std::string un = !strcmp(id, "undo") && can_undo() ? "Undo " + undo_label() : !strcmp(id, "redo") && can_redo() ? "Redo " + redo_label() : "";
    for (size_t i = 0; i < un.size(); ++i) {   // FLTK label escapes
      const char c = un[i];
      if (c == '&' || c == '@') { un.insert(i, 1, c); ++i; }
    }
    if (!un.empty()) { texts_.push_back(un); label = texts_.back().c_str(); }
    Fl_Menu_Item it = base(label ? label : a->label);
    it.user_data_ = const_cast<Action*>(a);
    if (a->enabled && !a->enabled(w)) it.flags |= FL_MENU_INACTIVE;
    for (auto& k : keys()) if (k.action == a) { it.shortcut_ = k.state | k.key; break; }
    if (!strcmp(id, "hidden")) it.flags |= FL_MENU_TOGGLE | (w.view().show_hidden() ? FL_MENU_VALUE : 0);
    if (!strcmp(id, "dirs_first")) it.flags |= FL_MENU_TOGGLE | (w.view().sort().dirs_first ? FL_MENU_VALUE : 0);
    auto radio = [&](const char* i, bool on) { if (!strcmp(id, i)) it.flags |= FL_MENU_RADIO | (on ? FL_MENU_VALUE : 0); };
    radio("view_list", w.view().mode() == ViewMode::List); radio("view_compact", w.view().mode() == ViewMode::Compact); radio("view_thumbs", w.view().mode() == ViewMode::Thumbs);
    radio("sort_name", w.view().sort().key == SortKey::Name); radio("sort_size", w.view().sort().key == SortKey::Size);
    radio("sort_type", w.view().sort().key == SortKey::Type); radio("sort_modified", w.view().sort().key == SortKey::Modified);
    items_.push_back(it);
  }
  void add_all(W w, std::initializer_list<const char*> ids) { for (auto* i : ids) i ? add(w, i) : line(); }
  void line() { if (!items_.empty() && items_.back().text) items_.back().flags |= FL_MENU_DIVIDER; }
  void sub(const char* l) { Fl_Menu_Item it = base(l); it.flags = FL_SUBMENU; items_.push_back(it); }
  void end_sub() { items_.push_back(Fl_Menu_Item{}); }
  void run(W w, int x, int y) {
    items_.push_back(Fl_Menu_Item{});
    auto ref = weak_ref(&w);
    const Fl_Menu_Item* r = items_.data()->popup(x, y, nullptr, nullptr, menu_look());
    MainWindow* m = ref();                   // the window may have gone while the menu was open
    if (r && m && r->user_data_) run_action(*m, static_cast<const Action*>(r->user_data_)->id);
  }
private:
  static Fl_Menu_Item base(const char* l) { Fl_Menu_Item it{}; it.text = l; it.labelfont_ = theme.font; it.labelsize_ = theme.size; it.labelcolor_ = theme.menu_fg; return it; }
  std::vector<Fl_Menu_Item> items_; std::deque<std::string> texts_;
};
}  // namespace

const std::vector<Action>& actions() { static const auto* v = new std::vector<Action>(build()); return *v; }
const Action* find_action(const std::string& id) { for (auto& a : actions()) if (id == a.id) return &a; return nullptr; }
bool run_action(MainWindow& w, const std::string& id, const std::string& arg) {
  const Action* a = find_action(id);
  if (!a || (a->enabled && !a->enabled(w))) return false;
  a->run(w, arg);
  return true;
}
bool dispatch_key(MainWindow& w) {
  int ev = Fl::event_key(), st = Fl::event_state() & (FL_CTRL | FL_ALT | FL_SHIFT | FL_META);
  if (st == FL_ALT && ev >= '1' && ev <= '9') { mw_goto_tab(w, ev - '1'); return true; }
  Fl_Widget* f = Fl::focus(); bool on_files = !f || (w.view().contains(f) && !dynamic_cast<Fl_Input_*>(f));
  if (on_files && !(st & ~FL_SHIFT) && Fl::event_length() == 1 && (Fl::event_text()[0] == '~' || Fl::event_text()[0] == ':')) {
    w.focus_command(Fl::event_text()[0] == '~' ? "~" : ""); return true;
  }
  for (auto& k : keys()) {
    if (!key_matches(k, ev, st)) continue;
    if (!on_files && !window_level(k.action->id)) return false;
    return run_action(w, k.action->id);
  }
  return false;
}

void popup_context_menu(MainWindow& w, bool on_item) {
  Menu m; auto src = w.view().source();
  if (src == Src::Trash) {
    if (on_item) m.add_all(w, {"restore", "delete", nullptr, "properties", nullptr});
    m.add_all(w, {"empty_trash", nullptr, "select_all"});
  } else if (on_item) {
    m.add_all(w, {"open", "open_with"});
    bool dir = one_dir(w);
    if (dir) m.add_all(w, {"open_tab", "open_window"});
    if (src != Src::Folder) m.add(w, "show_in_folder");
    m.line();
    m.add_all(w, {"cut", "copy"});
    if (dir) m.add(w, "paste_into");
    m.add_all(w, {"copy_path", nullptr, "copy_to", "move_to"});
    if (w.other_view()) m.add_all(w, {"copy_other", "move_other"});
    m.line();
    m.add(w, "rename");
    if (src == Src::Folder) m.add_all(w, {"duplicate", "link"});
    m.line();
    if (archives(w)) m.add_all(w, {"extract_here", "extract_to"});
    m.add_all(w, {"compress", nullptr, "trash", "delete", nullptr, "properties"});
  } else {
    if (src == Src::Folder) m.add_all(w, {"new_folder", "new_file", nullptr, "paste", nullptr});
    m.add_all(w, {"select_all", "select_glob", nullptr, "hidden"});
    m.sub("Sort"); m.add_all(w, {"sort_name", "sort_size", "sort_type", "sort_modified", nullptr, "dirs_first"}); m.end_sub();
    m.sub("View as"); m.add_all(w, {"view_list", "view_compact", "view_thumbs"}); m.end_sub();
    m.line();
    if (src == Src::Folder) m.add_all(w, {"terminal", "bookmark", nullptr, "properties"});
  }
  m.run(w, Fl::event_x(), Fl::event_y());
}

void popup_main_menu(MainWindow& w, int x, int y) {
  Menu m; const char* cat = nullptr;
  for (auto& a : actions()) {
    if (!strcmp(a.id, "menu") || !strcmp(a.id, "context_menu")) continue;
    if (!cat || strcmp(cat, a.category)) { if (cat) m.end_sub(); m.sub(cat = a.category); }
    m.add(w, a.id);
  }
  if (cat) m.end_sub();
  m.run(w, x, y);
}
}  // namespace tk::ui

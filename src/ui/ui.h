// UI contract. FLTK 1.4, single UI thread. All windows live in ONE process.
#pragma once
#include "../core/core.h"
#include <FL/Fl.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_RGB_Image.H>

class Fl_Menu_;
namespace tk::ui {
// ---------- theme.cpp ----------
// Colours are fixed slots in FLTK's colour table; switching theme changes what the slots hold. See docs/theming.md.
struct Theme {
  Fl_Color bg = 160, panel = 161, row_alt = 162, grid = 163, outline = 164, header_bg = 165, section = 166, text = 167, dim = 168, faint = 169,
           heading = 170, accent = 171, accent_bg = 172, accent_fg = 173, sel_bg = 174, sel_fg = 175, cursor = 176, button = 177, button_fg = 178,
           field = 179, field_fg = 180, menu = 181, menu_fg = 182, scroll = 183, good = 184, bad = 185, dir = 186, link = 187, exec = 188,
           archive = 189, image = 190, media = 191, doc = 192, code = 193;
  int font = 0, mono_font = 4, size = 12, row_h = 17;
  int radius = 0;             // corner radius; 0 is square
  bool caps = false, mono = false, lines = false, light = false;   // capital headings, monospace everywhere, column lines
};
extern Theme theme;
void theme_init();
struct ThemeInfo { std::string id, name; bool light = false, user = false; };
std::vector<ThemeInfo> theme_list();                              // built-in themes, then ~/.config/feather-fm/themes/*.theme
std::string theme_current();
bool theme_set(const std::string& id, std::string* err = nullptr);  // applies to every window and remembers it for its light/dark side
bool theme_preview(const std::string& id);                        // applies without remembering
void theme_restore();                                             // back to the remembered choice
std::vector<Fl_Color> theme_swatch(const std::string& id);        // a few representative colours, as RGB
std::string theme_mode(); void theme_mode_set(const std::string& system_dark_or_light);
void theme_toggle_light();
// Drawing helpers that follow the theme's shape. Radius -1 means the theme's own.
void fill_box(int x, int y, int w, int h, Fl_Color c, int radius = -1);
void line_box(int x, int y, int w, int h, Fl_Color c, int radius = -1);
void fill_row(int x, int y, int w, int h, Fl_Color c);            // selection or hover; inset when corners are round
std::string cap(const std::string& capitals);                     // "FREE" stays or becomes "Free", by theme
Fl_Boxtype field_box(); Fl_Boxtype thumb_box();
const ::Fl_Menu_* menu_look();                                // pass to Fl_Menu_Item::popup for themed menus
// Font choices; an empty name means automatic: the theme's own font, or the first good one installed.
struct Fonts { std::string ui, mono; int size = 12; };
Fonts fonts_current();
void fonts_preview(const Fonts&);                                 // applies to every window without remembering
void fonts_set(const Fonts&);                                     // applies and remembers
void fonts_restore();                                             // back to the remembered choice
std::string fonts_automatic(bool mono);                           // the name automatic stands for now
std::vector<std::string> font_families(bool mono_only);           // installed, with Latin letters and usable by name, sorted
void theme_zoom(int delta);
int scrollbar_w(); int scrollbars(); void scrollbars_set(int thin_normal_wide);   // width follows the text size   // font size 9..24, redraws all windows

// ---------- config.cpp: ~/.config/feather-fm/config (key=value) ----------
std::string cfg(const std::string& key, const std::string& def); void cfg_set(const std::string& key, const std::string& value); // saves debounced

// ---------- actions.cpp ----------
// Every user feature is an Action, so menus, keys and the command bar share one list.
class FileView; class MainWindow;
struct Action { const char* id; const char* label; const char* keys; const char* category;
                std::function<bool(MainWindow&)> enabled; std::function<void(MainWindow&, const std::string& arg)> run; };
const std::vector<Action>& actions(); const Action* find_action(const std::string& id);
bool run_action(MainWindow&, const std::string& id, const std::string& arg = "");
bool dispatch_key(MainWindow&);                          // uses Fl::event_key/state against Action::keys ("Ctrl+Shift+N")
void popup_context_menu(MainWindow&, bool on_item);

// ---------- fileview.cpp: one location (folder, search results, trash or recent) ----------
enum class ViewMode : uint8_t { List, Compact, Thumbs };
class FileView : public Fl_Group {
public:
  enum class Source : uint8_t { Folder, Search, Trash, Recent };
  FileView(int x, int y, int w, int h); ~FileView() override;
  void go(const std::string& path, bool record_history = true);  // "trash:" and "recent:" are special locations
  void back(), forward(), up(), reload();
  bool can_back() const, can_forward() const;
  void start_search(const SearchOpts&); void end_search();
  void set_filter(const std::string& text);                      // instant narrowing of the current rows
  Source source() const; const std::string& path() const; std::string title() const;
  std::vector<std::string> selected_paths() const;               // full paths (trashed paths in Trash)
  std::vector<Entry> selected_entries() const;
  void select_all(), select_none(), select_invert(); void select_glob(const std::string&); void select_paths(const std::vector<std::string>&);
  void activate();                                               // open dir / file / extract prompt not included
  void begin_inline_rename();
  void set_sort(Sort); Sort sort() const; void set_show_hidden(bool); bool show_hidden() const;
  void set_mode(ViewMode); ViewMode mode() const;
  struct Stats { size_t total = 0, selected = 0; uint64_t bytes = 0, selected_bytes = 0; bool loading = false; std::string error; };
  Stats stats() const;
  std::function<void()> on_change;                               // location/selection/listing/title changed
  std::function<void()> on_focus;
  std::function<void(const std::string& path)> on_open_in_new_tab;
  struct Impl;
private: std::unique_ptr<Impl> d;
  void draw() override; int handle(int) override; void resize(int,int,int,int) override;
};

// ---------- mainwindow.cpp ----------
class MainWindow : public Fl_Double_Window {
public:
  explicit MainWindow(const std::string& path); ~MainWindow() override;
  static MainWindow* open(const std::string& path, const std::vector<std::string>& select = {});
  static const std::vector<MainWindow*>& all();
  FileView& view();                        // focused pane's current tab
  FileView* other_view();                  // other pane, or nullptr when not split
  void new_tab(const std::string& path), close_tab(), next_tab(int dir); void reopen_tab();
  void toggle_split(), focus_other_pane(), toggle_sidebar(), toggle_preview();
  void focus_command(const std::string& prefill = "");    // command bar: path, ">" action, "/" filter, "?" search
  void focus_path();
  void flash(const std::string& msg, bool error = false); // status line message
  int handle(int) override;
  struct Impl; std::unique_ptr<Impl> d;
private:
  bool on_edge_ = false;
};

// ---------- dialogs.cpp (all non-blocking unless noted) ----------
void dlg_properties(const std::vector<std::string>& paths);              // tabs: general, permissions (chmod), open-with, checksums
void dlg_open_with(const std::vector<std::string>& paths);
void dlg_bulk_rename(const std::vector<std::string>& paths);             // template/find-replace/regex/numbering/case + live preview
void dlg_compress(const std::vector<std::string>& paths, const std::string& dir);
void dlg_themes(); void dlg_fonts(); void dlg_connect(MainWindow&); void dlg_shortcuts(); void dlg_operations();
bool dlg_confirm(const std::string& title, const std::string& msg, const std::string& ok, bool danger); // modal, default = Cancel
bool dlg_text(const std::string& title, const std::string& label, std::string& value);                 // modal

// ---------- run.cpp ----------
void run_load();                                                         // reads the commands and terminal from the config
void execute(MainWindow&, const std::string& path);                      // asks for a program when the file cannot run by itself
void execute_with(MainWindow&, const std::string& path, const std::string& command);  // in a terminal; "" opens the dialog
void make_executable_and_run(MainWindow&, const std::string& path);
void dlg_run_commands();

// ---------- git.cpp ----------
bool git_installed();
GitHead git_here(MainWindow&);                                           // repository of the folder on screen, or of the one selected folder in it
void dlg_git_status(const GitHead&); void dlg_git_checkout(const GitHead&); void dlg_git_clone(MainWindow&, const std::string& dir);
void dlg_git_log(const GitHead&, const std::string& path); void dlg_git_diff(const GitHead&, const std::vector<std::string>& paths);
// Runs git in the background: shows "doing" while it works, then "done" or a window with what went wrong.
void git_do(const std::string& dir, std::vector<std::string> args, const std::string& doing, const std::string& done, Fn after = {});
void git_push(const GitHead&); void git_stage(const GitHead&, const std::vector<std::string>& paths, bool stage);
size_t git_clones();                                                     // still running

void dialogs_install_op_hooks();                                        // conflict prompt + progress

// ---------- preview.cpp ----------
class PreviewPane : public Fl_Group { public: PreviewPane(int,int,int,int); ~PreviewPane() override; void show_path(const std::string&); void clear_path(); struct Impl; private: std::unique_ptr<Impl> d; void resize(int,int,int,int) override; };
// Async decode on a worker, cached to a bounded LRU (default 16 MB). Returns nullptr until ready, then calls ready.
void thumb_request(const std::string& path, int64_t mtime, int px, std::function<void()> ready);
Fl_RGB_Image* thumb_get(const std::string& path, int64_t mtime, int px);

// ---------- clipboard.cpp ----------
void clip_set(const std::vector<std::string>& paths, bool cut);          // internal state + file:// URIs as text to system clipboard
bool clip_has_files(); void clip_paste_into(const std::string& dir); bool clip_is_cut(const std::string& path);
void drop_uris(const std::string& text, const std::string& dir, bool move);
bool own_drag(const std::string& text);                        // false when the dropped text came from another program

// ---------- ipc.cpp: $XDG_RUNTIME_DIR/feather-fm.sock ----------
bool ipc_forward(const std::vector<std::string>& args);                  // true if a running instance took it
void ipc_listen(std::function<void(std::vector<std::string>)> on_args);
}

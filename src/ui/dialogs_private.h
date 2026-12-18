// Shared helpers for the window, sidebar, command bar and dialogs. Private to those files.
#pragma once
#include "ui.h"
#include <FL/Fl_Button.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Widget.H>

namespace tk::ui {
// ---------- small utilities ----------
enum class Al : uint8_t { Left, Right, Center };
// Raw text: never interprets '@' or '&' the way FLTK labels do; shortens with ".." when too wide.
void draw_str(const std::string& s, int x, int y, int w, int h, Fl_Color c, Al al = Al::Left);
int str_w(const std::string& s);
std::vector<std::string> wrap_text(const std::string& s, int w);  // complete: no line is ever dropped or shortened
bool fuzzy(const std::string& pattern, const std::string& text, int& score);
std::string upper(std::string s);
std::string count_of(uint64_t n, const char* noun);            // "1 item", "1,204 items"
void bg(std::function<void()> work);                           // detached worker; report back through tk::post
// A widget reference that becomes null when the widget is destroyed. Call it on the UI thread only, but
// copies may die on any thread (workers hold callbacks), so the tracker itself is freed through post().
template <class T> std::function<T*()> weak_ref(T* w) {
  std::shared_ptr<Fl_Widget_Tracker> t(new Fl_Widget_Tracker(w), [](Fl_Widget_Tracker* p) { post([p] { delete p; }); });
  return [t] { return static_cast<T*>(t->widget()); };
}
std::vector<std::string> uris_to_paths(const std::string& text);
bool is_remote_uri(const std::string& s);

// ---------- widgets ----------
class Label : public Fl_Widget {
public:
  Label(int x, int y, int w, int h, std::string t, Fl_Color c, Al a = Al::Left) : Fl_Widget(x, y, w, h), text_(std::move(t)), c_(c), a_(a) {}
  void set(const std::string& t) { if (t != text_) { text_ = t; redraw(); } }
  void set(const std::string& t, Fl_Color c) { c_ = c; text_ = t; redraw(); }
  void wrap(bool b) { wrap_ = b; }
private:
  void draw() override;
  std::string text_; Fl_Color c_; Al a_; bool wrap_ = false;
};

class Btn : public Fl_Button {            // flat, Enter or Space activates it when focused
public:
  Btn(int x, int y, int w, int h, const char* l, std::function<void()> f, bool danger = false);
  std::function<void()> fn;
private:
  void draw() override; int handle(int) override;
  bool danger_;
};

class TextIn : public Fl_Input {          // themed one-line input with a change callback
public:
  TextIn(int x, int y, int w, int h, std::function<void()> changed = {});
  std::function<void()> changed;
};
void style_input(Fl_Input_& i);

class ListBox : public Fl_Widget {        // virtual list: only visible rows are drawn
public:
  ListBox(int x, int y, int w, int h);
  std::function<void(int row, int x, int y, int w, int h, bool sel)> draw_row;
  std::function<void(int)> on_select, on_activate;
  void set_count(int n); int count() const { return n_; }
  void select(int i, bool notify = true); int selected() const { return sel_; }
  bool takes_focus = true, activate_on_click = false;
  bool key(int k);                        // navigation key; true if used
protected:
  int handle(int) override;
  int at(int my) const { int i = top_ + (my - y() - 1) / theme.row_h; return my > y() && i < n_ ? i : -1; }
private:
  void draw() override;
  int rows() const; void clamp();
  int n_ = 0, sel_ = -1, top_ = 0; bool drag_ = false;
};

class Dialog : public Fl_Double_Window {
public:
  Dialog(int w, int h, const std::string& title);
  ~Dialog() override { *alive = false; }
  void dismiss();                         // hides; non-modal dialogs also free themselves
  bool run_modal();                       // loops until hidden; returns accepted
  void present();                         // end() and show
  std::function<void()> guard(std::function<void()> f);  // f is dropped once the dialog is gone
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);
  Btn* def = nullptr;                     // Enter
  std::function<void()> on_dismiss;       // once, however the dialog closes
  bool accepted = false;
protected:
  int handle(int) override;
private:
  bool modal_run_ = false;
};
struct Metrics { int pad, row, gap, ch; };
Metrics metrics();                        // sizes derived from the theme font

// ---------- operations (dialogs.cpp) ----------
const std::vector<OpStatus>& ops_log();   // active and recently finished, oldest first
std::string ops_summary();                // one-line progress, empty when idle
bool op_live(const OpStatus&);
size_t ops_running();
void conflicts_cancel_all();              // answers every open and queued prompt with CancelAll
void ask_credentials(const std::string& msg, const std::string& user, std::function<void(Credentials)> reply);
void connect_to(MainWindow& w, const std::string& uri);  // mount_uri with prompt, then navigate
void close_all_dialogs();

// ---------- window internals used by actions and the operation hooks (mainwindow.cpp) ----------
OpDone select_when_done(MainWindow* w, const std::string& dir);  // selects results if w still shows dir
void mw_goto_tab(MainWindow&, int index);
void mw_close_other_tabs(MainWindow&);
size_t mw_tab_count(MainWindow&);
void mw_request_close(MainWindow&);
void mw_quit_all();
bool mw_filtered(MainWindow&);
void mw_set_filter(MainWindow&, const std::string&);
void mw_escape(MainWindow&);
void mw_focus_sidebar(MainWindow&);
void mw_ops_changed(const OpStatus*);     // status lines; a finished op also refreshes free space
// Our own title bar instead of the desktop's: Wayland only, off unless chosen.
bool titlebar_possible(); bool titlebar_on(); void titlebar_set(bool on);
void window_move(MainWindow&); void window_menu(MainWindow&); void window_resize(MainWindow&, int edge);   // with the button held
// ---------- dividers: the sidebar's groups (dividers.cpp) ----------
enum class DivKind : uint8_t { Places, Devices, Network, Folders };   // Folders: Bookmarks and the user's own
struct Divider {
  std::string id, name; DivKind kind = DivKind::Folders;
  std::vector<std::string> items;           // Places and Folders: paths, server URIs, "recent:" or "trash:"
  bool fixed() const;                       // always there: Places, Devices, Network
  bool holds() const;                       // takes folders: Places and Folders
};
std::vector<Divider> dividers();            // in sidebar order
void dividers_store(const std::vector<Divider>&);    // saves and tells the sidebars
void dividers_on_change(std::function<void()>);
std::string divider_new(const std::string& name);    // returns its id; goes before Devices
std::string divider_add(const std::string& id, const std::string& path);   // message for the status line
void divider_remove(const std::string& id, const std::string& path);
void dlg_dividers();
MainWindow* mw_active();                  // most recently focused window, or nullptr
void popup_main_menu(MainWindow&, int x, int y);
void popup_add_to(MainWindow&, int x, int y);   // the dividers that take the selected folders
}

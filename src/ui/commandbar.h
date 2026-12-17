#pragma once
#include "dialogs_private.h"
#include <FL/Fl_Group.H>

namespace tk::ui {
class CommandBar : public Fl_Group {
public:
  enum class Mode : uint8_t { Path, Action, Filter, Search };
  CommandBar(MainWindow& win, int x, int y, int w, int h);
  ~CommandBar() override;
  void begin(const std::string& prefill);   // ">" actions, "/" filter, "?" search, "??" content search, else a path
  void begin_path();
  void finish(bool refocus);
  bool editing() const { return editing_; }
  void set_location(const std::string& path, const std::string& title, FileView::Source src);
  void set_git(const GitHead& g);
  ListBox* popup() const { return pop_ && pop_->visible() ? pop_ : nullptr; }
  void place_popup();                       // called by the window layout
private:
  class In;
  struct Seg { int x0, x1; std::string path; };
  void draw() override; int handle(int) override; void resize(int, int, int, int) override;
  void start(Mode m, const std::string& text, bool select_all);
  void text_changed(); void refresh(); void refresh_paths(); void refresh_actions();
  bool key(int k); void accept(); void escape(); void complete(); void take(int row);
  void go_text(const std::string& text); void run_search(); void show_popup(int rows);
  int label_w() const; int nav_w() const; int menu_w() const; int git_w() const; std::string git_text() const;
  static void search_timer(void*); static void blur_check(void*);
  MainWindow& win_; In* in_; ListBox* pop_ = nullptr;
  bool editing_ = false, content_ = false, want_tab_ = false, picked_ = false;
  Mode mode_ = Mode::Path;
  GitHead git_;
  std::string path_, title_; FileView::Source src_ = FileView::Source::Folder;
  std::vector<Seg> segs_;
  std::string dir_; bool dir_ready_ = false; Entries entries_; CancelPtr listing_;
  std::vector<const Entry*> matches_; std::vector<const Action*> acts_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
}

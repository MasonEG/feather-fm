#pragma once
#include "dialogs_private.h"

namespace tk::ui {
class Sidebar : public Fl_Widget {
public:
  Sidebar(MainWindow& win, int x, int y, int w, int h);
  ~Sidebar() override;
  void set_current(const std::string& path);
  void focus_list();                      // keyboard entry point; plain focus navigation skips the sidebar
  static void start();                    // begins monitoring places; call once
  static void refresh_space();
private:
  struct Row { bool header = false, hint = false; std::string label, div; Place place; int y = 0, h = 0; };   // div: the divider's id
  void draw() override; int handle(int) override;
  void rebuild(); void place_rows(); int row_at(int y) const; void clamp(); int content_h() const; void reveal(int i);
  void toggle(int i); void header_menu(int i); void blank_menu();
  void open(int i, bool new_tab); void menu(int i); void drop(int i, const std::string& text); void eject(int i);
  bool on_eject(int i) const;
  static void tick(void*);
  MainWindow& win_; std::vector<Row> rows_; std::string cur_;
  int top_ = 0, hover_ = -1, key_ = -1, drop_ = -1, laid_h_ = 0; bool want_focus_ = false;
};
}

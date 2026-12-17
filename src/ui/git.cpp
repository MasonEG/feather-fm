// Git windows: status and commit, checkout, history, changes and clone. All work goes through git_run and its kin.
#include "widgets.h"
#include <FL/fl_draw.H>
#include <algorithm>
#include <glib.h>

namespace tk::ui {
namespace {
using Args = std::vector<std::string>;
size_t g_clones = 0;

// Read-only text with diff colours.
class TextPane : public ListBox {
public:
  TextPane(int x, int y, int w, int h) : ListBox(x, y, w, h) {
    draw_row = [this](int r, int rx, int ry, int rw, int rh, bool s) {
      const std::string& l = lines_[(size_t)r]; auto is = [&](const char* p) { return l.rfind(p, 0) == 0; };
      Fl_Color c = s ? theme.sel_fg : !diff_ ? theme.text : is("@@") ? theme.heading : is("diff ") || is("index ") || is("+++") || is("---") || is("commit ") ? theme.dim : is("+") ? theme.good : is("-") ? theme.bad : theme.text;
      fl_font(theme.mono_font, theme.size); draw_str(l, rx, ry, rw, rh, c); fl_font(theme.font, theme.size);
    };
  }
  void set(const std::string& t, bool diff = true) {
    lines_.clear(); diff_ = diff; std::string l;
    for (size_t i = 0; i < t.size() && lines_.size() < 20000; ++i) {
      if (t[i] == '\n') { lines_.push_back(std::move(l)); l.clear(); }
      else if (t[i] == '\t') do l += ' '; while ((l.size() - (diff_ ? 1 : 0)) % 4);
      else if (l.size() < 2000) l += t[i];
    }
    if (!l.empty()) lines_.push_back(std::move(l));
    if (lines_.size() >= 20000) lines_.push_back("(only the first 20,000 lines are shown)");
    select(-1, false); set_count(0); set_count((int)lines_.size());
  }
private:
  std::vector<std::string> lines_; bool diff_ = true;
};

// Path below the repository, "." for the repository itself.
std::string relative(const std::string& root, const std::string& p) { const size_t n = root == "/" ? 1 : root.size() + 1; return p == root ? "." : p.size() > n && p.rfind(root, 0) == 0 && p[n - 1] == '/' ? p.substr(n) : p; }
Args diff_args(Args rest) { Args a = {"diff", "--no-ext-diff", "--no-textconv"}; a.insert(a.end(), rest.begin(), rest.end()); return a; }
void changed() { mw_git_changed(); }

void dlg_failed(const std::string& what, const std::string& dir, const Args& args, const GitResult& r) {
  Metrics m = metrics(); std::string msg = r.err;
  if (r.auth) msg += "\n\nGit needs a password, passphrase or host key check, which it can only ask for in a terminal.";
  int w = 76 * m.ch, th = message_height(msg, w - 2 * m.pad, 16);
  auto* d = new Dialog(w, m.pad * 3 + th + m.row + 2, what);
  add_message(m.pad, m.pad, w - 2 * m.pad, 16, msg, theme.text);
  Buttons b{w - m.pad, d->h() - m.pad - m.row - 2};
  auto* close = b.add("Close", [d] { d->dismiss(); }); d->def = close;
  if (r.auth) d->def = b.add("Run in terminal", [=] { Args a = {"git"}; a.insert(a.end(), args.begin(), args.end()); run_in_terminal(dir, a, report_error("Terminal")); d->dismiss(); });
  d->def->take_focus();
  d->present();
}

// ===================================================================== status and commit
class StatusDialog : public Dialog {
public:
  explicit StatusDialog(const GitHead& g) : Dialog(100 * metrics().ch, 36 * theme.row_h + 4 * metrics().row, "Git status: " + to_utf8_display(basename_of(g.root))), root_(g.root), head_(g) {
    Metrics m = metrics(); const int W = w() - 2 * m.pad; int y = m.pad;
    Buttons top{w() - m.pad, y}; auto* sw = top.add("Checkout...", [this] { dlg_git_checkout(head_); });
    branch_ = new Label(m.pad, y, sw->x() - 2 * m.pad, m.row, "Reading...", theme.heading); y += m.row + 2 + m.gap;
    int by = h() - m.pad - m.row - 2, my = by - m.pad - m.row, lh = (my - m.gap - y) * 2 / 5;
    list_ = new List(*this, m.pad, y, W, lh); text_ = new TextPane(m.pad, y + lh + m.gap, W, my - 2 * m.gap - y - lh);
    list_->draw_row = [this](int r, int x, int y, int w, int h, bool s) { row(changes_[(size_t)r], x, y, w, h, s); };
    list_->on_select = [this](int) { diff(); };
    list_->on_activate = [this](int r) { open_files({join(root_, changes_[(size_t)r].path)}, "", report_error("Open")); };
    Form f(m.pad, my, W, 10); msg_ = f.input("MESSAGE", "", [this] { state(); });
    Buttons b{w() - m.pad, by};
    commit_ = b.add("Commit (000 files)", [this] { commit(); }); def = commit_;
    push_ = b.add("Push", [this] { git_push(head_); }); b.add("Pull", [this] { go({"pull", "--ff-only"}, "Pulling", "Pulled: up to date"); });
    all_ = b.add("Unstage all", [this] { all_staged() ? go({"reset", "-q"}, "", "") : go({"add", "-A"}, "", ""); });
    b.add("Refresh", [this] { refresh(); });
    resizable(text_); list_->take_focus(); state(); refresh();
  }
  void refresh() {
    last_ = g_get_monotonic_time();
    git_status(root_, [this, a = alive](GitStatus s, std::string err) { if (*a) show_status(std::move(s), err); });
  }
  const std::string& root() const { return root_; }
private:
  class List : public ListBox {
  public:
    List(StatusDialog& d, int x, int y, int w, int h) : ListBox(x, y, w, h), d_(d) {}
  private:
    int handle(int e) override {
      if (e == FL_KEYBOARD && Fl::event_key() == ' ' && selected() >= 0) { d_.toggle(selected()); return 1; }
      const bool box = e == FL_PUSH && Fl::event_x() < x() + 5 + 3 * metrics().ch;
      if (box) { Fl::event_clicks(0); int r = ListBox::handle(e); if (int i = at(Fl::event_y()); i >= 0) d_.toggle(i); return r; }
      return ListBox::handle(e);
    }
    StatusDialog& d_;
  };
  static bool staged(const GitChange& c) { return !c.conflict && c.index != '.' && c.index != '?'; }
  static bool whole(const GitChange& c) { return staged(c) && c.work == '.'; }
  bool all_staged() const { return !changes_.empty() && std::all_of(changes_.begin(), changes_.end(), whole); }
  void row(const GitChange& c, int x, int y, int w, int h, bool s) {
    int ch = metrics().ch, b = std::min(h - 5, theme.size), by = y + (h - b) / 2;
    line_box(x, by, b, b, s ? theme.sel_fg : theme.dim, 0);
    if (whole(c)) fill_box(x + 3, by + 3, b - 6, b - 6, s ? theme.sel_fg : theme.accent, 0); else if (staged(c)) fill_box(x + 3, by + b / 2 - 1, b - 6, 2, s ? theme.sel_fg : theme.accent, 0);
    char k = c.index == 'A' || c.index == 'R' || c.index == 'C' ? c.index : c.work != '.' ? c.work : c.index;
    const char* word = c.conflict ? "conflict" : k == '?' || k == 'A' ? "new" : k == 'D' ? "deleted" : k == 'R' ? "renamed" : k == 'C' ? "copied" : k == 'T' ? "type" : "modified";
    draw_str(word, x + 3 * ch, y, 10 * ch, h, s ? theme.sel_fg : c.conflict || k == 'D' ? theme.bad : k == '?' || k == 'A' ? theme.good : theme.heading);
    draw_str(c.from.empty() ? c.path : c.from + " -> " + c.path, x + 13 * ch, y, w - 13 * ch, h, s ? theme.sel_fg : theme.text);
  }
  void show_status(GitStatus s, const std::string& err) {
    if (!err.empty()) { branch_->set(err, theme.bad); changes_.clear(); list_->set_count(0); text_->set(err, false); state(); return; }
    const int at = list_->selected(); std::string sel = at >= 0 && at < (int)changes_.size() ? changes_[(size_t)at].path : "";
    std::string t = (s.detached ? "Not on a branch (" + head_.branch + ")" : s.branch);
    if (s.unborn) t += "   no commits yet";
    if (s.ahead) t += "   " + std::to_string(s.ahead) + " to push";
    if (s.behind) t += "   " + std::to_string(s.behind) + " to pull";
    if (!s.upstream.empty() && !s.ahead && !s.behind) t += "   level with " + s.upstream;
    if (s.upstream.empty() && !s.unborn && !s.detached) t += "   not published";
    if (!s.state.empty()) t += "   " + s.state;
    branch_->set(t, s.state.empty() ? theme.heading : theme.bad);
    head_.branch = s.detached ? head_.branch : s.branch; changes_ = std::move(s.changes);
    if (s.cut) branch_->set(t + "   (too many changes to show them all)", theme.bad);
    int r = changes_.empty() ? -1 : 0; for (size_t i = 0; i < changes_.size(); ++i) if (changes_[i].path == sel) r = (int)i;
    list_->set_count((int)changes_.size()); list_->select(r, false); diff(); state();
  }
  void state() {
    size_t n = (size_t)std::count_if(changes_.begin(), changes_.end(), staged); bool ready = n && msg_->size() && !busy_;
    commit_->copy_label(n ? ("Commit (" + count_of(n, "file") + ")").c_str() : "Commit"); ready ? commit_->activate() : commit_->deactivate();
    all_->copy_label(all_staged() ? "Unstage all" : "Stage all"); changes_.empty() || busy_ ? all_->deactivate() : all_->activate(); commit_->redraw(); all_->redraw();
  }
  void diff() {
    int i = list_->selected(); if (job_) job_->flag = true;
    if (i < 0) { text_->set(changes_.empty() ? "Nothing to commit: no files have changed." : "", false); return; }
    const GitChange c = changes_[(size_t)i]; Args a;
    if (c.index == '?' && c.path.back() == '/') { text_->set("A new folder. Stage it to see its files.", false); return; }
    // A new file is compared with nothing; before the first commit there is no HEAD to compare with.
    if (c.index == '?') a = diff_args({"--no-index", "--", "/dev/null", c.path}); else if (c.index == 'A') a = diff_args({"--cached", "--", c.path}); else a = diff_args({"HEAD", "--", c.path});
    if (!c.from.empty()) a = diff_args({"-M", "HEAD", "--", c.from, c.path});
    job_ = git_run(root_, a, [this, a = alive, p = c.path](GitResult r) {
      int i; if (!*a || r.cancelled || (i = list_->selected()) < 0 || changes_[(size_t)i].path != p) return;
      text_->set(!r.out.empty() ? r.out : r.err.empty() ? "No difference in content." : r.err, !r.out.empty());
    });
  }
  void toggle(int i) {
    if (busy_ || i >= (int)changes_.size()) return;
    const GitChange& c = changes_[(size_t)i]; Args a = whole(c) ? Args{"reset", "-q", "--", c.path} : Args{"add", "-A", "--", c.path};
    if (!c.from.empty() && whole(c)) a.push_back(c.from);
    go(a, "", "");
  }
  void commit() { go({"commit", "-m", msg_->value()}, "Committing", "Committed", [this] { msg_->value(""); list_->take_focus(); }); }
  void go(Args args, const std::string& doing, const std::string& done, std::function<void()> then = {}) {
    if (busy_) return;
    busy_ = true; state(); if (!doing.empty()) branch_->set(doing + "...", theme.dim);
    git_run(root_, args, [=, this, a = alive](GitResult r) {
      changed(); if (!r.ok && !r.cancelled) dlg_failed("Git " + args[0], root_, args, r); else if (!done.empty()) report(done, false);
      if (!*a) return;
      busy_ = false; if (r.ok && then) then(); refresh(); state();
    });
  }
  int handle(int e) override {              // files are usually edited elsewhere: look again on return
    if (e == FL_FOCUS && !busy_ && g_get_monotonic_time() - last_ > 1000000) refresh();
    if (e == FL_KEYBOARD && Fl::event_key() == FL_F + 5) { refresh(); return 1; }
    return Dialog::handle(e);
  }
  std::string root_; GitHead head_; std::vector<GitChange> changes_; CancelPtr job_; bool busy_ = false; gint64 last_ = 0;
  Label* branch_; List* list_; TextPane* text_; TextIn* msg_; Btn *commit_, *push_, *all_;
};
std::vector<StatusDialog*>& status_open() { static auto* v = new std::vector<StatusDialog*>; return *v; }
void refresh_status() { for (auto* d : status_open()) d->refresh(); }
}  // namespace

bool git_installed() { static const bool yes = [] { char* p = g_find_program_in_path("git"); g_free(p); return p != nullptr; }(); return yes; }
size_t git_clones() { return g_clones; }

// Asked many times while a menu is built, so answers are kept for a moment.
GitHead git_here(MainWindow& w) {
  struct Kept { std::string path; GitHead head; gint64 at; }; static auto* kept = new std::vector<Kept>;
  auto look = [](const std::string& p) {
    gint64 now = g_get_monotonic_time();
    std::erase_if(*kept, [&](auto& k) { return now - k.at > 500000; });
    for (auto& k : *kept) if (k.path == p) return k.head;
    kept->push_back({p, git_head_wait(p, 60), now}); return kept->back().head;
  };
  FileView& v = w.view(); using Src = FileView::Source;
  if (v.source() == Src::Trash) return {};
  auto sel = v.stats().selected ? v.selected_paths() : std::vector<std::string>{};
  std::string at = v.source() == Src::Folder ? v.path() : sel.empty() ? "" : parent(sel[0]);
  if (at.empty() || at[0] != '/') return {};
  GitHead g = look(at);
  if (!g && sel.size() == 1 && v.selected_entries()[0].is_dir()) g = look(sel[0]);
  return g;
}

void git_do(const std::string& dir, Args args, const std::string& doing, const std::string& done, Fn after) {
  report(doing + "...", false);
  git_run(dir, args, [=](GitResult r) {
    changed(); refresh_status();
    if (!r.ok) { report(doing + " failed", true); dlg_failed("Git " + args[0], dir, args, r); return; }
    report(done, false); if (after) after();
  }, [=](std::string l) { report(doing + ": " + l, false); });
}
void git_push(const GitHead& g) {
  git_status(g.root, [g](GitStatus s, std::string err) {
    if (!err.empty() || s.detached || s.unborn) { report("Push: " + (!err.empty() ? err : s.unborn ? "there are no commits yet" : "check out a branch first"), true); return; }
    if (!s.upstream.empty()) { git_do(g.root, {"push", "--progress"}, "Pushing", "Pushed " + s.branch); return; }
    git_run(g.root, {"remote"}, [g, s](GitResult r) {
      std::string first = r.out.substr(0, r.out.find('\n')), to = ("\n" + r.out).find("\norigin\n") != std::string::npos ? "origin" : first;
      if (to.empty()) { report("Push: this repository has no remote", true); return; }
      if (dlg_confirm("Publish branch", "\"" + s.branch + "\" is not on a server yet. Push it to " + to + "?", "Push", false))
        git_do(g.root, {"push", "--progress", "--set-upstream", to, s.branch}, "Pushing", "Published " + s.branch);
    });
  });
}
void git_stage(const GitHead& g, const std::vector<std::string>& paths, bool stage) {
  Args a = stage ? Args{"add", "-A", "--"} : Args{"reset", "-q", "--"}; size_t bytes = 0;
  for (auto& p : paths) { a.push_back(relative(g.root, p)); bytes += p.size() + 9; }
  if (bytes > 1500000) { report("Too many items at once; stage their folder instead", true); return; }   // the system's limit for one command
  git_do(g.root, a, stage ? "Staging" : "Unstaging", count_of(paths.size(), "item") + (stage ? " staged" : " unstaged"));
}

void dlg_git_status(const GitHead& g) {
  if (!g) return;
  for (auto* d : status_open()) if (d->root() == g.root) { d->show(); d->refresh(); return; }
  auto* d = new StatusDialog(g); status_open().push_back(d);
  d->on_dismiss = [d] { std::erase(status_open(), d); };
  d->present();
}

void dlg_git_checkout(const GitHead& g) {
  if (!g) return;
  Metrics m = metrics(); auto* d = new Dialog(84 * m.ch, 24 * theme.row_h + 2 * m.row, "Git checkout: " + to_utf8_display(basename_of(g.root)));
  struct Row { int branch; std::string make, other; };                          // a branch, a new branch, or any tag or commit
  struct State { std::vector<GitBranch> all; std::vector<Row> rows; bool busy = false; std::string now; };
  auto st = std::make_shared<State>(); st->now = g.branch; const int W = d->w() - 2 * m.pad;
  int by = d->h() - m.pad - m.row - 2, top = m.pad + m.row + m.gap;
  auto* list = new ListBox(m.pad, top, W, by - m.pad - m.row - top);
  auto* msg = new Label(m.pad, by - m.pad - m.row + m.gap, W, m.row, "Type to find a branch, or to name a new one.", theme.dim);
  list->draw_row = [st](int r, int x, int y, int w, int h, bool s) {
    const Row& o = st->rows[(size_t)r]; int c = metrics().ch, n = w * 2 / 5, t = 16 * c; auto col = [&](Fl_Color k) { return s ? theme.sel_fg : k; };
    if (!o.make.empty()) { draw_str("Create branch \"" + o.make + "\" from " + st->now, x, y, w, h, col(theme.good)); return; }
    if (!o.other.empty()) { draw_str("Check out \"" + o.other + "\", a tag or commit", x, y, w, h, col(theme.text)); return; }
    const GitBranch& b = st->all[(size_t)o.branch];
    draw_str(b.name, x, y, n - c, h, col(b.current ? theme.accent : b.remote ? theme.dim : theme.text));
    draw_str(b.current ? "current" : b.when, x + n, y, t - c, h, col(b.current ? theme.good : theme.dim)); draw_str(b.subject, x + n + t, y, w - n - t, h, col(theme.dim));
  };
  auto filter = std::make_shared<std::function<void()>>();
  auto* in = new FilterIn(list, [filter] { if (*filter) (*filter)(); }); in->resize(m.pad, m.pad, W, m.row);
  *filter = [=] {
    std::string q = in->value(); size_t a = q.find_first_not_of(' '), z = q.find_last_not_of(' '); q = a == q.npos ? "" : q.substr(a, z - a + 1);
    std::vector<std::pair<int, int>> hits; bool exact = false;
    for (size_t i = 0; i < st->all.size(); ++i) {
      const GitBranch& b = st->all[i]; int score = 0;
      if (b.remote && std::any_of(st->all.begin(), st->all.end(), [&](auto& l) { return !l.remote && l.name == b.name.substr(b.name.find('/') + 1); })) continue;
      if (!b.remote && b.name == q) exact = true;
      if (q.empty() || fuzzy(q, b.name, score)) hits.emplace_back(b.name == q ? 1000 : score, (int)i);
    }
    if (!q.empty()) std::stable_sort(hits.begin(), hits.end(), [](auto& x, auto& y) { return x.first > y.first; });
    st->rows.clear(); for (auto& h : hits) st->rows.push_back({h.second, "", ""});
    if (!q.empty() && !exact && q.find(' ') == q.npos) { st->rows.push_back({-1, q, ""}); st->rows.push_back({-1, "", q}); }
    list->set_count((int)st->rows.size()); list->select(st->rows.empty() ? -1 : 0);
  };
  auto go = [=] {
    int r = list->selected(); if (r < 0 || st->busy) return;
    const Row o = st->rows[(size_t)r]; Args a; std::string to;
    if (!o.make.empty()) a = {"checkout", "-b", to = o.make};
    else if (!o.other.empty()) a = {"checkout", "--detach", to = o.other};       // --detach never takes a file name
    else {
      const GitBranch& b = st->all[(size_t)o.branch]; to = b.name;
      if (b.current) { d->dismiss(); return; }
      if (b.remote) { to = b.name.substr(b.name.find('/') + 1); a = {"checkout", "--track", b.name}; } else a = {"checkout", b.name, "--"};
    }
    if (to[0] == '-') { msg->set("A name cannot start with a dash.", theme.bad); return; }
    st->busy = true; msg->set("Checking out " + to + "...", theme.dim);
    git_run(g.root, a, [=, alive = d->alive](GitResult x) {
      changed(); refresh_status();
      if (!*alive) { if (!x.ok) dlg_failed("Git checkout", g.root, a, x); return; }
      st->busy = false;
      if (x.ok) { report("Now on " + to, false); d->dismiss(); return; }
      msg->set("Nothing was changed.", theme.bad); dlg_failed("Git checkout", g.root, a, x);
    });
  };
  list->on_activate = [go](int) { go(); };
  Buttons b{d->w() - m.pad, by}; d->def = b.add("Checkout", go); b.add("Cancel", [d] { d->dismiss(); });
  git_branches(g.root, [=, a = d->alive](std::vector<GitBranch> v, std::string err) {
    if (!*a) return;
    if (!err.empty()) msg->set(err, theme.bad); else if (v.empty()) msg->set("There are no commits yet, so no branches.", theme.dim);
    for (auto& x : v) if (x.current) st->now = x.name;
    st->all = std::move(v); (*filter)();
  });
  d->resizable(list); in->take_focus(); d->present();
}

void dlg_git_log(const GitHead& g, const std::string& path) {
  if (!g) return;
  std::string rel = path.empty() || path == g.root ? "" : relative(g.root, path);
  Metrics m = metrics(); auto* d = new Dialog(110 * m.ch, 38 * theme.row_h, "Git history: " + to_utf8_display(rel.empty() ? basename_of(g.root) : rel));
  struct State { std::vector<GitCommit> v; CancelPtr job; }; auto st = std::make_shared<State>(); const int W = d->w() - 2 * m.pad;
  int by = d->h() - m.pad - m.row - 2, lh = (by - 2 * m.pad) * 2 / 5;
  auto* list = new ListBox(m.pad, m.pad, W, lh); auto* text = new TextPane(m.pad, m.pad + lh + m.gap, W, by - 2 * m.pad - lh - m.gap);
  list->draw_row = [st](int r, int x, int y, int w, int h, bool s) {
    const GitCommit& c = st->v[(size_t)r]; int k = metrics().ch, a = 10 * k, t = 18 * k, n = 18 * k; auto col = [&](Fl_Color f) { return s ? theme.sel_fg : f; };
    draw_str(c.hash, x, y, a - k, h, col(theme.heading)); draw_str(c.when, x + a, y, t - k, h, col(theme.dim)); draw_str(c.author, x + a + t, y, n - k, h, col(theme.dim)); draw_str(c.subject, x + a + t + n, y, w - a - t - n, h, col(theme.text));
  };
  list->on_select = [=, a = d->alive](int r) {
    if (st->job) st->job->flag = true;
    if (r < 0) return;
    Args q = {"show", "--no-ext-diff", "--no-textconv", "--no-show-signature", "--stat", "--patch", st->v[(size_t)r].hash, "--"}; if (!rel.empty()) q.push_back(rel);
    st->job = git_run(g.root, q, [=](GitResult x) { if (*a && !x.cancelled) text->set(x.ok ? x.out : x.err, x.ok); });
  };
  Buttons b{d->w() - m.pad, by}; d->def = b.add("Close", [d] { d->dismiss(); });
  b.add("Copy hash", [=] { int r = list->selected(); if (r >= 0) { auto& h = st->v[(size_t)r].hash; Fl::copy(h.c_str(), (int)h.size(), 1); report("Copied " + h, false); } });
  text->set("Reading...", false);
  git_log(g.root, rel, [=, a = d->alive](std::vector<GitCommit> v, std::string err) {
    if (!*a) return;
    st->v = std::move(v); text->set(!err.empty() ? err : st->v.empty() ? "No commits." : "", false); list->set_count((int)st->v.size()); if (!st->v.empty()) list->select(0);
  });
  d->resizable(text); list->take_focus(); d->present();
}

void dlg_git_diff(const GitHead& g, const std::vector<std::string>& paths) {
  if (!g) return;
  Metrics m = metrics(); auto* d = new Dialog(100 * m.ch, 34 * theme.row_h, "Git changes: " + to_utf8_display(paths.empty() ? basename_of(g.root) : names_of(paths)));
  int by = d->h() - m.pad - m.row - 2; auto* text = new TextPane(m.pad, m.pad, d->w() - 2 * m.pad, by - 2 * m.pad); text->set("Reading...", false);
  Buttons b{d->w() - m.pad, by}; d->def = b.add("Close", [d] { d->dismiss(); }); b.add("Status...", [=] { dlg_git_status(g); d->dismiss(); });
  Args a = diff_args({"--stat", "--patch", "HEAD", "--"}); for (auto& p : paths) a.push_back(relative(g.root, p));
  git_run(g.root, a, [=, alive = d->alive](GitResult r) {
    if (*alive) text->set(!r.ok ? r.err : r.out.empty() ? "No changes since the last commit. New files appear here once they are staged." : r.out, r.ok && !r.out.empty());
  });
  d->resizable(text); text->take_focus(); d->present();
}

void dlg_git_clone(MainWindow& w, const std::string& dir) {
  Metrics m = metrics(); auto* d = new Dialog(76 * m.ch, 6 * m.row + 5 * m.gap + 4 * theme.row_h + 3 * m.pad, "Git clone");
  struct State { CancelPtr job; std::string source, dest, derived; bool ok = false; }; auto st = std::make_shared<State>();
  Form f(m.pad, m.pad, d->w() - 2 * m.pad, 10); auto upd = std::make_shared<std::function<void()>>(); auto call = [upd] { if (*upd) (*upd)(); };
  auto* from = f.input("FROM", "", call); auto* into = f.input("INTO", dir, call); auto* name = f.input("FOLDER", "", call);
  auto* latest = new Toggle(f.fx(), f.y, f.fw(), m.row, "Only the latest version, without history", false); f.next();
  auto* subs = new Toggle(f.fx(), f.y, f.fw(), m.row, "Include submodules", false); f.next(m.gap);
  auto* msg = new Label(f.x, f.y, f.w, 4 * theme.row_h, "", theme.dim); msg->wrap(true);
  Buttons b{d->w() - m.pad, d->h() - m.pad - m.row - 2};
  auto args = [=] { return git_clone_args(st->source, st->dest, latest->value(), subs->value()); };
  auto go = std::make_shared<std::function<void()>>();
  Btn* clone = d->def = b.add("Clone", [go] { auto f = *go; f(); }); b.add("Cancel", [d] { d->dismiss(); });
  Btn* term = b.add("Clone in terminal", [=] { Args a = {"git"}; for (auto& x : args()) a.push_back(x); run_in_terminal(parent(st->dest), a, report_error("Terminal")); d->dismiss(); });
  term->hide();
  *upd = [=] {
    st->source = git_clone_source(from->value()); term->hide();
    std::string own = git_clone_name(st->source);
    if (name->value() == st->derived) name->value(own.c_str());   // follows the address until it is edited
    st->derived = own;
    std::string n = name->value(); st->dest = join(expand_path(into->value(), dir), n);
    st->ok = !st->source.empty() && !n.empty() && n != "." && n != ".." && n.find('/') == n.npos;
    st->ok ? clone->activate() : clone->deactivate(); clone->redraw();
    msg->set(st->ok ? "Clones " + st->source + "\ninto " + st->dest : "Enter an address, or owner/name for GitHub.", theme.dim);
  };
  auto busy = [=](bool on) { for (Fl_Widget* x : std::initializer_list<Fl_Widget*>{from, into, name, latest, subs, clone}) { on ? x->deactivate() : x->activate(); x->redraw(); } };
  *go = [=, win = weak_ref(&w)] {
    if (!st->ok || st->job) return;
    busy(true); msg->set("Starting...", theme.dim); ++g_clones;
    st->job = git_run(parent(st->dest), args(), [=, a = d->alive, dest = st->dest](GitResult r) {
      --g_clones; MainWindow* x = win(); if (!x) x = mw_active();
      if (r.ok) { if (x) { x->new_tab(dest); x->flash("Cloned into " + dest); } if (*a) d->dismiss(); return; }
      if (!*a) { if (x) x->flash(r.cancelled ? "Clone cancelled" : "Clone failed: " + r.err, !r.cancelled); return; }
      st->job.reset(); busy(false);
      std::string e; size_t at = r.err.find("fatal: "); e = at == r.err.npos ? r.err : r.err.substr(at + 7);
      if (r.auth) { e += "\nGit needs a password or host key check, which it can only ask for in a terminal."; term->show(); }
      msg->set(e, theme.bad); d->redraw();
    }, [=, a = d->alive](std::string l) { if (*a && st->job) msg->set(l, theme.text); });
  };
  d->on_dismiss = [st] { if (st->job) st->job->flag = true; };
  (*upd)(); from->take_focus(); d->present();
}
}  // namespace tk::ui

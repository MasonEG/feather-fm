#include "fileview_private.h"
#include <array>
#include <FL/Fl_Input.H>
#include <FL/Fl_Menu_Button.H>
#include <FL/Fl_Scrollbar.H>
#include <FL/Fl_Tooltip.H>
#include <FL/fl_draw.H>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fnmatch.h>
#include <glib.h>
#include <malloc.h>
#include <numeric>
#include <optional>
#include <sys/stat.h>
#include <unordered_set>

namespace tk::ui {
namespace {
using Index = std::vector<uint32_t>;
using Clock = std::chrono::steady_clock;
constexpr size_t kAsyncSort = 8000;             // larger folders are sorted off the UI thread
constexpr size_t kHistory = 100;

// Per-row data that plain folders do not need: search hits, trash items and recent files.
struct Extra { std::string path, aux; int64_t when = 0; };       // aux: snippet or original path
using Extras = std::shared_ptr<std::vector<Extra>>;

// ---------- columns (shared by all views, persisted) ----------
enum ColId { cPlace, cSize, cType, cTime, cMode, cOwner, kCols };
struct ColDef { const char *key, *title; int chars; int sort; bool right; };
constexpr ColDef kDefs[kCols] = {
  {"place", "LOCATION", 30, -1, false}, {"size", "SIZE", 9, int(SortKey::Size), true}, {"type", "TYPE", 7, int(SortKey::Type), false},
  {"modified", "MODIFIED", 17, int(SortKey::Modified), false}, {"permissions", "PERMS", 11, int(SortKey::Mode), false}, {"owner", "OWNER", 14, -1, false}};
struct ColState { bool on = true; int w10 = 0; };                 // width in tenths of a character, so zoom scales it
ColState* cols() {
  static ColState c[kCols];
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    for (int i = 0; i < kCols; i++) {
      c[i].w10 = kDefs[i].chars * 10;
      int on = 1, w = 0;
      if (sscanf(cfg(std::string("column.") + kDefs[i].key, "").c_str(), "%d:%d", &on, &w) == 2) { c[i].on = on != 0; c[i].w10 = std::clamp(w, 30, 2000); }
    }
  }
  return c;
}
void save_col(int i) { cfg_set(std::string("column.") + kDefs[i].key, std::to_string(cols()[i].on ? 1 : 0) + ":" + std::to_string(cols()[i].w10)); }

std::vector<FileView*>& views() { static std::vector<FileView*> v; return v; }

std::string fold(std::string_view s) {
  bool ascii = true;
  for (unsigned char c : s) ascii &= c < 0x80;
  std::string o(s);
  if (ascii) { for (char& c : o) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32); return o; }
  const std::string u = to_utf8_display(o);
  gchar* f = g_utf8_casefold(u.c_str(), static_cast<gssize>(u.size()));
  o = f; g_free(f);
  return o;
}
bool is_glob(const std::string& s) { return s.find_first_of("*?") != std::string::npos; }

struct Matcher {                                                  // needle is folded once; ASCII names need no allocation
  std::string needle; bool glob;
  explicit Matcher(const std::string& q) : needle(fold(q)), glob(is_glob(q)) {}
  bool operator()(const std::string& name) const {
    if (glob) return fnmatch(needle.c_str(), fold(name).c_str(), 0) == 0;
    if (needle.empty()) return true;
    for (unsigned char c : name) if (c >= 0x80) return fold(name).find(needle) != std::string::npos;
    return std::search(name.begin(), name.end(), needle.begin(), needle.end(),
                       [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a + 32 : a) == b; }) != name.end();
  }
};

Index make_order(const std::vector<Entry>& e, const std::vector<Extra>* x, std::optional<Sort> s, bool by_when) {
  Index o(e.size());
  std::iota(o.begin(), o.end(), 0u);
  if (!s) return o;
  if (by_when && x && s->key == SortKey::Modified) {
    const bool desc = s->desc;
    std::sort(o.begin(), o.end(), [&](uint32_t a, uint32_t b) { const int64_t p = (*x)[a].when, q = (*x)[b].when; return p != q ? (desc ? p > q : p < q) : a < b; });
  } else {
    std::sort(o.begin(), o.end(), [&](uint32_t a, uint32_t b) {
      if (entry_less(e[a], e[b], *s)) return true;
      return a < b && !entry_less(e[b], e[a], *s);
    });
  }
  return o;
}

std::string norm(std::string p, const std::string& cwd) {
  if (p.rfind("trash:", 0) == 0) return "trash:";
  if (p.rfind("recent:", 0) == 0) return "recent:";
  if (p.empty()) return home_dir();
  if (p[0] != '/') p = expand_path(p, cwd.empty() || cwd[0] != '/' ? home_dir() : cwd);
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  return p;
}

bool ctrl_down() { return Fl::event_state(FL_CTRL) || Fl::get_key(FL_Control_L) || Fl::get_key(FL_Control_R); }
bool shift_down() { return Fl::event_state(FL_SHIFT) || Fl::get_key(FL_Shift_L) || Fl::get_key(FL_Shift_R); }
// glibc keeps the memory of a huge listing unless asked. Delayed, so cancelled listings have let go of theirs too.
void trim_soon() {
  const Fl_Timeout_Handler trim = [](void*) { io_task([] { malloc_trim(0); }); };
  static const Fl_Timeout_Handler once = trim;
  Fl::remove_timeout(once);
  Fl::add_timeout(1.0, once);
}
MainWindow* main_of(const Fl_Widget* w) { return dynamic_cast<MainWindow*>(w->top_window()); }
}

struct FileView::Impl {
  FileView* v;
  std::shared_ptr<char> alive = std::make_shared<char>();
  Fl_Scrollbar* bar = nullptr;

  // location
  Source src = Source::Folder;
  std::string path;
  SearchOpts search;
  struct Place { std::string path, cursor; int scroll = 0; std::optional<SearchOpts> search; };
  std::vector<Place> hist; size_t at = 0;

  // model: entries never move; `order` is the sorted index, `sub` the visible subset when something is hidden
  Entries ents = std::make_shared<std::vector<Entry>>();
  Extras extra;
  Index order, sub; bool subset = false;
  std::vector<bool> sel;
  int cursor = -1, anchor = -1;                                  // rows
  uint64_t user_seq = 0;                                         // bumped by every selection change the user makes
  Stats st; std::string notice;                                  // notice: a failed open, shown through Stats::error until the next action
  std::unordered_set<std::string> pending;                       // names (folders) or paths to select when they appear
  std::string restore_cursor; int restore_scroll = -1;

  // loading
  uint64_t gen = 0, sort_gen = 0;
  CancelPtr job;
  std::vector<std::unique_ptr<Watch>> watches;
  bool recent_retry = false, loading = false, fresh = false, dirty = false, slow = false, partial = false;
  Entries next; Extras next_extra;                               // listed, waiting for an async sort
  Clock::time_point started; double last_cost = 0;

  Sort sort; std::optional<Sort> special;                        // special: trash/recent order, none = natural
  std::string filter; bool hidden = false; ViewMode mode = ViewMode::List;

  // interaction
  enum class Press : uint8_t { None, Item, Rubber, Resize, Header, Dead };
  Press press = Press::None;
  int px = 0, py = 0, press_row = -1, press_col = -1, mx = 0, my = 0;
  bool drop_others = false, toggle = false;
  int rx0 = 0, ry0 = 0; std::vector<bool> base;                  // rubber band start, in content coordinates
  std::string last_click;
  std::string find; Clock::time_point find_at{};
  bool dnd_over = false, dropping = false; int dnd_row = -1;
  int tip_row = -1; std::string tip;
  int scroll = 0;
  Fl_Input* edit = nullptr; std::string edit_name; int edit_row = -1;
  std::unordered_set<std::string> asked; int asked_scroll = -1;  // thumbnails requested at this scroll position

  explicit Impl(FileView* w) : v(w) {}
  ~Impl() {
    if (job) job->flag = true;
    for (auto t : {tick_slow, tick_refresh, tick_batch, tick_autoscroll, tick_find, tick_edit}) Fl::remove_timeout(t, this);
  }
  template <class F> auto guard(F f) {                           // drops results for a closed view or an older location
    return [this, f, g = gen, w = std::weak_ptr<char>(alive)](auto&&... a) { if (!w.expired() && g == gen) f(std::forward<decltype(a)>(a)...); };
  }

  // ---------- model access ----------
  const Index& rows() const { return subset ? sub : order; }
  int count() const { return static_cast<int>(rows().size()); }
  uint32_t idx(int r) const { return rows()[static_cast<size_t>(r)]; }
  const Entry& ent(int r) const { return (*ents)[idx(r)]; }
  std::string full(uint32_t i) const { return extra ? (*extra)[i].path : join(path, (*ents)[i].name); }
  const std::string& key(uint32_t i) const { return extra ? (*extra)[i].path : (*ents)[i].name; }
  bool selected(int r) const { return sel[idx(r)]; }
  Sort active_sort() const { return src == Source::Trash || src == Source::Recent ? special.value_or(Sort{SortKey::Modified, true, false}) : sort; }
  std::optional<Sort> order_by() const { if (src == Source::Recent) return special; return active_sort(); }
  void notify() { if (v->on_change) v->on_change(); }

  void recount() {
    st.total = rows().size(); st.selected = 0; st.bytes = st.selected_bytes = 0;
    for (uint32_t i : rows()) {
      const Entry& e = (*ents)[i];
      const uint64_t b = e.is_dir() ? 0 : e.size;
      st.bytes += b;
      if (sel[i]) { st.selected++; st.selected_bytes += b; }
    }
  }
  void touched() { user_seq++; notice.clear(); pending.clear(); recount(); v->redraw(); notify(); }

  void build_subset() {                                          // also deselects anything that is no longer visible
    const bool hide = !hidden && src == Source::Folder;
    bool need = !filter.empty();
    if (!need && hide) need = std::any_of(ents->begin(), ents->end(), [](const Entry& e) { return e.hidden(); });
    subset = need;
    if (!need) { Index().swap(sub); return; }
    sub.clear();
    const Matcher m(filter);
    for (uint32_t i : order) {
      const Entry& e = (*ents)[i];
      if ((hide && e.hidden()) || !m(e.name)) sel[i] = false; else sub.push_back(i);
    }
    sub.shrink_to_fit();
  }
  int row_of(uint32_t i) const { const auto& r = rows(); const auto it = std::find(r.begin(), r.end(), i); return it == r.end() ? -1 : static_cast<int>(it - r.begin()); }

  // Re-sorts or re-filters the same entries, keeping cursor, anchor and the row at the top of the view.
  void reindex(Index* new_order) {
    const int64_t c = cursor >= 0 && cursor < count() ? idx(cursor) : -1, a = anchor >= 0 && anchor < count() ? idx(anchor) : -1;
    const int old = cursor;
    if (new_order) order = std::move(*new_order);
    build_subset();
    cursor = c >= 0 ? row_of(static_cast<uint32_t>(c)) : -1;
    if (c >= 0 && cursor < 0) cursor = count() ? std::min(old, count() - 1) : -1;
    anchor = a >= 0 ? row_of(static_cast<uint32_t>(a)) : -1;
    settle_edit();
    recount(); layout(); v->redraw();
  }

  // ---------- geometry: every mode is a grid of equal cells ----------
  struct Grid { bool horiz; int cw, ch, per; };
  int bx = 0, by = 0, bw = 0, bh = 0;                            // body, without header and scrollbar
  Grid g{false, 1, 1, 1};
  int compact_chars = 24;
  int thumb_px() const { return theme.size * 8; }
  int head_h() const { return mode == ViewMode::List ? theme.row_h + 2 : 0; }

  void layout() {
    if (!bar) return;
    const int sb = Fl::scrollbar_size(), X = v->x(), Y = v->y(), W = v->w(), H = v->h();
    bx = X; by = Y + head_h(); bw = W; bh = std::max(1, H - head_h());
    const int n = count();
    auto shape = [&] {
      if (mode == ViewMode::List) g = {false, std::max(1, bw), theme.row_h, 1};
      else if (mode == ViewMode::Compact) g = {true, std::max(40, std::min(bw, (compact_chars + 10) * char_w() + 14)), theme.row_h, std::max(1, bh / theme.row_h)};
      else { const int cell = thumb_px() + 18, per = std::max(1, bw / cell); g = {false, std::max(1, bw / per), thumb_px() + theme.row_h + 12, per}; }
    };
    shape();
    const bool need = extent() > (g.horiz ? bw : bh);
    if (need) { if (g.horiz) bh = std::max(1, bh - sb); else bw = std::max(1, bw - sb); shape(); }
    const int view = g.horiz ? bw : bh, max = std::max(0, extent() - view);
    scroll = std::clamp(scroll, 0, max);
    if (need) {
      bar->type(g.horiz ? FL_HORIZONTAL : FL_VERTICAL);
      if (g.horiz) bar->resize(X, by + bh, W, sb); else bar->resize(X + bw, by, sb, bh);
      bar->linesize(step());
      bar->value(scroll, view, 0, extent());
      bar->show();
    } else bar->hide();
    place_edit();
    (void)n;
  }
  int step() const { return g.horiz ? g.cw : mode == ViewMode::Thumbs ? g.ch / 2 : g.ch * 3; }
  int extent() const { const int lines = (count() + g.per - 1) / g.per; return lines * (g.horiz ? g.cw : g.ch); }
  void cell(int r, int& x, int& y) const {
    const int line = r / g.per, slot = r % g.per;
    x = bx + (g.horiz ? line * g.cw - scroll : slot * g.cw);
    y = by + (g.horiz ? slot * g.ch : line * g.ch - scroll);
  }
  bool in_body(int X, int Y) const { return X >= bx && X < bx + bw && Y >= by && Y < by + bh; }
  int row_at(int X, int Y) const {
    if (!in_body(X, Y)) return -1;
    const int cx = X - bx + (g.horiz ? scroll : 0), cy = Y - by + (g.horiz ? 0 : scroll);
    const int col = cx / g.cw, line = cy / g.ch;
    if (g.horiz ? line >= g.per : col >= g.per) return -1;
    const int64_t r = g.horiz ? static_cast<int64_t>(col) * g.per + line : static_cast<int64_t>(line) * g.per + col;
    return r < count() ? static_cast<int>(r) : -1;
  }
  void visible(int& a, int& b) const {
    const int s = g.horiz ? g.cw : g.ch, len = g.horiz ? bw : bh;
    a = std::min(count(), scroll / s * g.per);
    b = static_cast<int>(std::min<int64_t>(count(), (static_cast<int64_t>(scroll + len) / s + 1) * g.per));
  }
  // On the name itself (starts a drag) as opposed to the empty part of a row (starts a rubber band).
  bool on_name(int r, int X, int Y) {
    int x, y; cell(r, x, y);
    if (mode == ViewMode::Thumbs) return X >= x + 8 && X < x + g.cw - 8 && Y >= y + 3 && Y < y + g.ch - 3;
    std::string buf;
    const int limit = mode == ViewMode::List ? columns().name_w : g.cw - 14;
    return X < x + 6 + std::min(limit, text_w(clean_name(ent(r).name, buf)) + 4);
  }
  void set_scroll(int s) {
    const int old = scroll;
    scroll = s;
    layout();
    if (scroll != old) v->redraw();
  }
  void reveal(int r) {
    if (r < 0) return;
    const int s = g.horiz ? g.cw : g.ch, len = g.horiz ? bw : bh, p = r / g.per * s;
    if (p < scroll) set_scroll(p); else if (p + s > scroll + len) set_scroll(std::min(p, p + s - len));
  }

  struct Column { int id, x, w; };
  struct Columns { Column c[kCols]; int n = 0, name_w = 0; };
  Columns columns() const {                                      // right-hand columns drop out when the view is narrow
    Columns o;
    const int cw = char_w(), min_name = 18 * cw;
    int used = 0;
    for (int i = 0; i < kCols; i++) {
      if (i == cPlace ? src == Source::Folder : !cols()[i].on) continue;
      int w = std::max(3 * cw, cols()[i].w10 * cw / 10) + 10;
      if (i == cPlace) w = std::min(w, std::max(0, bw - min_name) / 2);
      if (w < 20 || used + w > bw - min_name) continue;
      o.c[o.n++] = {i, 0, w};
      used += w;
    }
    int x = bx + bw - used;
    for (int i = 0; i < o.n; i++) { o.c[i].x = x; x += o.c[i].w; }
    o.name_w = bw - used - 12;
    return o;
  }

  // ---------- selection ----------
  void clear_sel() { sel.assign(ents->size(), false); }
  void select_only(int r) { clear_sel(); if (r >= 0) sel[idx(r)] = true; cursor = anchor = r; touched(); }
  void select_range(int a, int b, bool add) {
    if (!add) clear_sel();
    if (a < 0) a = b;
    for (int r = std::max(0, std::min(a, b)); r <= std::max(a, b) && r < count(); r++) sel[idx(r)] = true;
  }
  void move_to(int r, bool shift, bool ctrl) {
    if (!count()) return;
    r = std::clamp(r, 0, count() - 1);
    if (shift) { if (anchor < 0) anchor = std::max(0, cursor); select_range(anchor, r, ctrl); cursor = r; touched(); }
    else if (ctrl) { cursor = r; v->redraw(); notify(); }
    else select_only(r);
    reveal(r);
  }

  // ---------- loading ----------
  void remember() {
    if (at >= hist.size()) return;
    hist[at].scroll = scroll;
    hist[at].cursor = cursor >= 0 && cursor < count() ? key(idx(cursor)) : std::string();
  }
  void drop_rows() {
    const bool big = ents->size() > 20000;
    ents = std::make_shared<std::vector<Entry>>();
    extra.reset(); next.reset(); next_extra.reset();
    Index().swap(order); Index().swap(sub); subset = false;
    std::vector<bool>().swap(sel); std::vector<bool>().swap(base);
    cursor = anchor = -1; scroll = 0; st = Stats{}; notice.clear();
    asked.clear(); tip_row = -1;
    if (big) trim_soon();
  }
  void leave() {                                                 // common to every change of location
    cancel_edit();
    gen++; sort_gen++;
    if (job) { job->flag = true; job.reset(); }
    Fl::remove_timeout(tick_refresh, this); Fl::remove_timeout(tick_batch, this); Fl::remove_timeout(tick_slow, this); Fl::remove_timeout(tick_autoscroll, this);
    watches.clear();
    drop_rows();
    find.clear(); filter.clear(); pending.clear(); last_click.clear();
    if (press != Press::None) press = Press::Dead;               // the button is still down over rows that are gone
    loading = dirty = partial = false;
    restore_cursor.clear(); restore_scroll = -1;
    layout();
    v->redraw();                                                 // the old rows are gone: never leave them on screen
  }
  void open_place(const std::string& p) {
    leave();
    path = p; recent_retry = false;
    src = p == "trash:" ? Source::Trash : p == "recent:" ? Source::Recent : Source::Folder;
    start_watch();                                               // before listing, so nothing is missed
    load(true);
    layout();
    notify();
  }
  void start_watch() {
    watches.clear();
    auto ping = guard([this] { changed(); });
    if (src == Source::Folder) watches.push_back(watch_dir(path, ping));
    if (src == Source::Trash) for (const auto& t : trash_dirs_to_watch()) watches.push_back(watch_dir(t, ping));
  }
  void load(bool is_fresh) {
    loading = st.loading = true; fresh = is_fresh; dirty = false;
    started = Clock::now();
    slow = false;
    if (is_fresh) { Fl::remove_timeout(tick_slow, this); Fl::add_timeout(0.12, tick_slow, this); }
    switch (src) {
      case Source::Folder:
        job = list_dir(path, guard([this](Entries e, std::string err) { loaded(std::move(e), nullptr, err); }));
        break;
      case Source::Trash:
        list_trash(guard([this](std::vector<TrashItem> t) {
          auto e = std::make_shared<std::vector<Entry>>(); auto x = std::make_shared<std::vector<Extra>>();
          e->reserve(t.size()); x->reserve(t.size());
          for (auto& i : t) { if (!i.name.empty()) i.entry.name = i.name; e->push_back(std::move(i.entry)); x->push_back({std::move(i.trashed_path), std::move(i.original_path), i.deleted_at}); }
          auto done = guard([this](Entries en, Extras ex) { loaded(std::move(en), std::move(ex), {}); });
          io_task([=] { warm_names(*e); post([=] { done(e, x); }); });
        }));
        break;
      case Source::Recent: {
        auto done = guard([this](Entries e, Extras x) {
          // The core may answer before its first read of the history finished; look once more.
          if (e->empty() && !recent_retry) { recent_retry = true; Fl::add_timeout(0.5, tick_refresh, this); }
          loaded(std::move(e), std::move(x), {});
        });
        io_task([done] {
          auto e = std::make_shared<std::vector<Entry>>(); auto x = std::make_shared<std::vector<Extra>>();
          for (auto& p : recent_files(500)) {
            struct stat l{}, s{};
            if (lstat(p.c_str(), &l)) continue;
            const bool link = S_ISLNK(l.st_mode), ok = !link || !stat(p.c_str(), &s);
            if (!link) s = l;
            if (!ok) s = l;
            Entry n;
            n.name = basename_of(p); n.size = static_cast<uint64_t>(s.st_size); n.mtime = s.st_mtime; n.mode = s.st_mode; n.uid = s.st_uid; n.gid = s.st_gid;
            n.kind = !ok ? Kind::BrokenLink : link ? Kind::Link : S_ISDIR(s.st_mode) ? Kind::Dir : S_ISREG(s.st_mode) ? Kind::File : Kind::Other;
            n.link_to_dir = link && ok && S_ISDIR(s.st_mode);
            e->push_back(std::move(n)); x->push_back({std::move(p), {}, 0});
          }
          warm_names(*e);
          post([=] { done(e, x); });
        });
        break;
      }
      case Source::Search: break;
    }
  }
  void loaded(Entries e, Extras x, const std::string& err) {
    last_cost = std::chrono::duration<double>(Clock::now() - started).count();
    if (!err.empty() || !e) {
      drop_rows();
      finish_loading();
      st.error = err.empty() ? "Could not read this location" : err;
      layout(); v->redraw(); notify();
      if (fresh && src == Source::Folder) open_parent_if_file();
      return;
    }
    if (!fresh && held()) { finish_loading(); dirty = true; return; }   // never shift rows under a held button
    next = std::move(e); next_extra = std::move(x);
    sort_next();
  }
  static void warm_names(const std::vector<Entry>& es) { for (const Entry& e : es) { owner_name(e.uid); group_name(e.gid); } }   // off the UI thread
  void finish_loading() { loading = st.loading = false; Fl::remove_timeout(tick_slow, this); }
  void open_parent_if_file() {                                   // "feather-fm /some/file" shows the file in its folder
    const std::string p = path;
    auto go_there = guard([this, p](bool file) { if (file) { v->go(tk::parent(p), false); v->select_paths({p}); } });
    io_task([=] { struct stat s{}; const bool file = !stat(p.c_str(), &s) && !S_ISDIR(s.st_mode); post([=] { go_there(file); }); });
  }

  void sort_next() {
    const uint64_t sg = ++sort_gen;
    const auto by = order_by(); const bool when = src == Source::Trash;
    if (next->size() < kAsyncSort) { install(make_order(*next, next_extra.get(), by, when)); return; }
    auto done = guard([this, sg](std::shared_ptr<Index> o) { if (sg == sort_gen) { if (!fresh && held()) { next.reset(); next_extra.reset(); finish_loading(); dirty = true; } else install(std::move(*o)); } });
    io_task([e = next, x = next_extra, by, when, done] {
      if (e->capacity() > e->size() + e->size() / 4) e->shrink_to_fit();   // nobody else holds references into it yet
      auto o = std::make_shared<Index>(make_order(*e, x.get(), by, when));
      post([=] { done(o); });
    });
  }
  // Swaps in a new listing. Selection, cursor, anchor and scroll position follow entries by name.
  void install(Index o) {
    const Entries old = ents; const Extras old_x = extra;        // keep the strings alive while views point at them
    std::unordered_set<std::string_view> keep;
    std::string cur, anc, top; int top_off = 0; const int old_cursor = cursor;
    if (!fresh) {
      for (int r = 0; r < count(); r++) if (selected(r)) keep.insert(key(idx(r)));
      if (cursor >= 0 && cursor < count()) cur = key(idx(cursor));
      if (anchor >= 0 && anchor < count()) anc = key(idx(anchor));
      int a, b; visible(a, b);
      if (scroll > 0 && a < count()) { top = key(idx(a)); top_off = scroll - a / g.per * (g.horiz ? g.cw : g.ch); }
    } else cur = restore_cursor;
    ents = std::move(next); extra = std::move(next_extra); next.reset(); next_extra.reset();
    order = std::move(o);
    sel.assign(ents->size(), false);
    finish_loading();
    st.error.clear();
    bool hit = false;
    if (!pending.empty()) for (uint32_t i = 0; i < ents->size(); i++) if (pending.count(key(i))) { sel[i] = true; hit = true; }
    if (!hit && !keep.empty()) for (uint32_t i = 0; i < ents->size(); i++) if (keep.count(key(i))) sel[i] = true;
    if (mode == ViewMode::Compact) measure_compact();
    build_subset();
    cursor = anchor = -1;
    int top_row = -1, first_hit = -1;
    for (int r = 0; r < count(); r++) {
      const std::string& k = key(idx(r));
      if (!cur.empty() && k == cur) cursor = r;
      if (!anc.empty() && k == anc) anchor = r;
      if (!top.empty() && k == top) top_row = r;
      if (hit && first_hit < 0 && selected(r)) first_hit = r;
    }
    if (cursor < 0 && !cur.empty() && !fresh && count()) cursor = std::min(old_cursor, count() - 1);   // it was deleted: stay near
    layout();
    if (first_hit >= 0) { cursor = anchor = first_hit; pending.clear(); reveal(first_hit); }
    else if (fresh && restore_scroll >= 0) set_scroll(restore_scroll);
    else if (top_row >= 0) set_scroll(top_row / g.per * (g.horiz ? g.cw : g.ch) + top_off);
    if (!fresh) settle_edit();
    if (old->size() > 20000) trim_soon();
    fresh = false;
    restore_cursor.clear(); restore_scroll = -1;
    tip_row = -1; asked_scroll = -1;
    recount(); v->redraw(); notify();
    if (dirty) changed();
  }
  void changed() {                                               // inotify, or a refresh that had to wait
    if (src == Source::Search) return;
    if (loading || held()) { dirty = true; return; }
    dirty = false;
    Fl::remove_timeout(tick_refresh, this);
    const double since = std::chrono::duration<double>(Clock::now() - started).count(), gap = std::min(5.0, last_cost * 4);
    if (since < gap) Fl::add_timeout(gap - since, tick_refresh, this); else load(false);   // a busy huge folder must not relist nonstop
  }
  void measure_compact() {
    size_t m = 10;
    for (const Entry& e : *ents) m = std::max(m, e.name.size());
    compact_chars = static_cast<int>(std::min<size_t>(m, 36));
  }

  // ---------- search ----------
  void run_search(const SearchOpts& o) {
    const std::string root = src == Source::Recent ? home_dir() : path;
    leave();
    path = root;
    src = Source::Search; search = o;
    if (at < hist.size()) hist[at].search = o;
    extra = std::make_shared<std::vector<Extra>>();
    loading = st.loading = true; fresh = false; slow = true;
    job = tk::search(path, o, guard([this](std::vector<Hit> h) {
      for (auto& i : h) { if (i.entry.name.empty()) i.entry.name = basename_of(i.path); ents->push_back(std::move(i.entry)); extra->push_back({std::move(i.path), std::move(i.snippet), 0}); }
      sel.resize(ents->size(), false);
      if (!Fl::has_timeout(tick_batch, this)) Fl::add_timeout(order.empty() ? 0.0 : 0.2, tick_batch, this);
    }), guard([this](bool truncated) { partial = truncated; finish_loading(); merge_batches(); }));
    layout(); v->redraw(); notify();
  }
  void merge_batches() {
    Fl::remove_timeout(tick_batch, this);
    if (src != Source::Search) return;
    if (held()) { Fl::add_timeout(0.2, tick_batch, this); return; }
    if (mode == ViewMode::Compact) measure_compact();
    std::string top; int off = 0, a, b;
    visible(a, b);
    if (scroll > 0 && a < count()) { top = key(idx(a)); off = scroll - a / g.per * (g.horiz ? g.cw : g.ch); }
    Index o = make_order(*ents, nullptr, sort, false);
    reindex(&o);
    if (!pending.empty()) {                                      // a re-run search keeps its selection
      int first = -1;
      for (int r = 0; r < count(); r++) if (pending.count(key(idx(r)))) { sel[idx(r)] = true; if (first < 0) first = r; }
      if (first >= 0 && cursor < 0) cursor = anchor = first;
      if (!loading) pending.clear();
      recount();
    }
    if (!top.empty()) for (int r = 0; r < count(); r++) if (key(idx(r)) == top) { set_scroll(r / g.per * (g.horiz ? g.cw : g.ch) + off); break; }
    notify();
  }

  // ---------- timers ----------
  static Impl* self(void* p) { return static_cast<Impl*>(p); }
  static void tick_slow(void* p) { self(p)->slow = true; self(p)->v->redraw(); }
  static void tick_refresh(void* p) { self(p)->changed(); }
  static void tick_batch(void* p) { self(p)->merge_batches(); }
  static void tick_find(void* p) { self(p)->find.clear(); self(p)->v->redraw(); }
  static void tick_edit(void* p) {                               // after FL_UNFOCUS: commit only if focus went elsewhere in the app
    Impl* d = self(p);
    if (d->edit && Fl::focus() && Fl::focus() != d->edit) d->commit_edit(true);
  }
  static void tick_autoscroll(void* p) {
    Impl* d = self(p);
    if (d->press != Press::Rubber) return;
    const int before = d->scroll, pos = d->g.horiz ? d->mx - d->bx : d->my - d->by, len = d->g.horiz ? d->bw : d->bh;
    const int over = pos < 0 ? pos : pos > len ? pos - len : 0;
    if (over) d->set_scroll(d->scroll + std::clamp(over, -60, 60));
    if (d->scroll != before) d->update_rubber();
    Fl::repeat_timeout(0.04, tick_autoscroll, p);
  }

  // ---------- inline rename ----------
  class Editor : public Fl_Input {
  public:
    Impl* d;
    Editor(Impl* i) : Fl_Input(0, 0, 10, 10), d(i) {}
    int handle(int e) override {
      if (e == FL_KEYBOARD || e == FL_SHORTCUT) {
        const int k = Fl::event_key();
        if (k == FL_Escape) { d->cancel_edit(); return 1; }
        if (k == FL_Enter || k == FL_KP_Enter) { d->commit_edit(false); return 1; }
        if (e == FL_KEYBOARD) textcolor(theme.field_fg);
      }
      if (e == FL_UNFOCUS) { Fl::remove_timeout(tick_edit, d); Fl::add_timeout(0, tick_edit, d); }
      return Fl_Input::handle(e);
    }
  };
  void cancel_edit() {
    if (!edit) return;
    Fl::remove_timeout(tick_edit, this);
    Editor* e = static_cast<Editor*>(edit);
    edit = nullptr;
    const bool focused = Fl::focus() == e;
    e->hide();
    v->remove(*e);
    Fl::delete_widget(e);                                        // may be called from its own handle()
    if (focused) v->take_focus();
    v->redraw();
  }
  void commit_edit(bool losing_focus) {
    if (!edit) return;
    const std::string typed(edit->value(), static_cast<size_t>(edit->size()));
    const std::string old = edit_name;
    const std::string shown = to_utf8_display(basename_of(old));
    if (typed == shown) { cancel_edit(); return; }
    const bool bad = typed.empty() || typed == "." || typed == ".." || typed.find('/') != std::string::npos || typed.size() > 255;
    if (bad) {
      if (losing_focus) { cancel_edit(); return; }
      edit->textcolor(theme.bad); edit->redraw();
      if (auto* w = main_of(v)) w->flash(typed.empty() ? "Enter a name" : "That name is not allowed", true);
      return;
    }
    const std::string from = extra ? old : join(path, old);
    cancel_edit();
    auto seq = user_seq;
    const std::string to = join(tk::parent(from), typed);
    op_rename({{from, typed}}, guard([this, seq, to](const OpStatus& s) {
      if (s.state == OpState::Done && s.errors.empty()) {
        if (src == Source::Folder) { if (seq == user_seq) v->select_paths({to}); } else v->reload();
      } else if (!s.errors.empty()) if (auto* w = main_of(v)) w->flash(s.errors[0], true);
    }));
  }
  void settle_edit() {                                           // rows moved: follow the entry, or close if it is gone
    if (!edit) return;
    edit_row = -1;
    for (int r = 0; r < count() && edit_row < 0; r++) if (key(idx(r)) == edit_name) edit_row = r;
    if (edit_row < 0) cancel_edit(); else place_edit();
  }
  void place_edit() {
    if (!edit || edit_row < 0) return;
    int x, y; cell(edit_row, x, y);
    int w = g.cw - 4, h = theme.row_h + 2;
    if (mode == ViewMode::List) { w = std::max(80, columns().name_w + 6); y -= 1; } else if (mode == ViewMode::Thumbs) y += g.ch - h - 2; else y -= 1;
    edit->resize(x + 2, y, w, h);
    const bool in = y + h > by && y < by + bh && x + w > bx && x < bx + bw;
    edit->textsize(theme.size);
    if (in != (edit->visible() != 0)) { const bool f = Fl::focus() == edit; if (in) edit->show(); else { if (f) Fl::focus(v); edit->hide(); } }
  }

  // ---------- drag and drop ----------
  void start_drag() {
    std::vector<std::string> p = v->selected_paths();
    press = Press::None;
    if (p.empty()) return;
    std::string text;
    set_drag_text(p, text);
    remember_drag(text);
    const auto w = std::weak_ptr<char>(alive);
    Fl::copy(text.data(), static_cast<int>(text.size()), 0);
    Fl::dnd();                                                   // blocks on some platforms; the view may be gone afterwards
    if (w.expired()) return;
    if (dirty) changed();
  }
  bool accepts_drop() const { return src == Source::Folder || src == Source::Trash; }
  void drag_over() {
    dnd_over = true;
    const int r = src == Source::Folder ? row_at(Fl::event_x(), Fl::event_y()) : -1;
    const int t = r >= 0 && ent(r).is_dir() && ent(r).kind != Kind::BrokenLink ? r : -1;
    const int pos = g.horiz ? Fl::event_x() - bx : Fl::event_y() - by, len = g.horiz ? bw : bh, zone = theme.row_h;
    if (pos < zone) set_scroll(scroll - step() / 2); else if (pos > len - zone) set_scroll(scroll + step() / 2);
    dnd_row = t;
    v->redraw();
  }
  void drop(const std::string& text) {
    const std::string into = dnd_row >= 0 && dnd_row < count() ? full(idx(dnd_row)) : path;
    dnd_row = -1; dnd_over = false;
    v->redraw();
    auto files = parse_uris(text);
    if (files.empty()) return;
    if (src == Source::Trash) {
      std::erase_if(files, [](const std::string& p) { return p.find("/Trash/files/") != std::string::npos; });
      if (!files.empty()) op_trash(std::move(files));
      return;
    }
    if (ctrl_down()) { drop_uris(text, into, false); return; }
    if (shift_down()) { drop_uris(text, into, true); return; }
    if (!own_drag(text)) { drop_uris(text, into, false); return; }   // another program only agreed to a copy
    io_task([=] {                                                // same filesystem: move, otherwise copy
      struct stat d{}, s{};
      bool move = !stat(into.c_str(), &d);
      for (const auto& f : files) move = move && !lstat(f.c_str(), &s) && s.st_dev == d.st_dev;
      post([=] { drop_uris(text, into, move); });
    });
  }

  static void restyle_all() {
    for (FileView* f : views()) {
      Impl* i = f->d.get();
      int a, b; i->visible(a, b);
      const bool scrolled = i->scroll > 0;
      i->asked.clear();
      i->layout();
      if (scrolled) i->set_scroll(a / i->g.per * (i->g.horiz ? i->g.cw : i->g.ch));
      f->redraw();
    }
  }
  // Operations can finish long after they began; only select their results if the user has not selected
  // anything else meanwhile, or a following Delete could hit the wrong files.
  static OpDone expect_results(const std::string& dir) {
    struct Wait { std::weak_ptr<char> life; Impl* d; uint64_t seq; };
    std::vector<Wait> w;
    for (FileView* f : views()) if (f->d->src == Source::Folder && f->d->path == dir) w.push_back({f->d->alive, f->d.get(), f->d->user_seq});
    return [w, dir](const OpStatus& s) {
      if (s.results.empty()) return;
      for (const auto& i : w) if (!i.life.expired() && i.d->seq_is(i.seq) && i.d->src == Source::Folder && i.d->path == dir) i.d->v->select_paths(s.results);
    };
  }
  bool seq_is(uint64_t s) const { return s == user_seq; }
  // A modal dialog can swallow the release, so a press only counts while FLTK still tracks the button.
  bool held() { if (press != Press::None && !Fl::pushed()) press = Press::None; return press != Press::None; }

  // ---------- mouse ----------
  void update_rubber() {
    const int cx = std::clamp(mx, bx, bx + bw) - bx + (g.horiz ? scroll : 0), cy = std::clamp(my, by, by + bh) - by + (g.horiz ? 0 : scroll);
    const int x0 = std::min(rx0, cx), x1 = std::max(rx0, cx), y0 = std::min(ry0, cy), y1 = std::max(ry0, cy);
    const int c0 = x0 / g.cw, c1 = x1 / g.cw, l0 = y0 / g.ch, l1 = y1 / g.ch, n = count();
    sel = base;
    int last = -1;
    for (int l = l0; l <= l1; l++) {
      if (g.horiz && l >= g.per) break;
      for (int c = c0; c <= c1; c++) {
        if (!g.horiz && c >= g.per) break;
        const int64_t r = g.horiz ? static_cast<int64_t>(c) * g.per + l : static_cast<int64_t>(l) * g.per + c;
        if (r < n) { sel[idx(static_cast<int>(r))] = true; last = static_cast<int>(r); }
      }
    }
    if (last >= 0) cursor = last;
    touched();
  }
  int header_border(int X) const {                               // index into columns() whose left edge is near X
    const Columns c = columns();
    for (int i = 0; i < c.n; i++) if (std::abs(X - c.c[i].x) <= 4) return i;
    return -1;
  }
  void header_menu() {
    Fl_Menu_Item m[kCols + 1];
    memset(static_cast<void*>(m), 0, sizeof m);
    int n = 0;
    std::array<std::string, kCols> names; for (int i = 0; i < kCols; i++) names[i] = cap(kDefs[i].title);
    for (int i = cSize; i < kCols; i++) { m[n].text = names[i].c_str(); m[n].flags = FL_MENU_TOGGLE | (cols()[i].on ? FL_MENU_VALUE : 0); m[n].argument(i); m[n].labelfont_ = theme.font; m[n].labelsize_ = theme.size; m[n].labelcolor_ = theme.menu_fg; n++; }
    const Fl_Menu_Item* hit = m->popup(Fl::event_x(), Fl::event_y(), nullptr, nullptr, menu_look());
    if (!hit) return;
    const int i = static_cast<int>(hit->argument());
    cols()[i].on = !cols()[i].on;
    save_col(i);
    fileviews_restyle();
  }
  void click_header(int X) {
    const Columns c = columns();
    int key = static_cast<int>(SortKey::Name);
    for (int i = 0; i < c.n; i++) if (X >= c.c[i].x) key = kDefs[c.c[i].id].sort;
    if (key < 0) return;
    Sort s = active_sort();
    const bool natural = src == Source::Recent && !special;
    if (static_cast<int>(s.key) == key && !natural) s.desc = !s.desc;
    else { s.key = static_cast<SortKey>(key); s.desc = s.key == SortKey::Size || s.key == SortKey::Modified; }   // biggest and newest first
    v->set_sort(s);
  }

  int push() {
    const int X = Fl::event_x(), Y = Fl::event_y(), b = Fl::event_button();
    const auto life = std::weak_ptr<char>(alive);
    if (edit) commit_edit(true);
    if (b == FL_BACK_MOUSE) { v->back(); return 1; }
    if (b == FL_FORWARD_MOUSE) { v->forward(); return 1; }
    v->take_focus();
    if (life.expired()) return 1;
    find.clear();
    px = mx = X; py = my = Y;
    if (Y < by) {
      if (b == FL_RIGHT_MOUSE) { header_menu(); return 1; }
      if (b != FL_LEFT_MOUSE) return 1;
      press_col = header_border(X);
      if (press_col >= 0) {
        const int id = columns().c[press_col].id;
        press_col = id;
        if (Fl::event_clicks()) { Fl::event_clicks(0); cols()[id].w10 = kDefs[id].chars * 10; save_col(id); fileviews_restyle(); press = Press::Dead; }
        else press = Press::Resize;
      } else press = Press::Header;
      return 1;
    }
    const int r = row_at(X, Y);
    const bool ctrl = Fl::event_state(FL_CTRL), shift = Fl::event_state(FL_SHIFT);
    if (b == FL_MIDDLE_MOUSE) {
      if (r >= 0 && ent(r).is_dir() && v->on_open_in_new_tab) { const std::string p = full(idx(r)); v->on_open_in_new_tab(p); }
      return 1;
    }
    if (b == FL_RIGHT_MOUSE) {
      press = Press::None;
      if (r >= 0 && !selected(r)) select_only(r); else if (r >= 0) { cursor = r; v->redraw(); } else select_only(-1);
      if (auto* w = main_of(v)) popup_context_menu(*w, r >= 0);
      return 1;
    }
    if (b != FL_LEFT_MOUSE) return 0;
    press_row = r; drop_others = toggle = false;
    if (r >= 0 && Fl::event_clicks() && !ctrl && !shift && key(idx(r)) == last_click) {   // same entry both times, even if rows moved
      Fl::event_clicks(0);
      last_click.clear();
      press = Press::Dead;
      select_only(r);
      if (life.expired()) return 1;
      v->activate();
      return 1;
    }
    last_click = r >= 0 ? key(idx(r)) : std::string();
    const bool was = r >= 0 && selected(r), grab = r >= 0 && (was || on_name(r, X, Y));
    press = grab ? Press::Item : Press::Rubber;
    if (!grab) {
      rx0 = X - bx + (g.horiz ? scroll : 0); ry0 = Y - by + (g.horiz ? 0 : scroll);
      base = ctrl ? sel : std::vector<bool>(sel.size(), false);
    }
    if (r < 0) { if (!ctrl && !shift && st.selected) select_only(-1); return 1; }
    if (shift) { if (anchor < 0) anchor = cursor >= 0 ? cursor : r; select_range(anchor, r, ctrl); cursor = r; touched(); }
    else if (ctrl) { cursor = anchor = r; if (was) { toggle = true; v->redraw(); } else { sel[idx(r)] = true; touched(); } }
    else if (was) { drop_others = true; cursor = anchor = r; v->redraw(); }
    else select_only(r);
    return 1;
  }
  int drag() {
    mx = Fl::event_x(); my = Fl::event_y();
    const int dist = std::max(std::abs(mx - px), std::abs(my - py));
    switch (press) {
      case Press::Resize: {
        const Columns c = columns();
        for (int i = 0; i < c.n; i++) if (c.c[i].id == press_col) {
          const int right = c.c[i].x + c.c[i].w, w = std::clamp(right - mx - 10, 3 * char_w(), std::max(3 * char_w(), bw - 18 * char_w()));
          cols()[press_col].w10 = std::max(30, w * 10 / char_w());
          fileviews_restyle();
        }
        return 1;
      }
      case Press::Item:
        // At least a full row of travel, so a sloppy click can never drop a file on its neighbour.
        if (dist >= std::max(12, theme.row_h) && Fl::event_button1()) {
          if (press_row < 0 || press_row >= count()) { press = Press::Dead; return 1; }
          start_drag();
        }
        return 1;
      case Press::Rubber:
        if (base.size() != sel.size()) base.resize(sel.size(), false);
        if (dist >= 5 || Fl::has_timeout(tick_autoscroll, this)) { if (!Fl::has_timeout(tick_autoscroll, this)) Fl::add_timeout(0.04, tick_autoscroll, this); update_rubber(); }
        return 1;
      default: return 1;
    }
  }
  int release() {
    const Press was = press;
    press = Press::None;
    const bool banded = Fl::has_timeout(tick_autoscroll, this);
    Fl::remove_timeout(tick_autoscroll, this);
    std::vector<bool>().swap(base);
    if (was == Press::Resize) save_col(press_col);
    if (was == Press::Header && Fl::event_y() < by && std::abs(Fl::event_x() - px) < 6) click_header(Fl::event_x());
    if ((was == Press::Item || (was == Press::Rubber && !banded)) && press_row >= 0 && press_row < count()) {
      if (toggle) { sel[idx(press_row)] = false; touched(); } else if (drop_others) select_only(press_row);
    }
    if (banded) v->redraw();
    if (dirty) changed();
    return 1;
  }
  void hover() {
    const int X = Fl::event_x(), Y = Fl::event_y();
    if (v->window()) v->window()->cursor(Y < by && Y >= v->y() && mode == ViewMode::List && header_border(X) >= 0 ? FL_CURSOR_WE : FL_CURSOR_DEFAULT);
    const int r = row_at(X, Y);
    if (r == tip_row) return;
    tip_row = r;
    if (r < 0) { Fl_Tooltip::enter_area(v, 0, 0, 0, 0, nullptr); return; }
    std::string buf;                                             // only names that do not fit get a tooltip
    const std::string_view name = clean_name(ent(r).name, buf);
    const int room = mode == ViewMode::List ? columns().name_w : mode == ViewMode::Compact ? compact_chars * char_w() : g.cw - 8;
    int x, y; cell(r, x, y);
    if (text_w(name) > room) { tip = name; Fl_Tooltip::enter_area(v, x - v->x(), y - v->y(), g.cw, g.ch, tip.c_str()); }
    else Fl_Tooltip::enter_area(v, 0, 0, 0, 0, nullptr);
  }

  // ---------- keyboard ----------
  bool type_ahead(const std::string& add, bool erase) {
    const bool live = !find.empty();
    if (erase) { while (!find.empty() && (static_cast<unsigned char>(find.back()) & 0xC0) == 0x80) find.pop_back(); if (!find.empty()) find.pop_back(); }
    else find += add;
    Fl::remove_timeout(tick_find, this);
    Fl::add_timeout(1.2, tick_find, this);
    v->redraw();
    if (find.empty() || !count()) return true;
    std::string q = fold(find);
    const std::string one = fold(add);
    bool cycle = live && !one.empty() && q.size() > one.size() && q.size() % one.size() == 0;   // "aaa" steps through the a's
    for (size_t i = 0; cycle && i < q.size(); i += one.size()) cycle = q.compare(i, one.size(), one) == 0;
    const int n = count(), from = std::max(0, cursor);
    auto look = [&](const std::string& what, int start, bool prefix) {
      for (int i = 0; i < n; i++) {
        const int r = (start + i) % n;
        const size_t p = fold(ent(r).name).find(what);
        if (prefix ? p == 0 : p != std::string::npos) return r;
      }
      return -1;
    };
    int r = look(q, live ? from : from + (cursor >= 0 && selected(cursor) ? 1 : 0), true);
    if (r < 0 && cycle) r = look(one, from + 1, true);
    if (r < 0) r = look(q, from, false);
    if (r >= 0) { select_only(r); reveal(r); }
    return true;
  }
  int keyboard() {
    const int k = Fl::event_key(), n = count();
    const bool shift = Fl::event_state(FL_SHIFT), ctrl = Fl::event_state(FL_CTRL), other = Fl::event_state(FL_ALT | FL_META);
    if (other) return 0;
    const int lines = std::max(1, (g.horiz ? bw / g.cw : bh / g.ch) - (g.horiz ? 0 : 1)), page = lines * g.per;
    auto by_step = [&](int d) { find.clear(); if (cursor < 0) move_to(d > 0 ? 0 : n - 1, shift, ctrl); else if (cursor + d >= 0 && cursor + d < n) move_to(cursor + d, shift, ctrl); else if (std::abs(d) > 1 && d == page) move_to(n - 1, shift, ctrl); else if (d == -page) move_to(0, shift, ctrl); return 1; };
    switch (k) {
      case FL_Up: case FL_KP + '8': if (k != FL_Up && Fl::event_length()) break; return by_step(mode == ViewMode::Thumbs ? -g.per : -1);
      case FL_Down: case FL_KP + '2': if (k != FL_Down && Fl::event_length()) break; return by_step(mode == ViewMode::Thumbs ? g.per : 1);
      case FL_Left: if (mode == ViewMode::List) return 0; return by_step(mode == ViewMode::Thumbs ? -1 : -g.per);
      case FL_Right: if (mode == ViewMode::List) return 0; return by_step(mode == ViewMode::Thumbs ? 1 : g.per);
      case FL_Page_Up: if (ctrl) return 0; return by_step(-page);          // Ctrl+Page switches tabs
      case FL_Page_Down: if (ctrl) return 0; return by_step(page);
      case FL_Home: find.clear(); move_to(0, shift, ctrl); return 1;
      case FL_End: find.clear(); move_to(n - 1, shift, ctrl); return 1;
      case FL_Enter: case FL_KP_Enter: if (shift || ctrl) return 0; find.clear(); v->activate(); return 1;
      case FL_BackSpace:
        if (shift || ctrl) return 0;
        if (!find.empty()) { type_ahead({}, true); return 1; }
        v->up(); return 1;
      case FL_Escape: if (find.empty()) return 0; tick_find(this); return 1;
      case ' ':
        if (!find.empty() && !ctrl && !shift) { type_ahead(" ", false); return 1; }
        if (shift) return 0;
        if (cursor >= 0 && cursor < n) { sel[idx(cursor)] = !sel[idx(cursor)]; anchor = cursor; touched(); }
        return 1;
      default: break;
    }
    if (ctrl || !Fl::event_length()) return 0;
    const std::string t(Fl::event_text(), static_cast<size_t>(Fl::event_length()));
    if (static_cast<unsigned char>(t[0]) < 0x20 || t[0] == 0x7f) return 0;
    if (find.empty() && strchr("/>?:~", t[0])) return 0;                      // left to the command bar
    return type_ahead(t, false) ? 1 : 0;
  }

  // ---------- drawing ----------
  void message(std::string_view a, std::string_view b, std::string_view c, Fl_Color col) {
    int y = by + std::max(theme.row_h, bh / 3);
    fl_color(col); draw_line(cap(std::string(a)), bx + 10, y, bw - 20, Align::Center); y += theme.row_h;
    fl_color(theme.dim); draw_line(b, bx + 10, y, bw - 20, Align::Center, true); y += theme.row_h;
    draw_line(c, bx + 10, y, bw - 20, Align::Center);
  }
  void draw_header() {
    const int Y = v->y(), h = head_h(), base_y = baseline_in(Y, h - 1);
    fl_color(theme.header_bg); fl_rectf(v->x(), Y, v->w(), h);
    fl_color(theme.grid); fl_xyline(v->x(), Y + h - 1, v->x() + v->w() - 1);
    const Columns c = columns();
    const Sort s = active_sort(); const bool natural = src == Source::Recent && !special;
    auto title = [&](const char* label, int x, int w, bool right, int key) {
      const std::string t = cap(label);
      const bool on = !natural && static_cast<int>(s.key) == key;
      fl_color(on ? theme.heading : theme.dim);
      const int room = w - (on ? 10 : 0), tw = std::min(room, text_w(t)), tx = right ? x + room - tw : x;
      draw_line(t, tx, base_y, room);
      if (on) { const int ax = tx + tw + 3, ay = Y + h / 2; if (s.desc) fl_polygon(ax, ay - 2, ax + 6, ay - 2, ax + 3, ay + 2); else fl_polygon(ax, ay + 2, ax + 6, ay + 2, ax + 3, ay - 2); }
    };
    title("NAME", bx + 6, c.name_w, false, static_cast<int>(SortKey::Name));
    for (int i = 0; i < c.n; i++) {
      const ColDef& d = kDefs[c.c[i].id];
      fl_color(theme.lines ? theme.grid : theme.outline); theme.lines ? fl_yxline(c.c[i].x, Y, Y + h - 1) : fl_yxline(c.c[i].x, Y + 4, Y + h - 6);
      const char* t = src == Source::Trash ? (c.c[i].id == cPlace ? "ORIGINAL LOCATION" : c.c[i].id == cTime ? "DELETED" : d.title) : d.title;
      title(t, c.c[i].x + 5, c.c[i].w - 10, d.right, d.sort);
    }
  }
  std::string relative(const std::string& dir) const {
    if (src == Source::Search) {
      if (dir == path) return ".";
      const std::string root = path == "/" ? path : path + "/";
      if (dir.rfind(root, 0) == 0) return dir.substr(root.size());
    }
    const std::string home = home_dir();
    if (dir == home) return "~";
    return dir.rfind(home + "/", 0) == 0 ? "~" + dir.substr(home.size()) : dir;
  }
  void draw() {
    const int X = v->x(), Y = v->y(), W = v->w(), H = v->h();
    fl_push_clip(X, Y, W, H);
    fl_color(theme.bg); fl_rectf(X, Y, W, H);
    char_w();
    fl_font(theme.font, theme.size);
    if (mode == ViewMode::List) draw_header();
    fl_push_clip(bx, by, bw, bh);
    const int n = count();
    if (!st.error.empty()) message("CANNOT OPEN THIS LOCATION", st.error, src == Source::Folder && path != "/" ? "Backspace: parent folder    F5: retry" : "F5: retry", theme.bad);
    else if (!n && loading) { if (slow) message(src == Source::Search ? "SEARCHING..." : "LOADING...", src == Source::Search ? std::string_view(search.query) : std::string_view(path), "", theme.heading); }
    else if (!n) {
      if (!filter.empty()) message("NO MATCHES", filter, "Clear the filter to see everything", theme.dim);
      else if (src == Source::Search) message("NOTHING FOUND", search.query, "", theme.dim);
      else if (src == Source::Trash) message("TRASH IS EMPTY", "", "", theme.dim);
      else if (src == Source::Recent) message("NO RECENT FILES", "", "", theme.dim);
      else if (!ents->empty()) message("ONLY HIDDEN FILES HERE", std::to_string(ents->size()) + " hidden", "", theme.dim);
      else message("EMPTY FOLDER", "", "", theme.dim);
    }
    int a, b; visible(a, b);
    if (mode == ViewMode::Thumbs) draw_thumbs(a, b); else draw_rows(a, b);
    if (press == Press::Rubber && Fl::has_timeout(tick_autoscroll, this)) {
      const int x0 = rx0 + bx - (g.horiz ? scroll : 0), y0 = ry0 + by - (g.horiz ? 0 : scroll);
      fl_color(theme.accent); fl_rect(std::min(x0, mx), std::min(y0, my), std::abs(mx - x0) + 1, std::abs(my - y0) + 1);
    }
    if (dnd_over && dnd_row < 0) line_box(bx, by, bw, bh, theme.accent);
    if (!find.empty()) {
      const std::string t = cap("FIND ") + find;
      const int w = std::min(bw, text_w(t) + 12), h = theme.row_h + 2;
      fill_box(bx, by + bh - h, w, h, theme.accent_bg);
      fl_color(theme.accent_fg); draw_line(t, bx + 6, baseline_in(by + bh - h, h), w - 10);
    }
    fl_pop_clip();
    if (bar->visible()) v->draw_child(*bar);
    fl_pop_clip();
    if (edit && edit->visible()) { fl_push_clip(bx, by - 1, bw, bh + 2); v->draw_child(*edit); fl_pop_clip(); }
  }
  bool is_cut(uint32_t i) const { return clip_is_cut(full(i)); }

  void draw_rows(int a, int b) {
    const int rh = g.ch, cw = char_w();
    const bool list = mode == ViewMode::List, focused = Fl::focus() == v;
    const Columns c = list ? columns() : Columns{};
    std::string buf, buf2;
    for (int r = a; r < b; r++) {
      const uint32_t i = idx(r);
      const Entry& e = (*ents)[i];
      int x, y; cell(r, x, y);
      const bool on = sel[i], cut = is_cut(i);
      if (on) fill_row(x, y, g.cw, rh, theme.sel_bg);
      else if (list && (r & 1)) { fl_color(theme.row_alt); fl_rectf(x, y, g.cw, rh); }
      const int base_y = baseline_in(y, rh);
      const Fl_Color gone = on ? theme.sel_fg : theme.faint;           // cut: one step darker than its surroundings
      const Fl_Color side = cut ? gone : on ? theme.sel_fg : theme.text, quiet = on && !cut ? theme.sel_fg : theme.dim;
      const std::string_view name = clean_name(e.name, buf);
      fl_color(cut ? gone : on ? theme.sel_fg : type_color(e));
      if (!list) {
        const int size_w = 8 * cw, name_w = g.cw - size_w - 18;
        draw_line(name, x + 6, base_y, name_w, Align::Left, true);
        fl_color(quiet);
        draw_line(e.is_dir() ? std::string("DIR") : fmt_size(e.size), x + g.cw - size_w - 8, base_y, size_w, Align::Right);
        if (theme.lines) { fl_color(theme.grid); fl_yxline(x + g.cw - 1, y, y + rh - 1); }
      } else {
        int used = draw_line(name, x + 6, base_y, c.name_w, Align::Left, true);
        if (src == Source::Search && !(*extra)[i].aux.empty() && c.name_w - used > 6 * cw) {
          fl_color(quiet); draw_line(clean_name((*extra)[i].aux, buf2), x + 6 + used + 2 * cw, base_y, c.name_w - used - 2 * cw);
        } else if (e.kind == Kind::Link && e.is_dir() && c.name_w - used > 2 * cw) { fl_color(quiet); draw_line("/", x + 6 + used, base_y, cw); }
        for (int k = 0; k < c.n; k++) {
          const int tx = c.c[k].x + 5, tw = c.c[k].w - 10;
          std::string s; Fl_Color col = side; bool mid = false;
          switch (c.c[k].id) {
            case cPlace: s = relative(tk::parent(src == Source::Trash ? (*extra)[i].aux : (*extra)[i].path)); col = quiet; mid = true; break;
            case cSize: if (e.is_dir()) { s = "-"; col = quiet; } else s = fmt_size(e.size); break;
            case cType: s = type_label(e); if (!on && !cut) col = type_color(e); break;
            case cTime: s = fmt_time(src == Source::Trash ? (*extra)[i].when : e.mtime); break;
            case cMode: s = fmt_mode(e.mode); col = quiet; break;
            case cOwner: s = owner_name(e.uid) + ":" + group_name(e.gid); col = quiet; break;
            default: break;
          }
          fl_color(col);
          draw_line(clean_name(s, buf2), tx, base_y, tw, kDefs[c.c[k].id].right ? Align::Right : Align::Left, mid);
        }
      }
      if (r == cursor && (focused || on)) { const int in = theme.radius ? 2 : 0; line_box(x + in, y, g.cw - (list ? 0 : 1) - 2 * in, rh, focused ? theme.cursor : theme.dim); }
      if (r == dnd_row) { line_box(x, y, g.cw, rh, theme.accent); line_box(x + 1, y + 1, g.cw - 2, rh - 2, theme.accent); }
    }
    if (list && count() && theme.lines) { fl_color(theme.grid); for (int k = 0; k < c.n; k++) fl_yxline(c.c[k].x, by, by + bh - 1); }
  }

  void draw_thumbs(int a, int b) {
    const int box = thumb_px(), rh = theme.row_h;
    if (asked_scroll != scroll) { asked.clear(); asked_scroll = scroll; }
    // Ask for a size at which everything on screen fits in the cache together.
    const double scale = Fl::screen_scale(v->top_window() ? v->top_window()->screen_num() : 0), room = std::sqrt(14e6 / 3 / std::max(1, b - a));
    int want = 48;
    for (int s : {64, 96, 128, 192, 256}) if (s <= room && s < box * scale * 1.25) want = s;
    const bool focused = Fl::focus() == v;
    std::string buf;
    for (int r = a; r < b; r++) {
      const uint32_t i = idx(r);
      const Entry& e = (*ents)[i];
      int x, y; cell(r, x, y);
      const bool on = sel[i];
      const std::string p = full(i);
      const bool cut = clip_is_cut(p);
      if (on) fill_box(x + 2, y + 2, g.cw - 4, g.ch - 4, theme.sel_bg);
      const int ix = x + (g.cw - box) / 2, iy = y + 5;
      Fl_RGB_Image* im = nullptr;
      if (e.kind == Kind::File || (e.kind == Kind::Link && !e.link_to_dir)) {
        im = thumb_get(p, e.mtime, want);
        if (!im && asked.insert(p).second)
          thumb_request(p, e.mtime, want, [this, p, w = std::weak_ptr<char>(alive)] { if (!w.expired() && asked.count(p)) v->redraw(); });
      }
      if (im && !cut) {
        const double f = std::min({1.0, box * scale / im->data_w(), static_cast<double>(box) * scale / im->data_h()}) / scale;
        const double up = std::max(1.0, std::min(static_cast<double>(box) / (im->data_w() * f), static_cast<double>(box) / (im->data_h() * f)));
        const double k = std::max(im->data_w(), im->data_h()) >= want * 9 / 10 ? f * up : f;   // small pictures stay small
        const int w = std::max(1, static_cast<int>(im->data_w() * k)), h = std::max(1, static_cast<int>(im->data_h() * k));
        im->scale(w, h, 0, 1);
        im->draw(ix + (box - w) / 2, iy + (box - h) / 2);
        im->uncache();                                           // keeps the cache limit honest
      } else {
        fill_box(ix, iy, box, box, theme.panel);
        line_box(ix, iy, box, box, theme.outline);
        fl_color(cut ? theme.dim : type_color(e));
        draw_line(type_label(e), ix + 4, baseline_in(iy, box), box - 8, Align::Center);
        if (!e.is_dir()) { fl_color(theme.dim); draw_line(fmt_size(e.size), ix + 4, baseline_in(iy + box - rh, rh), box - 8, Align::Center); }
      }
      fl_color(cut ? theme.dim : on ? theme.sel_fg : type_color(e));
      draw_line(clean_name(e.name, buf), x + 4, baseline_in(y + g.ch - rh - 2, rh), g.cw - 8, Align::Center, true);
      if (r == cursor && (focused || on)) line_box(x + 2, y + 2, g.cw - 4, g.ch - 4, focused ? theme.cursor : theme.dim);
      if (r == dnd_row) line_box(x + 1, y + 1, g.cw - 2, g.ch - 2, theme.accent);
    }
  }
};

// ======================================================================== public interface
FileView::FileView(int X, int Y, int W, int H) : Fl_Group(X, Y, W, H), d(new Impl(this)) {
  d->bar = new Fl_Scrollbar(X, Y, 10, 10);
  d->bar->slider(thumb_box());
  d->bar->box(FL_FLAT_BOX);
  d->bar->color(theme.bg);
  d->bar->selection_color(theme.scroll);
  d->bar->visible_focus(0);
  d->bar->callback([](Fl_Widget* w, void* p) { auto* i = static_cast<Impl*>(p); i->scroll = static_cast<Fl_Scrollbar*>(w)->value(); i->place_edit(); i->v->redraw(); }, d.get());
  end();
  resizable(nullptr);
  box(FL_NO_BOX);
  d->sort.key = static_cast<SortKey>(std::clamp(atoi(cfg("sort_key", "0").c_str()), 0, 4));
  d->sort.desc = cfg("sort_desc", "0") == "1";
  d->sort.dirs_first = cfg("dirs_first", "1") == "1";
  d->hidden = cfg("show_hidden", "0") == "1";
  d->mode = static_cast<ViewMode>(std::clamp(atoi(cfg("view_mode", "0").c_str()), 0, 2));
  d->layout();
  views().push_back(this);
}
FileView::~FileView() {
  std::erase(views(), this);
  if (tooltip() || Fl_Tooltip::current() == this) Fl_Tooltip::enter_area(this, 0, 0, 0, 0, nullptr);
  d->alive.reset();
}

void FileView::go(const std::string& to, bool record) {
  const std::string p = norm(to, d->path);
  if (p == d->path && d->src != Source::Search && !d->hist.empty()) { reload(); return; }
  d->remember();
  if (d->hist.empty() || record) {
    if (!d->hist.empty()) d->hist.resize(d->at + 1);
    d->hist.push_back({p, {}, 0, {}});
    if (d->hist.size() > kHistory) d->hist.erase(d->hist.begin());
    d->at = d->hist.size() - 1;
  } else d->hist[d->at] = {p, {}, 0, {}};
  d->open_place(p);
}
static void open_hist(FileView::Impl& d) {
  const auto h = d.hist[d.at];
  if (h.search) { d.leave(); d.path = h.path; d.src = FileView::Source::Folder; d.run_search(*h.search); return; }
  d.open_place(h.path);
  d.restore_cursor = h.cursor; d.restore_scroll = h.scroll;
}
void FileView::back() { if (can_back()) { d->remember(); d->at--; open_hist(*d); } }
void FileView::forward() { if (can_forward()) { d->remember(); d->at++; open_hist(*d); } }
bool FileView::can_back() const { return d->at > 0; }
bool FileView::can_forward() const { return d->at + 1 < d->hist.size(); }

void FileView::up() {
  if (d->src == Source::Search) { end_search(); return; }
  if (d->src != Source::Folder || d->path == "/" || d->path.empty()) return;
  const std::string from = d->path;
  go(tk::parent(from));
  select_paths({from});
}

void FileView::reload() {
  if (d->src == Source::Search) {
    std::unordered_set<std::string> keep;
    for (auto& p : selected_paths()) keep.insert(std::move(p));
    const int s = d->scroll;
    const std::string f = d->filter;
    d->run_search(SearchOpts(d->search));
    d->pending = std::move(keep); d->scroll = s; d->filter = f;
  } else if (d->path.empty()) return;
  else if (!d->st.error.empty()) { const std::string p = d->path; d->open_place(p); }
  else {                                                         // always a full re-list, with a new watch in case the old one died
    d->start_watch();
    d->notice.clear();
    if (d->loading || d->held()) d->dirty = true; else d->load(false);
  }
}

void FileView::start_search(const SearchOpts& o) {
  if (o.query.empty()) { end_search(); return; }
  if (d->src == Source::Trash) { set_filter(o.query); return; }  // the trash is listed completely already
  d->run_search(o);
}
void FileView::end_search() {
  if (d->src != Source::Search) return;
  if (d->at < d->hist.size()) { d->hist[d->at].search.reset(); d->open_place(d->hist[d->at].path); }
}

void FileView::set_filter(const std::string& text) {
  if (text == d->filter) return;
  d->filter = text;
  if (d->press != Impl::Press::None) d->press = Impl::Press::Dead;
  d->reindex(nullptr);
  d->reveal(d->cursor);
  d->notify();
}

FileView::Source FileView::source() const { return d->src; }
const std::string& FileView::path() const { return d->path; }
std::string FileView::title() const {
  switch (d->src) {
    case Source::Trash: return cap("TRASH");
    case Source::Recent: return cap("RECENT");
    case Source::Search: return cap("SEARCH: ") + d->search.query;
    case Source::Folder: break;
  }
  std::string buf;
  return d->path == "/" || d->path.empty() ? "/" : std::string(clean_name(basename_of(d->path), buf));
}

std::vector<std::string> FileView::selected_paths() const {
  std::vector<std::string> o;
  o.reserve(d->st.selected);
  for (uint32_t i : d->rows()) if (d->sel[i]) o.push_back(d->full(i));
  return o;
}
std::vector<Entry> FileView::selected_entries() const {
  std::vector<Entry> o;
  o.reserve(d->st.selected);
  for (uint32_t i : d->rows()) if (d->sel[i]) o.push_back((*d->ents)[i]);
  return o;
}

void FileView::select_all() { for (uint32_t i : d->rows()) d->sel[i] = true; d->touched(); }
void FileView::select_none() { d->clear_sel(); d->touched(); }
void FileView::select_invert() { for (uint32_t i : d->rows()) d->sel[i] = !d->sel[i]; d->touched(); }
void FileView::select_glob(const std::string& glob) {
  const Matcher m(glob);
  d->clear_sel();
  int first = -1;
  for (int r = 0; r < d->count(); r++) if (m(d->ent(r).name)) { d->sel[d->idx(r)] = true; if (first < 0) first = r; }
  if (first >= 0) { d->cursor = d->anchor = first; d->reveal(first); }
  d->touched();
}
// Entries that are not listed yet are selected as soon as a refresh brings them in.
void FileView::select_paths(const std::vector<std::string>& paths) {
  std::unordered_set<std::string> want;
  for (const auto& p : paths) {
    if (d->src != Source::Folder) want.insert(p);
    else if (tk::parent(p) == d->path) want.insert(basename_of(p));
  }
  if (want.empty()) return;
  int first = -1; size_t found = 0;
  std::vector<uint32_t> hits;
  for (int r = 0; r < d->count(); r++) if (want.count(d->key(d->idx(r)))) { hits.push_back(d->idx(r)); found++; if (first < 0) first = r; }
  if (found) {
    d->clear_sel();
    for (uint32_t i : hits) d->sel[i] = true;
    d->cursor = d->anchor = first;
    d->reveal(first);
    d->recount(); redraw(); d->notify();
  }
  if (found < want.size()) {
    d->pending = std::move(want);
    if (d->src == Source::Folder && !d->loading && !d->hist.empty()) d->changed();
  } else d->pending.clear();
}

void FileView::activate() {
  auto paths = selected_paths();
  auto es = selected_entries();
  if (paths.empty() && d->cursor >= 0 && d->cursor < d->count()) { paths.push_back(d->full(d->idx(d->cursor))); es.push_back(d->ent(d->cursor)); }
  if (paths.empty()) return;
  const std::weak_ptr<char> life = d->alive;
  MainWindow* win = main_of(this);
  if (paths.size() == 1 && es[0].is_dir()) { go(paths[0]); return; }
  std::vector<std::string> files, dirs;
  for (size_t i = 0; i < paths.size(); i++) {
    if (es[i].kind == Kind::BrokenLink) { if (win) win->flash("Broken link: " + to_utf8_display(es[i].name), true); continue; }
    (es[i].is_dir() ? dirs : files).push_back(paths[i]);
  }
  if (d->src == Source::Trash && !files.empty()) { if (win) win->flash("Restore the item to open it", true); files.clear(); }
  if (files.size() + dirs.size() > 15 && !dlg_confirm("Open many items", "Open " + std::to_string(files.size() + dirs.size()) + " items at once?", "Open", false)) return;
  if (life.expired()) return;
  if (!files.empty()) open_files(files, "", [life, this](std::string err) { if (!err.empty() && !life.expired()) { d->notice = err; d->notify(); } });
  for (const auto& p : dirs) { if (life.expired()) return; if (on_open_in_new_tab) on_open_in_new_tab(p); }
}

void FileView::begin_inline_rename() {
  if (d->src == Source::Trash || d->cursor < 0 || d->cursor >= d->count()) return;
  d->cancel_edit();
  if (!d->selected(d->cursor)) {                                 // rename what is selected, not a stray cursor
    for (int r = 0; r < d->count(); r++) if (d->selected(r)) { d->cursor = r; break; }
    if (!d->selected(d->cursor)) d->select_only(d->cursor);
  }
  d->reveal(d->cursor);
  const Entry& e = d->ent(d->cursor);
  d->edit_row = d->cursor;
  d->edit_name = d->key(d->idx(d->cursor));
  Fl_Group* cur = Fl_Group::current();
  Fl_Group::current(nullptr);
  auto* in = new Impl::Editor(d.get());
  Fl_Group::current(cur);
  in->box(FL_DOWN_BOX); in->color(theme.field); in->textcolor(theme.field_fg); in->cursor_color(theme.accent); in->selection_color(theme.sel_bg);
  in->textfont(theme.font); in->textsize(theme.size);
  add(in);
  d->edit = in;
  const std::string name = to_utf8_display(e.name);
  in->value(name.c_str());
  size_t stem = name.size();
  if (!e.is_dir()) {
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) stem = dot;
    if (stem > 4 && name.compare(stem - 4, 4, ".tar") == 0) stem -= 4;
  }
  d->place_edit();
  in->take_focus();
  in->insert_position(static_cast<int>(stem), 0);
  redraw();
}

void FileView::set_sort(Sort s) {
  if (d->src == Source::Trash || d->src == Source::Recent) d->special = s;
  else {
    d->sort = s;
    cfg_set("sort_key", std::to_string(static_cast<int>(s.key))); cfg_set("sort_desc", s.desc ? "1" : "0"); cfg_set("dirs_first", s.dirs_first ? "1" : "0");
  }
  if (d->next) { d->sort_next(); d->notify(); return; }          // a listing is being sorted: sort it the new way instead
  if (d->src == Source::Search || d->ents->size() < kAsyncSort) {
    Index o = make_order(*d->ents, d->extra.get(), d->order_by(), d->src == Source::Trash);
    d->reindex(&o);
    d->reveal(d->cursor);
  } else {
    const uint64_t sg = ++d->sort_gen;
    auto done = d->guard([i = d.get(), sg](std::shared_ptr<Index> o) { if (sg != i->sort_gen || o->size() != i->ents->size()) return; if (i->press != Impl::Press::None) i->press = Impl::Press::Dead; i->reindex(o.get()); i->reveal(i->cursor); i->notify(); });
    io_task([e = d->ents, x = d->extra, by = d->order_by(), when = d->src == Source::Trash, done] { auto o = std::make_shared<Index>(make_order(*e, x.get(), by, when)); post([=] { done(o); }); });
  }
  redraw();
  d->notify();
}
Sort FileView::sort() const { return d->active_sort(); }
void FileView::set_show_hidden(bool on) {
  if (on == d->hidden) return;
  d->hidden = on;
  cfg_set("show_hidden", on ? "1" : "0");
  if (d->press != Impl::Press::None) d->press = Impl::Press::Dead;
  d->reindex(nullptr);
  d->reveal(d->cursor);
  d->notify();
}
bool FileView::show_hidden() const { return d->hidden; }
void FileView::set_mode(ViewMode m) {
  if (m == d->mode) return;
  d->cancel_edit();
  int a, b; d->visible(a, b);
  const int keep = d->cursor >= a && d->cursor < b ? d->cursor : a;
  d->mode = m;
  if (d->press != Impl::Press::None) d->press = Impl::Press::Dead;
  cfg_set("view_mode", std::to_string(static_cast<int>(m)));
  if (m == ViewMode::Compact) d->measure_compact();
  d->scroll = 0; d->tip_row = -1;
  d->layout();
  if (d->count()) d->reveal(std::min(keep, d->count() - 1));
  redraw();
  d->notify();
}
ViewMode FileView::mode() const { return d->mode; }
FileView::Stats FileView::stats() const { Stats s = d->st; if (s.error.empty()) s.error = d->notice; return s; }

void FileView::draw() {
  if (damage() == FL_DAMAGE_CHILD) { if (d->bar->visible()) update_child(*d->bar); if (d->edit && d->edit->visible()) update_child(*d->edit); return; }
  d->draw();
}
void FileView::resize(int X, int Y, int W, int H) {
  Fl_Widget::resize(X, Y, W, H);
  if (d) { d->layout(); redraw(); }
}

int FileView::handle(int e) {
  const bool on_bar = d->bar->visible() && Fl::event_inside(d->bar), on_edit = d->edit && d->edit->visible() && Fl::event_inside(d->edit);
  switch (e) {
    case FL_PUSH:
      if (on_bar || on_edit) return Fl_Group::handle(e);
      return d->push();
    case FL_DRAG: return d->drag();
    case FL_RELEASE: return d->release();
    case FL_ENTER: case FL_MOVE:
      if (on_bar || on_edit) { if (window() && on_bar) window()->cursor(FL_CURSOR_DEFAULT); Fl_Group::handle(e); return 1; }
      d->hover();
      return 1;
    case FL_LEAVE: d->tip_row = -1; if (window()) window()->cursor(FL_CURSOR_DEFAULT); return 1;
    case FL_MOUSEWHEEL: {
      const int dy = Fl::event_dy() ? Fl::event_dy() : d->g.horiz ? Fl::event_dx() : 0;
      if (!dy) return 0;
      if (Fl::event_state(FL_CTRL)) { theme_zoom(dy < 0 ? 1 : -1); return 1; }
      d->set_scroll(d->scroll + dy * d->step());
      d->tip_row = -1;
      return 1;
    }
    case FL_FOCUS: redraw(); if (on_focus) on_focus(); return 1;
    case FL_UNFOCUS: redraw(); return 1;
    case FL_KEYBOARD: return d->edit && Fl::focus() == d->edit ? 0 : d->keyboard();
    case FL_DND_ENTER: case FL_DND_DRAG:
      if (!d->accepts_drop()) return 0;
      d->drag_over();
      return 1;
    case FL_DND_LEAVE: d->dnd_over = false; d->dnd_row = -1; redraw(); return 1;
    case FL_DND_RELEASE:
      if (!d->accepts_drop()) return 0;
      d->dropping = true;
      native_uris(true);
      return 1;
    case FL_PASTE:
      if (!d->dropping) return 0;                                // Ctrl+V goes through clip_paste_into
      d->dropping = false;
      native_uris(false);
      d->drop(std::string(Fl::event_text() ? Fl::event_text() : "", static_cast<size_t>(std::max(0, Fl::event_length()))));
      return 1;
    case FL_HIDE: case FL_DEACTIVATE:
      Fl::remove_timeout(Impl::tick_autoscroll, d.get());
      d->press = Impl::Press::None;
      return Fl_Group::handle(e);
    default: return Fl_Group::handle(e);
  }
}

void fileviews_restyle() { FileView::Impl::restyle_all(); }
OpDone select_results_in(const std::string& dir) { return FileView::Impl::expect_results(dir); }
}

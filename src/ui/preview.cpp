#include "fileview_private.h"
#include <FL/fl_draw.H>
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tk::ui {
namespace {
constexpr size_t kTextHead = 64 * 1024, kDirNames = 300;

struct Content {
  std::string path, name;
  Entry e; bool have_entry = false;
  std::string link_target, mime, err, note;                 // note: one dim line above the body
  std::vector<std::pair<std::string, std::string>> extra;
  std::string text; std::vector<uint32_t> lines;            // text split by offset, not per-line strings
  std::unique_ptr<Fl_RGB_Image> img; int iw = 0, ih = 0;
  bool busy = true;
};

struct Head { std::string text, note, err; bool same = false, is_dir = false; struct stat st{}, lst{}; std::string target; };

void set_text(Content& c, std::string t) {
  c.text = std::move(t);
  c.lines.clear();
  if (c.text.empty()) return;
  c.lines.push_back(0);
  for (size_t i = 0; i < c.text.size(); i++) if (c.text[i] == '\n' && i + 1 < c.text.size()) c.lines.push_back(static_cast<uint32_t>(i + 1));
}

std::string hexdump(const unsigned char* p, size_t n) {
  std::string o; char b[32];
  for (size_t i = 0; i < n; i += 8) {
    snprintf(b, sizeof b, "%04zx ", i); o += b;
    for (size_t j = i; j < i + 8; j++) { if (j < n) { snprintf(b, sizeof b, " %02x", p[j]); o += b; } else o += "   "; }
    o += "  ";
    for (size_t j = i; j < std::min(n, i + 8); j++) o += p[j] >= 0x20 && p[j] < 0x7f ? static_cast<char>(p[j]) : '.';
    o += '\n';
  }
  return o;
}

// Runs on an io thread. Only regular files are opened, so FIFOs and devices cannot block or be consumed.
Head read_head(const std::string& path, bool want_text, int64_t old_mtime_ns, int64_t old_size) {
  Head h;
  if (lstat(path.c_str(), &h.lst)) { h.err = strerror(errno); return h; }
  h.st = h.lst;
  if (S_ISLNK(h.lst.st_mode)) {
    char b[PATH_MAX]; const ssize_t n = readlink(path.c_str(), b, sizeof b);
    if (n > 0) h.target.assign(b, static_cast<size_t>(n));
    if (stat(path.c_str(), &h.st)) { h.st = h.lst; h.note = "broken link"; return h; }
  }
  h.is_dir = S_ISDIR(h.st.st_mode);
  owner_name(h.st.st_uid); group_name(h.st.st_gid);          // fills the cache here, so drawing never blocks on a lookup
  if (h.st.st_mtim.tv_sec * 1000000000LL + h.st.st_mtim.tv_nsec == old_mtime_ns && h.st.st_size == old_size) { h.same = true; return h; }
  if (h.is_dir || !want_text) return h;
  if (!S_ISREG(h.st.st_mode)) { h.note = "special file"; return h; }
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
  if (fd < 0) { h.note = strerror(errno); return h; }
  struct stat now{};
  std::string buf;
  if (!fstat(fd, &now) && S_ISREG(now.st_mode)) {
    buf.resize(kTextHead);
    size_t got = 0;
    while (got < buf.size()) { const ssize_t n = read(fd, buf.data() + got, buf.size() - got); if (n < 0 && errno == EINTR) continue; if (n <= 0) break; got += static_cast<size_t>(n); }
    buf.resize(got);
  }
  close(fd);
  if (buf.empty()) { h.note = "empty file"; return h; }
  const size_t probe = std::min<size_t>(buf.size(), 8192);
  size_t odd = 0;
  for (size_t i = 0; i < probe; i++) { const auto c = static_cast<unsigned char>(buf[i]); if (!c) { odd = probe; break; } if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != 0x1b) odd++; }
  if (odd * 20 > probe) {
    h.note = "binary";
    h.text = hexdump(reinterpret_cast<const unsigned char*>(buf.data()), std::min<size_t>(buf.size(), 512));
    return h;
  }
  if (buf.size() == kTextHead) {
    h.note = "first 64 KB";
    const size_t nl = buf.rfind('\n');                       // avoids ending inside a character
    if (nl != std::string::npos && nl > kTextHead / 2) buf.resize(nl);
  }
  std::string clean;
  clean.reserve(buf.size() + buf.size() / 8);
  for (char c : buf) { if (c == '\t') clean += "    "; else if (c == '\n') clean += c; else if (c == '\r') continue; else if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) clean += '.'; else clean += c; }
  h.text = to_utf8_display(clean);
  return h;
}
}

struct PreviewPane::Impl {
  class Canvas : public Fl_Widget {
  public:
    Impl* d; int scroll = 0, content_h = 0;
    Canvas(int X, int Y, int W, int H, Impl* i) : Fl_Widget(X, Y, W, H), d(i) {}
    void draw() override { d->draw(*this); }
    int handle(int ev) override {
      if (ev == FL_ENTER || ev == FL_PUSH) return 1;
      if (ev != FL_MOUSEWHEEL || !Fl::event_dy()) return Fl_Widget::handle(ev);
      const int s = std::clamp(scroll + Fl::event_dy() * 3 * theme.row_h, 0, std::max(0, content_h - h()));
      if (s != scroll) { scroll = s; redraw(); }
      return 1;
    }
  };
  PreviewPane* pane; Canvas* canvas = nullptr;
  std::shared_ptr<char> alive = std::make_shared<char>();
  uint64_t gen = 0;
  std::string wanted;
  Content c;
  CancelPtr listing;
  int64_t seen_mtime = -1, seen_size = -1;

  explicit Impl(PreviewPane* p) : pane(p) {}
  ~Impl() { Fl::remove_timeout(fire, this); Fl::remove_timeout(repaint, this); if (listing) listing->flag = true; }
  static void repaint(void* p) { static_cast<Impl*>(p)->canvas->redraw(); }
  static void fire(void* p) { static_cast<Impl*>(p)->start(); }

  template <class F> auto guard(F f) {                       // UI-thread callback dropped if the pane died or moved on
    return [this, f, g = gen, w = std::weak_ptr<char>(alive)](auto&&... a) { if (w.expired() || g != gen) return; f(std::forward<decltype(a)>(a)...); canvas->redraw(); };
  }

  void start() {
    gen++;
    if (listing) { listing->flag = true; listing.reset(); }
    const bool again = c.path == wanted && !c.busy && (c.e.is_dir() || !c.mime.empty());   // else a load was cut short
    const std::string path = wanted;
    const bool img = image_ext(path);
    auto got = guard([this, again, path, img](std::shared_ptr<Head> h) { if (!(again && h->same)) fill(path, *h, img); });
    const int64_t m = again ? seen_mtime : -1, s = again ? seen_size : -1;
    io_task([=] { auto h = std::make_shared<Head>(read_head(path, !img, m, s)); post([=] { got(h); }); });
  }

  void fill(const std::string& path, Head& h, bool img) {
    const bool again = c.path == path;
    c = Content{};
    c.path = path; c.name = basename_of(path);
    if (!again) canvas->scroll = 0;
    seen_mtime = h.st.st_mtim.tv_sec * 1000000000LL + h.st.st_mtim.tv_nsec; seen_size = h.st.st_size;
    c.err = h.err; c.note = h.note; c.link_target = h.target;
    c.busy = false;
    if (!h.err.empty()) return;
    c.have_entry = true;
    c.e.name = c.name; c.e.size = static_cast<uint64_t>(h.st.st_size); c.e.mtime = h.st.st_mtime;
    c.e.mode = h.st.st_mode; c.e.uid = h.st.st_uid; c.e.gid = h.st.st_gid;
    const bool link = S_ISLNK(h.lst.st_mode);
    c.e.kind = link ? (S_ISLNK(h.st.st_mode) ? Kind::BrokenLink : Kind::Link) : h.is_dir ? Kind::Dir : S_ISREG(h.st.st_mode) ? Kind::File : Kind::Other;
    c.e.link_to_dir = link && h.is_dir;
    set_text(c, std::move(h.text));
    if (h.is_dir) { summarise(path); return; }
    mime_of(path, guard([this](std::string m, std::string desc) { c.mime = desc.empty() ? m : desc; }));
    if (!S_ISREG(h.st.st_mode) || (!img && c.note != "binary")) return;
    const int box = std::clamp(static_cast<int>(std::max(pane->w(), 400) * Fl::screen_scale(pane->top_window() ? pane->top_window()->screen_num() : 0)), 256, 1024);
    if (img) c.busy = true;
    auto done = guard([this, img](std::shared_ptr<Pixels> p) {
      c.busy = false;
      c.img.reset(to_image(*p));
      if (c.img) { c.iw = p->orig_w; c.ih = p->orig_h; if (!img) set_text(c, {}); } else if (img) c.note = p->err;
    });
    const int64_t mt = c.e.mtime;
    // Cancelled lookups still sit in the queue, so skip the decode once the pane has moved on.
    auto stale = std::make_shared<Cancel>();
    if (job) job->flag = true;
    job = stale;
    image_task([=] { if (stale->flag) return; auto p = decode_image(path, mt, box, box); post([=] { done(p); }); }, true);
  }
  CancelPtr job;

  struct Summary { size_t dirs = 0, files = 0, hidden = 0; uint64_t bytes = 0; int64_t newest = 0; std::string names; };
  void summarise(const std::string& path) {
    c.busy = true;
    listing = list_dir(path, guard([this](Entries es, std::string err) {
      if (!err.empty() || !es) { c.busy = false; c.note = err; return; }
      auto done = guard([this](std::shared_ptr<Summary> s) {
        c.busy = false;
        c.extra = {{"ITEMS", std::to_string(s->dirs + s->files) + "  (" + std::to_string(s->dirs) + " dirs, " + std::to_string(s->files) + " files)"}};
        if (s->hidden) c.extra.push_back({"HIDDEN", std::to_string(s->hidden)});
        c.extra.push_back({"IN FILES", fmt_size(s->bytes)});
        if (s->newest) c.extra.push_back({"NEWEST", fmt_time(s->newest)});
        if (s->dirs + s->files == 0) c.note = "empty folder";
        set_text(c, std::move(s->names));
      });
      io_task([=] {
        auto s = std::make_shared<Summary>();
        std::vector<const Entry*> v; v.reserve(es->size());
        for (const Entry& e : *es) {
          (e.is_dir() ? s->dirs : s->files)++;
          if (!e.is_dir()) s->bytes += e.size;
          s->newest = std::max(s->newest, e.mtime);
          if (e.hidden()) s->hidden++; else v.push_back(&e);
        }
        const size_t n = std::min(v.size(), kDirNames);
        std::partial_sort(v.begin(), v.begin() + static_cast<ptrdiff_t>(n), v.end(), [](const Entry* a, const Entry* b) { return entry_less(*a, *b, Sort{}); });
        std::string buf;
        for (size_t i = 0; i < n; i++) { s->names += clean_name(v[i]->name, buf); s->names += v[i]->is_dir() ? "/\n" : "\n"; }
        if (v.size() > n) s->names += "... " + std::to_string(v.size() - n) + " more\n";
        post([=] { done(s); });
      });
    }));
  }

  void draw(Canvas& w) {
    const int X = w.x(), Y = w.y(), W = w.w(), H = w.h();
    fl_push_clip(X, Y, W, H);
    fl_color(theme.panel); fl_rectf(X, Y, W, H);
    fl_color(theme.grid); fl_yxline(X, Y, Y + H - 1);
    fl_font(theme.font, theme.size);
    const int rh = theme.row_h, x = X + 7, tw = W - 14;
    int y = Y - w.scroll;
    const bool show = !c.path.empty() && c.path == wanted;
    auto line = [&](std::string_view s, Fl_Color col, int ind = 0, bool mid = false) {
      if (y + rh > Y && y < Y + H) { fl_color(col); draw_line(s, x + ind, baseline_in(y, rh), tw - ind, Align::Left, mid); }
      y += rh;
    };
    auto rule = [&] { fl_color(theme.grid); fl_xyline(X, y + 2, X + W - 1); y += 5; };
    std::string buf;
    fill_box(X + 1, y, W - 1, rh + 2, theme.section, 0);
    y++;
    if (!show) line(cap(wanted.empty() ? "PREVIEW" : "LOADING..."), theme.dim);
    else line(clean_name(c.name.empty() ? std::string_view("/") : std::string_view(c.name), buf), theme.heading, 0, true);
    y++;
    if (show && !c.err.empty()) { y += 4; line(c.err, theme.bad); }
    if (show && c.have_entry) {
      const int kw = 10 * char_w();
      auto kv = [&](std::string_view k, std::string_view v, Fl_Color col) { const int y0 = y; line(cap(std::string(k)), theme.dim); y = y0; line(v, col, kw, true); };
      y += 4;
      kv("TYPE", c.mime.empty() ? type_label(c.e) : c.mime, type_color(c.e));
      if (!c.e.is_dir()) kv("SIZE", fmt_size(c.e.size) + (c.e.size >= 1024 ? "  (" + std::to_string(c.e.size) + " B)" : ""), theme.text);
      if (c.iw > 0) kv("PIXELS", std::to_string(c.iw) + " x " + std::to_string(c.ih), theme.text);
      for (const auto& [k, v] : c.extra) kv(k, v, theme.text);
      kv("MODIFIED", fmt_time(c.e.mtime), theme.text);
      kv("MODE", fmt_mode(c.e.mode), theme.text);
      kv("OWNER", owner_name(c.e.uid) + ":" + group_name(c.e.gid), theme.text);
      if (!c.link_target.empty()) kv("TARGET", clean_name(c.link_target, buf), theme.link);
      if (c.busy || !c.note.empty()) { std::string up = c.busy ? "LOADING..." : c.note; for (char& ch : up) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 32); rule(); line(cap(up), theme.dim); }
      rule();
    }
    if (show && c.img) {
      const double s = Fl::screen_scale(w.window() ? w.window()->screen_num() : 0);
      const int dw = std::max(1, static_cast<int>(c.img->data_w() / s)), dh = std::max(1, static_cast<int>(c.img->data_h() / s));
      const double f = std::min(1.0, static_cast<double>(tw) / dw);
      const int iw = std::max(1, static_cast<int>(dw * f)), ih = std::max(1, static_cast<int>(dh * f));
      c.img->scale(iw, ih, 0, 1);
      c.img->draw(X + (W - iw) / 2, y + 3);
      c.img->uncache();                                     // do not keep a second copy in the display server or cairo
      y += ih + 8;
    }
    if (show && !c.lines.empty()) {
      const int first = std::max(0, (Y - y) / rh), n = static_cast<int>(c.lines.size()), last = std::min(n, first + H / rh + 2), top = y;
      const int ui = theme.font; theme.font = theme.mono_font;   // file contents always line up
      fl_font(theme.font, theme.size);
      for (int i = first; i < last; i++) {
        y = top + i * rh;
        const size_t a = c.lines[static_cast<size_t>(i)], b = i + 1 < n ? c.lines[static_cast<size_t>(i) + 1] : c.text.size();
        std::string_view s = std::string_view(c.text).substr(a, b - a);
        while (!s.empty() && s.back() == '\n') s.remove_suffix(1);
        line(s, theme.text);
      }
      theme.font = ui; fl_font(ui, theme.size);
      y = top + n * rh;
    }
    w.content_h = y - Y + w.scroll + 4;
    fl_pop_clip();
    if (w.scroll > std::max(0, w.content_h - H)) { w.scroll = std::max(0, w.content_h - H); Fl::add_timeout(0, repaint, this); }
  }
};

PreviewPane::PreviewPane(int X, int Y, int W, int H) : Fl_Group(X, Y, W, H), d(new Impl(this)) {
  d->canvas = new Impl::Canvas(X, Y, W, H, d.get());
  end();
  box(FL_NO_BOX);
}
PreviewPane::~PreviewPane() = default;

// Called on every cursor move, so loading waits for a short pause.
void PreviewPane::show_path(const std::string& path) {
  if (path.empty()) { clear_path(); return; }
  const bool moved = path != d->wanted;
  d->wanted = path;
  Fl::remove_timeout(Impl::fire, d.get());
  Fl::add_timeout(moved ? 0.08 : 0.25, Impl::fire, d.get());
  if (moved) d->gen++;                                      // nothing still in flight belongs to this path
}

void PreviewPane::clear_path() {
  if (d->wanted.empty() && d->c.path.empty()) return;
  Fl::remove_timeout(Impl::fire, d.get());
  d->gen++;
  if (d->listing) { d->listing->flag = true; d->listing.reset(); }
  if (d->job) d->job->flag = true;
  d->wanted.clear();
  d->c = Content{};
  d->canvas->scroll = 0;
  d->canvas->redraw();
}

void PreviewPane::resize(int X, int Y, int W, int H) {
  Fl_Widget::resize(X, Y, W, H);
  if (d && d->canvas) d->canvas->resize(X, Y, W, H);
}
}

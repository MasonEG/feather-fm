#include "fileview_private.h"
#include "theme_private.h"
#include <atomic>
#include <FL/Fl_BMP_Image.H>
#include <FL/Fl_GIF_Image.H>
#include <FL/Fl_PNG_Image.H>
#include <FL/Fl_SVG_Image.H>
#include <algorithm>
#include <condition_variable>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <glib.h>
#include <list>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <jpeglib.h>      // FLTK's bundled copy: lets large photos be decoded at reduced scale

namespace tk::ui {
// ---------------------------------------------------------------- workers
namespace {
constexpr size_t kQueueMax = 800;
struct Job { Fn run, dropped; };
struct Worker { std::mutex m; std::condition_variable cv; std::deque<Job> urgent, normal; bool started = false; };
Worker& worker() { static Worker* w = new Worker; return *w; }   // leaked: the detached thread outlives statics

void worker_main() {
  Worker& w = worker();
  for (;;) {
    Job j;
    {
      std::unique_lock l(w.m);
      w.cv.wait(l, [&] { return !w.urgent.empty() || !w.normal.empty(); });
      auto& q = w.urgent.empty() ? w.normal : w.urgent;
      j = std::move(q.front());                                  // newest first: that is what is on screen
      q.pop_front();
    }
    j.run();
  }
}
}

void image_task(Fn run, bool urgent, Fn dropped) {
  Worker& w = worker();
  Fn lost;
  {
    std::lock_guard l(w.m);
    (urgent ? w.urgent : w.normal).push_front({std::move(run), std::move(dropped)});
    if (w.normal.size() > kQueueMax) { lost = std::move(w.normal.back().dropped); w.normal.pop_back(); }
    if (!w.started) { w.started = true; std::thread(worker_main).detach(); }
  }
  w.cv.notify_one();
  if (lost) post(std::move(lost));
}

void io_task(Fn run) { std::thread(std::move(run)).detach(); }

// ---------------------------------------------------------------- decoding (worker thread)
namespace {
constexpr size_t kMaxFile = 96u << 20, kMaxSvg = 2u << 20;
constexpr uint64_t kMaxPixels = 40'000'000, kMaxJpegPixels = 200'000'000, kMaxProgressive = 60'000'000;
using Bytes = std::vector<unsigned char>;

bool read_file(const std::string& path, Bytes& out, size_t limit, std::string& err) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
  if (fd < 0) { err = strerror(errno); return false; }
  struct stat st{};
  bool ok = false;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode)) err = "not a regular file";
  else if (static_cast<uint64_t>(st.st_size) > limit) err = "image file too large to preview";
  else {
    out.resize(static_cast<size_t>(st.st_size) + 1);             // trailing NUL for the SVG parser
    size_t n = 0;
    while (n + 1 < out.size()) { const ssize_t r = read(fd, out.data() + n, out.size() - 1 - n); if (r < 0 && errno == EINTR) continue; if (r <= 0) break; n += static_cast<size_t>(r); }
    out.resize(n + 1); out[n] = 0;
    ok = n > 0;
    if (!ok) err = "empty file";
  }
  close(fd);
  return ok;
}

unsigned u16(const unsigned char* p) { return p[0] | p[1] << 8; }
uint32_t u32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
uint32_t b32(const unsigned char* p) { return static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// Area-averaging downscale, composited over the theme background. Never enlarges.
std::atomic<uint32_t> g_matte{0};
void shrink(const unsigned char* src, int sw, int sh, int d, int ld, int max_w, int max_h, Pixels& out) {
  if (sw <= 0 || sh <= 0 || d < 1 || d > 4) { out.err = "unsupported image"; return; }
  if (!ld) ld = sw * d;
  const double f = std::min({1.0, static_cast<double>(max_w) / sw, static_cast<double>(max_h) / sh});
  const int w = std::max(1, static_cast<int>(sw * f)), h = std::max(1, static_cast<int>(sh * f));
  out.rgb.reset(new unsigned char[static_cast<size_t>(w) * h * 3]);
  out.w = w; out.h = h;
  const bool alpha = d == 2 || d == 4, colour = d >= 3;
  const uint32_t matte = g_matte; const unsigned mr = matte >> 16 & 255, mg = matte >> 8 & 255, mb = matte & 255;
  unsigned char* o = out.rgb.get();
  for (int y = 0; y < h; y++) {
    const int y0 = static_cast<int>(static_cast<int64_t>(y) * sh / h), y1 = std::max(y0 + 1, static_cast<int>(static_cast<int64_t>(y + 1) * sh / h));
    for (int x = 0; x < w; x++) {
      const int x0 = static_cast<int>(static_cast<int64_t>(x) * sw / w), x1 = std::max(x0 + 1, static_cast<int>(static_cast<int64_t>(x + 1) * sw / w));
      uint64_t r = 0, g = 0, b = 0;
      for (int yy = y0; yy < y1; yy++) {
        const unsigned char* p = src + static_cast<ptrdiff_t>(yy) * ld + static_cast<ptrdiff_t>(x0) * d;
        for (int xx = x0; xx < x1; xx++, p += d) {
          const unsigned a = alpha ? p[d - 1] : 255;
          r += p[0] * a + mr * (255 - a); g += p[colour ? 1 : 0] * a + mg * (255 - a); b += p[colour ? 2 : 0] * a + mb * (255 - a);
        }
      }
      const uint64_t n = static_cast<uint64_t>(y1 - y0) * (x1 - x0) * 255;
      *o++ = static_cast<unsigned char>(r / n); *o++ = static_cast<unsigned char>(g / n); *o++ = static_cast<unsigned char>(b / n);
    }
  }
}

void orient(Pixels& p, int o) {                                    // EXIF orientation 2..8
  if (o < 2 || o > 8 || !p.rgb) return;
  const int w = p.w, h = p.h, nw = o >= 5 ? h : w, nh = o >= 5 ? w : h;
  std::unique_ptr<unsigned char[]> n(new unsigned char[static_cast<size_t>(w) * h * 3]);
  for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) {
    int sx = x, sy = y;
    switch (o) {
      case 2: sx = w - 1 - x; break;
      case 3: sx = w - 1 - x; sy = h - 1 - y; break;
      case 4: sy = h - 1 - y; break;
      case 5: sx = y; sy = x; break;
      case 6: sx = y; sy = h - 1 - x; break;
      case 7: sx = w - 1 - y; sy = h - 1 - x; break;
      case 8: sx = w - 1 - y; sy = x; break;
    }
    memcpy(&n[(static_cast<size_t>(y) * nw + x) * 3], &p.rgb[(static_cast<size_t>(sy) * w + sx) * 3], 3);
  }
  p.rgb = std::move(n);
  p.w = nw; p.h = nh;
  if (o >= 5) std::swap(p.orig_w, p.orig_h);
}

int exif_orientation(const unsigned char* p, size_t n) {           // p: APP1 payload
  if (n < 14 || memcmp(p, "Exif\0\0", 6)) return 1;
  p += 6; n -= 6;
  const bool le = p[0] == 'I';
  auto r16 = [&](size_t o) -> unsigned { return le ? p[o] | p[o + 1] << 8 : p[o] << 8 | p[o + 1]; };
  const uint32_t ifd = le ? u32(p + 4) : b32(p + 4);
  if (ifd > n || n - ifd < 2) return 1;
  const unsigned count = r16(ifd);
  for (unsigned i = 0; i < count; i++) {
    const size_t e = static_cast<size_t>(ifd) + 2 + i * 12u;
    if (e + 12 > n) break;
    if (r16(e) == 0x0112) return static_cast<int>(r16(e + 8));
  }
  return 1;
}

struct JpegErr { jpeg_error_mgr mgr; jmp_buf jump; };
extern "C" {
static void jpeg_fail(j_common_ptr c) { longjmp(reinterpret_cast<JpegErr*>(c->err)->jump, 1); }
static void jpeg_quiet(j_common_ptr) {}
static void jpeg_quiet2(j_common_ptr, int) {}
}

// Raw C state only: longjmp must not skip destructors. Returns a malloc'd buffer or null.
unsigned char* jpeg_raw(const unsigned char* data, size_t len, int max_w, int max_h, int& w, int& h, int& d, int& ow, int& oh, int& rot) {
  jpeg_decompress_struct c;
  JpegErr err;
  unsigned char* volatile buf = nullptr;
  c.err = jpeg_std_error(&err.mgr);
  err.mgr.error_exit = jpeg_fail; err.mgr.output_message = jpeg_quiet; err.mgr.emit_message = jpeg_quiet2;
  if (setjmp(err.jump)) { jpeg_destroy_decompress(&c); free(buf); return nullptr; }
  jpeg_create_decompress(&c);
  jpeg_mem_src(&c, data, len);
  jpeg_save_markers(&c, JPEG_APP0 + 1, 0xFFFF);
  jpeg_read_header(&c, TRUE);
  ow = static_cast<int>(c.image_width); oh = static_cast<int>(c.image_height);
  const uint64_t px = static_cast<uint64_t>(ow) * static_cast<uint64_t>(oh);
  for (jpeg_saved_marker_ptr m = c.marker_list; m; m = m->next)
    if (m->marker == JPEG_APP0 + 1) { rot = exif_orientation(m->data, m->data_length); break; }
  if (px <= (c.progressive_mode ? kMaxProgressive : kMaxJpegPixels)) {
    if (c.num_components == 1) c.out_color_space = JCS_GRAYSCALE;
    else if (c.jpeg_color_space == JCS_CMYK || c.jpeg_color_space == JCS_YCCK) c.out_color_space = JCS_CMYK;
    else c.out_color_space = JCS_RGB;
    const double want = std::min(static_cast<double>(max_w) / ow, static_cast<double>(max_h) / oh);
    c.scale_denom = 8; c.scale_num = 8;
    for (unsigned s = 1; s < 8; s++) if (s / 8.0 >= want) { c.scale_num = s; break; }
    jpeg_start_decompress(&c);
    w = static_cast<int>(c.output_width); h = static_cast<int>(c.output_height); d = c.output_components;
    const size_t row = static_cast<size_t>(w) * static_cast<size_t>(d);
    buf = static_cast<unsigned char*>(calloc(static_cast<size_t>(h), row));
    if (buf) while (c.output_scanline < c.output_height) { JSAMPROW r = buf + row * c.output_scanline; jpeg_read_scanlines(&c, &r, 1); }
    if (buf && d == 4) {                                          // CMYK (Adobe files store it inverted) to RGB
      const bool inv = c.saw_Adobe_marker;
      unsigned char *s = buf, *o = buf;
      for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); i++, s += 4, o += 3) {
        const unsigned k = inv ? s[3] : 255 - s[3];
        for (int j = 0; j < 3; j++) o[j] = static_cast<unsigned char>((inv ? s[j] : 255u - s[j]) * k / 255);
      }
      d = 3;
    }
  }
  jpeg_destroy_decompress(&c);                                     // abandons any unread data
  return buf;
}

void decode_jpeg(const Bytes& b, int max_w, int max_h, Pixels& out) {
  int w = 0, h = 0, d = 0, rot = 1;
  if (unsigned char* raw = jpeg_raw(b.data(), b.size() - 1, max_w, max_h, w, h, d, out.orig_w, out.orig_h, rot)) {
    shrink(raw, w, h, d, 0, max_w, max_h, out);
    free(raw);
    orient(out, rot);
  } else out.err = "damaged or oversized JPEG";
}

// FLTK's BMP reader trusts the palette count (256-entry stack array), so check the header first.
bool bmp_ok(const Bytes& b, int& w, int& h) {
  if (b.size() < 55) return false;
  const unsigned char* p = b.data();
  if (u32(p + 14) < 40 || u32(p + 14) > 200) return false;
  const auto sw = static_cast<int32_t>(u32(p + 18)), sh = static_cast<int32_t>(u32(p + 22));
  const unsigned depth = u16(p + 28), comp = u32(p + 30), colours = u32(p + 46);
  if (sw <= 0 || sh == 0 || sh < -65535 || sh > 65535 || sw > 65535) return false;
  w = sw; h = std::abs(sh);
  return (depth == 1 || depth == 4 || depth == 8 || depth == 16 || depth == 24 || depth == 32) && (comp == 0 || comp == 3) && colours <= 256;
}

// Finds the first frame: its size (not the screen's) decides the allocation, and the LZW size is shifted unchecked.
bool gif_ok(const Bytes& b, int& w, int& h) {
  const size_t n = b.size() - 1;
  if (n < 13) return false;
  size_t p = 13;
  if (b[10] & 0x80) p += 3u << ((b[10] & 7) + 1);
  const bool global = b[10] & 0x80;
  while (p < n) {
    if (b[p] == 0x21) {
      p += 2;
      while (p < n && b[p]) p += b[p] + 1u;
      p++;
    } else if (b[p] == 0x2C) {
      if (p + 10 >= n) return false;
      w = static_cast<int>(u16(&b[p + 5])); h = static_cast<int>(u16(&b[p + 7]));
      const unsigned f = b[p + 9];
      p += 10;
      if (f & 0x80) p += 3u << ((f & 7) + 1);
      return (global || (f & 0x80)) && p < n && b[p] >= 2 && b[p] <= 8;
    } else return false;
  }
  return false;
}

// Fl_RGB_Image(Fl_Pixmap) goes through converter globals shared with the UI thread, so expand it here.
void gif_pixels(const Fl_GIF_Image& g, int max_w, int max_h, Pixels& out) {
  int w = 0, h = 0, n = 0, cpp = 0;
  if (g.count() < 3 || sscanf(g.data()[0], "%d %d %d %d", &w, &h, &n, &cpp) != 4 || n >= 0 || n < -256 || cpp != 1 || w <= 0 || h <= 0) { out.err = "damaged GIF"; return; }
  unsigned char map[256][4] = {};
  const auto* c = reinterpret_cast<const unsigned char*>(g.data()[1]);
  for (int i = 0; i < -n; i++, c += 4) { map[c[0]][0] = c[1]; map[c[0]][1] = c[2]; map[c[0]][2] = c[3]; map[c[0]][3] = i == 0 && c[0] == ' ' ? 0 : 255; }
  std::vector<unsigned char> buf(static_cast<size_t>(w) * h * 4);
  unsigned char* o = buf.data();
  for (int y = 0; y < h; y++) { const auto* r = reinterpret_cast<const unsigned char*>(g.data()[y + 2]); for (int x = 0; x < w; x++, o += 4) memcpy(o, map[r[x]], 4); }
  shrink(buf.data(), w, h, 4, 0, max_w, max_h, out);
}

void from_rgb(Fl_RGB_Image& i, int max_w, int max_h, Pixels& out, const char* what) {
  if (i.fail() || !i.array || i.data_w() <= 0) { out.err = std::string("damaged ") + what; return; }
  shrink(i.array, i.data_w(), i.data_h(), i.d(), i.ld(), max_w, max_h, out);
}

// An entry in the freedesktop thumbnail cache, if it matches the file's mtime. Covers video, PDF, WebP...
std::string cached_thumb(const std::string& path, int64_t mtime, int px) {
  if (path.find("/thumbnails/") != std::string::npos) return {};
  gchar* sum = g_compute_checksum_for_string(G_CHECKSUM_MD5, path_to_uri(path).c_str(), -1);
  const char* x = getenv("XDG_CACHE_HOME");
  const std::string base = (x && *x == '/' ? std::string(x) : home_dir() + "/.cache") + "/thumbnails/", name = std::string("/") + sum + ".png";
  g_free(sum);
  for (const char* dir : {"normal", "large", "x-large", "xx-large"}) {
    if (px > 128 && !strcmp(dir, "normal") && access((base + "large" + name).c_str(), R_OK) == 0) continue;
    const std::string f = base + dir + name;
    const int fd = open(f.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) continue;
    unsigned char buf[4096];
    const ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    static constexpr char key[] = "Thumb::MTime";                  // followed by NUL and the seconds in text
    auto* end = buf + std::max<ssize_t>(0, n);
    auto* at = std::search(buf, end, key, key + sizeof key);
    if (at == end) continue;
    int64_t t = 0;
    for (at += sizeof key; at < end && *at >= '0' && *at <= '9' && t < (int64_t{1} << 50); at++) t = t * 10 + (*at - '0');
    if (t == mtime) return f;
  }
  return {};
}

void decode_bytes(const Bytes& b, int max_w, int max_h, Pixels& out) {
  const unsigned char* p = b.data();
  const size_t n = b.size() - 1;
  int w = 0, h = 0;
  auto size_ok = [&](int ww, int hh) {
    out.orig_w = ww; out.orig_h = hh;
    if (ww > 0 && hh > 0 && static_cast<uint64_t>(ww) * static_cast<uint64_t>(hh) <= kMaxPixels) return true;
    out.err = "image too large to preview";
    return false;
  };
  if (n > 24 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8)) {
    if (b32(p + 16) > 1'000'000 || b32(p + 20) > 1'000'000) { out.err = "image too large to preview"; return; }
    if (!size_ok(static_cast<int>(b32(p + 16)), static_cast<int>(b32(p + 20)))) return;
    Fl_PNG_Image i(nullptr, p, static_cast<int>(n));
    from_rgb(i, max_w, max_h, out, "PNG");
  } else if (n > 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) {
    decode_jpeg(b, max_w, max_h, out);
  } else if (n > 6 && !memcmp(p, "GIF8", 4)) {
    if (!gif_ok(b, w, h)) { out.err = "damaged GIF"; return; }
    if (!size_ok(w, h)) return;
    Fl_GIF_Image i(nullptr, p, n);
    if (i.fail()) out.err = "damaged GIF"; else gif_pixels(i, max_w, max_h, out);
  } else if (n > 2 && p[0] == 'B' && p[1] == 'M') {
    if (!bmp_ok(b, w, h)) { out.err = "unsupported BMP"; return; }
    if (!size_ok(w, h)) return;
    Fl_BMP_Image i(nullptr, p, static_cast<long>(n));
    from_rgb(i, max_w, max_h, out, "BMP");
  } else {
    const std::string_view head(reinterpret_cast<const char*>(p), std::min<size_t>(n, 4096));
    if (head.find("<svg") == std::string_view::npos) { out.err = "unsupported image format"; return; }
    if (n > kMaxSvg) { out.err = "SVG too large to preview"; return; }
    Fl_SVG_Image i(nullptr, p, n);
    w = i.w(); h = i.h();
    if (i.fail() || w <= 0 || h <= 0 || w > 100000 || h > 100000) { out.err = "damaged SVG"; return; }
    out.orig_w = w; out.orig_h = h;
    const double f = std::min(static_cast<double>(max_w) / w, static_cast<double>(max_h) / h);   // vector: may enlarge
    if (w * f < 1 || h * f < 1) { out.err = "unsupported SVG proportions"; return; }
    i.resize(max_w, max_h);
    from_rgb(i, max_w, max_h, out, "SVG");
  }
}
}

bool image_ext(std::string_view name) {
  const std::string_view x = ext_of(name);
  for (const char* k : {"png", "jpg", "jpeg", "gif", "bmp", "svg"}) if (x.size() == strlen(k) && !strncasecmp(x.data(), k, x.size())) return true;
  return false;
}

std::shared_ptr<Pixels> decode_image(const std::string& path, int64_t mtime, int max_w, int max_h) {
  auto out = std::make_shared<Pixels>();
  max_w = std::clamp(max_w, 1, 4096); max_h = std::clamp(max_h, 1, 4096);
  Bytes b;
  std::string src = path;
  const bool direct = image_ext(path);
  if (!direct || std::max(max_w, max_h) <= 256)
    if (auto t = cached_thumb(path, mtime, std::max(max_w, max_h)); !t.empty()) src = t;
  if (src == path && !direct) { out->err = "no preview"; return out; }
  try {
    if (read_file(src, b, kMaxFile, out->err)) decode_bytes(b, max_w, max_h, *out);
    if (!out->rgb && src != path && direct) {                      // unusable cache entry: fall back to the file
      out->err.clear();
      if (read_file(path, b, kMaxFile, out->err)) decode_bytes(b, max_w, max_h, *out);
    } else if (src != path) out->orig_w = out->orig_h = 0;         // those were the thumbnail's
  } catch (const std::bad_alloc&) { out->rgb.reset(); out->err = "not enough memory"; }
  return out;
}

Fl_RGB_Image* to_image(Pixels& p) {
  if (!p.rgb) return nullptr;
  auto* i = new Fl_RGB_Image(p.rgb.release(), p.w, p.h, 3);
  i->alloc_array = 1;
  return i;
}

// ---------------------------------------------------------------- LRU (UI thread)
namespace {
constexpr size_t kCacheBytes = 16u << 20, kCacheItems = 4096;
struct Item { std::string key; std::unique_ptr<Fl_RGB_Image> img; size_t cost; };   // img null: known failure
std::list<Item> g_lru;
std::unordered_map<std::string_view, std::list<Item>::iterator> g_index;            // views into Item::key
std::unordered_map<std::string, std::vector<Fn>> g_pending;
size_t g_bytes;
unsigned g_epoch;                                                                  // bumped when the background changes

std::string key_of(const std::string& path, int64_t mtime, int px) { return std::to_string(g_epoch) + ':' + std::to_string(px) + ':' + std::to_string(mtime) + ':' + path; }
void run_ready(const std::string& key) {
  const auto it = g_pending.find(key);
  if (it == g_pending.end()) return;
  const auto fns = std::move(it->second);
  g_pending.erase(it);
  for (const auto& f : fns) if (f) f();
}
}

// Transparent pictures were blended with the old background, so they are decoded again.
void matte_set(uint32_t rgb) {
  if (g_matte.exchange(rgb) == rgb) return;
  g_index.clear(); g_lru.clear(); g_bytes = 0; ++g_epoch;
}

Fl_RGB_Image* thumb_get(const std::string& path, int64_t mtime, int px) {
  const auto it = g_index.find(std::string_view(key_of(path, mtime, px)));
  if (it == g_index.end()) return nullptr;
  g_lru.splice(g_lru.begin(), g_lru, it->second);
  return it->second->img.get();
}

// `ready` runs once when the decode finished, failed or was dropped from a full queue. Known failures are
// remembered, and asking for one again does nothing, so "draw, request, redraw" cannot loop.
void thumb_request(const std::string& path, int64_t mtime, int px, std::function<void()> ready) {
  const std::string key = key_of(path, mtime, px);
  if (g_index.count(key)) return;
  auto& waiting = g_pending[key];
  waiting.push_back(std::move(ready));
  if (waiting.size() > 1) return;
  image_task([=] {
    auto p = decode_image(path, mtime, px, px);
    post([=] {
      if (!g_index.count(key)) {
        const size_t cost = p->rgb ? static_cast<size_t>(p->w) * static_cast<size_t>(p->h) * 3 : 0;
        g_lru.push_front({key, std::unique_ptr<Fl_RGB_Image>(to_image(*p)), cost + key.size() + 160});
        g_index[g_lru.front().key] = g_lru.begin();
        g_bytes += g_lru.front().cost;
        while (g_lru.size() > 1 && (g_bytes > kCacheBytes || g_lru.size() > kCacheItems)) {
          g_bytes -= g_lru.back().cost;
          g_index.erase(g_lru.back().key);
          g_lru.pop_back();
        }
      }
      run_ready(key);
    });
  }, false, [key] { run_ready(key); });
}
}

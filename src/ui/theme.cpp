#include "fileview_private.h"
#include "theme_private.h"
#include <FL/Fl_Menu_Button.H>
#include <FL/Fl_Tooltip.H>
#include <FL/fl_ask.H>
#include <FL/fl_draw.H>
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <map>
#include <set>
#include <unordered_set>
#include <unistd.h>

namespace tk::ui {
Theme theme;

// ---------- definitions ----------
#define X(f, n) n,
static const char* const kRoleNames[] = {TK_THEME_ROLES(X)};
#undef X
#define X(f, n) &Theme::f,
static constexpr Fl_Color Theme::*const kRoleSlots[] = {TK_THEME_ROLES(X)};
#undef X
static_assert(std::size(kRoleSlots) == kRoles);
int role_index(const std::string& n) { for (int i = 0; i < kRoles; i++) if (n == kRoleNames[i]) return i; return -1; }

static std::string trim(const std::string& s) {
  const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
  return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
static bool parse_rgb(const std::string& v, uint32_t& out) {
  if ((v.size() != 7 && v.size() != 4) || v[0] != '#') return false;
  uint32_t n = 0;
  for (size_t i = 1; i < v.size(); i++) {
    if (!isxdigit(static_cast<unsigned char>(v[i]))) return false;
    const uint32_t d = static_cast<uint32_t>(isdigit(static_cast<unsigned char>(v[i])) ? v[i] - '0' : (v[i] | 32) - 'a' + 10);
    n = v.size() == 4 ? n << 8 | d * 17 : n << 4 | d;
  }
  out = n;
  return true;
}
void theme_parse(const std::string& text, ThemeDef& d, std::string& err) {
  int line_no = 0;
  for (size_t p = 0; p < text.size();) {
    size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
    const std::string line = trim(text.substr(p, e - p)); p = e + 1; line_no++;
    if (line.empty() || line[0] == '#') continue;
    const size_t eq = line.find('=');
    const std::string k = trim(line.substr(0, eq)), v = eq == std::string::npos ? "" : trim(line.substr(eq + 1));
    bool ok = eq != std::string::npos;
    auto flag = [&](bool& b) { if (v == "yes" || v == "no") b = v == "yes"; else ok = false; };
    if (!ok) {}
    else if (k == "name") { if (!v.empty()) d.name = to_utf8_display(v).substr(0, 60); }
    else if (k == "inherit") {}                          // handled by theme_load
    else if (k == "appearance") { if (v == "light" || v == "dark") d.light = v == "light"; else ok = false; }
    else if (k == "radius") { if (!v.empty() && v.size() <= 2 && v.find_first_not_of("0123456789") == std::string::npos) d.radius = std::min(atoi(v.c_str()), 12); else ok = false; }
    else if (k == "caps") flag(d.caps);
    else if (k == "mono") flag(d.mono);
    else if (k == "lines") flag(d.lines);
    else if (k == "font") d.font = v;
    else if (k == "mono_font") d.mono_font = v;
    else if (const int r = role_index(k); r >= 0) ok = parse_rgb(v, d.rgb[static_cast<size_t>(r)]);
    else ok = false;
    if (!ok && err.empty()) err = "line " + std::to_string(line_no) + " not understood: " + to_utf8_display(line).substr(0, 60);
  }
}

static std::string themes_dir() {
  const char* x = getenv("XDG_CONFIG_HOME");
  return (x && *x == '/' ? std::string(x) : home_dir() + "/.config") + "/feather-fm/themes";
}
static bool read_small(const std::string& path, std::string& out, size_t max = 64 * 1024) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return false;
  char buf[4096]; ssize_t n;
  while ((n = read(fd, buf, sizeof buf)) > 0 && out.size() <= max) out.append(buf, static_cast<size_t>(n));
  close(fd);
  return n == 0 && out.size() <= max;
}
static const char* builtin(const std::string& id) { for (auto& [n, t] : builtin_themes()) if (id == n) return t; return nullptr; }
static std::string value_of(const std::string& text, const std::string& key) {
  for (size_t p = 0; p < text.size();) {
    size_t e = text.find('\n', p); if (e == std::string::npos) e = text.size();
    const std::string l = trim(text.substr(p, e - p)); p = e + 1;
    if (const size_t q = l.find('='); q != std::string::npos && trim(l.substr(0, q)) == key) return trim(l.substr(q + 1));
  }
  return "";
}
// User themes are "user:<file stem>" so they can never shadow a built-in one. They inherit from a built-in theme only.
bool theme_load(const std::string& id, ThemeDef& d, std::string& err) {
  d = ThemeDef{};
  if (const char* t = builtin(id)) { theme_parse(t, d, err); d.id = id; return true; }
  const std::string stem = id.rfind("user:", 0) == 0 ? id.substr(5) : "";
  if (stem.empty() || stem.find('/') != std::string::npos || stem[0] == '.') { err = "no theme called " + id; return false; }
  std::string text;
  if (!read_small(themes_dir() + "/" + stem + ".theme", text)) { err = "cannot read " + stem + ".theme"; return false; }
  const std::string base = value_of(text, "inherit");
  const char* t = builtin(base.empty() ? value_of(text, "appearance") == "light" ? "blender-light" : "blender-dark" : base);
  if (!t) { err = "unknown base theme " + base; t = builtin("blender-dark"); }
  std::string ignore;
  theme_parse(t, d, ignore);
  d.name = stem;
  theme_parse(text, d, err);
  d.id = id; d.user = true;
  return true;
}
std::vector<ThemeInfo> theme_list() {
  std::vector<ThemeInfo> out, mine;
  ThemeDef d; std::string err;
  for (auto& [n, t] : builtin_themes()) if (theme_load(n, d, err)) out.push_back({d.id, d.name, d.light, false});
  if (DIR* dir = opendir(themes_dir().c_str())) {
    while (dirent* e = readdir(dir)) {
      const std::string f = e->d_name;
      if (f.size() > 6 && f[0] != '.' && f.compare(f.size() - 6, 6, ".theme") == 0 && mine.size() < 200 && theme_load("user:" + f.substr(0, f.size() - 6), d, err))
        mine.push_back({d.id, d.name, d.light, true});
    }
    closedir(dir);
  }
  std::sort(mine.begin(), mine.end(), [](const ThemeInfo& a, const ThemeInfo& b) { return strcasecmp(a.name.c_str(), b.name.c_str()) < 0; });
  out.insert(out.end(), mine.begin(), mine.end());
  return out;
}
static Fl_Color rgb(uint32_t v) { return fl_rgb_color(static_cast<uchar>(v >> 16), static_cast<uchar>(v >> 8), static_cast<uchar>(v)); }
std::vector<Fl_Color> theme_swatch(const std::string& id) {
  ThemeDef d; std::string err;
  if (!theme_load(id, d, err)) return {};
  std::vector<Fl_Color> c;
  for (const char* r : {"bg", "panel", "text", "accent_bg", "dir", "image"}) c.push_back(rgb(d.rgb[static_cast<size_t>(role_index(r))]));
  return c;
}

// ---------- shapes ----------
void fill_box(int x, int y, int w, int h, Fl_Color c, int r) {
  if (w <= 0 || h <= 0) return;
  fl_color(c);
  r = std::min({r < 0 ? theme.radius : r, w / 2, h / 2});
  if (r < 2) fl_rectf(x, y, w, h); else fl_rounded_rectf(x, y, w, h, r);
}
void line_box(int x, int y, int w, int h, Fl_Color c, int r) {
  if (w <= 0 || h <= 0) return;
  fl_color(c);
  r = std::min({r < 0 ? theme.radius : r, w / 2, h / 2});
  if (r < 2) fl_rect(x, y, w, h); else fl_rounded_rect(x, y, w, h, r);
}
void fill_row(int x, int y, int w, int h, Fl_Color c) { theme.radius ? fill_box(x + 2, y, w - 4, h, c) : fill_box(x, y, w, h, c); }
std::string cap(const std::string& s) {
  if (theme.caps || s.find_first_of("0123456789") != std::string::npos) return s;   // MD5 and SHA-256 keep their capitals
  std::string o = s; bool first = true;
  for (char& c : o) { if (c >= 'A' && c <= 'Z') { if (!first) c = static_cast<char>(c + 32); first = false; } }
  return o;
}

static void box_up(int x, int y, int w, int h, Fl_Color c) { fill_box(x, y, w, h, c); line_box(x, y, w, h, theme.outline); }
static void box_down(int x, int y, int w, int h, Fl_Color c) { fill_box(x, y, w, h, c); line_box(x, y, w, h, theme.accent); }
static void frame(int x, int y, int w, int h, Fl_Color) { line_box(x, y, w, h, theme.outline); }
static void box_field(int x, int y, int w, int h, Fl_Color c) { fill_box(x, y, w, h, c); if (theme.radius) line_box(x, y, w, h, theme.outline); }
static void box_thumb(int x, int y, int w, int h, Fl_Color c) { theme.radius ? fill_box(x + 2, y + 2, w - 4, h - 4, c, std::min(w, h) / 2 - 2) : fill_box(x, y, w, h, c); }
static void box_menu(int x, int y, int w, int h, Fl_Color c) { fill_box(x, y, w, h, c, 0); line_box(x, y, w, h, theme.outline, 0); }   // menu windows are square
static void box_item(int x, int y, int w, int h, Fl_Color c) { fill_row(x, y, w, h, c); }
constexpr int kBox = FL_FREE_BOXTYPE;
Fl_Boxtype field_box() { return static_cast<Fl_Boxtype>(kBox); }
Fl_Boxtype thumb_box() { return static_cast<Fl_Boxtype>(kBox + 1); }
const Fl_Menu_* menu_look() {
  static Fl_Menu_Button* b = [] {
    Fl_Group* g = Fl_Group::current(); Fl_Group::current(nullptr);
    auto* m = new Fl_Menu_Button(0, 0, 0, 0);
    Fl_Group::current(g);
    m->box(static_cast<Fl_Boxtype>(kBox + 2)); m->menu_box(static_cast<Fl_Boxtype>(kBox + 2)); m->down_box(static_cast<Fl_Boxtype>(kBox + 3));
    m->color(theme.menu); m->selection_color(theme.accent_bg);
    return m;
  }();
  b->textfont(theme.font); b->textsize(theme.size);
  return b;
}

// ---------- fonts ----------
// Scrollbars follow the text size; the setting makes them thinner or wider than that.
static const char* const kBars[] = {"thin", "normal", "wide"};
static int g_bars = -1;
int scrollbars() { if (g_bars < 0) { g_bars = 1; for (int i = 0; i < 3; ++i) if (cfg("scrollbars", "normal") == kBars[i]) g_bars = i; } return g_bars; }
int scrollbar_w() { static const int pct[] = {65, 100, 140}; return std::max(5, (theme.size * 11 * pct[scrollbars()] + 600) / 1200); }
static void apply_size() {
  theme.row_h = theme.size + 5;
  Fl::scrollbar_size(scrollbar_w());
  FL_NORMAL_SIZE = theme.size;
  fl_message_font(theme.font, theme.size);
  Fl_Tooltip::font(theme.font);
  Fl_Tooltip::size(theme.size);
}
// Some families name their normal weight: FLTK lists "DejaVu Serif" only as "DejaVu Serif Book".
static const char* const kNormal[] = {"", " Book", " Roman", " Regular", " Medium", " Light"};
static Fonts g_fonts;
static std::string g_auto_ui, g_auto_mono;
static std::string find_face(const std::vector<std::string>& want, const std::string& fallback) {
  static const int count = Fl::set_fonts(nullptr);
  for (const auto& w : want) {
    if (w.empty()) continue;
    for (const char* weight : kNormal) {
      const std::string full = w + weight;
      for (int i = FL_FREE_FONT; i < count; i++) {
        int attr = 0;
        const char* n = Fl::get_font_name(static_cast<Fl_Font>(i), &attr);
        if (n && !attr && !strcasecmp(n, full.c_str())) return Fl::get_font(static_cast<Fl_Font>(i));
      }
    }
  }
  return fallback;
}
static void apply_fonts(const ThemeDef& d) {
  static const std::string sans0 = Fl::get_font(FL_HELVETICA), mono0 = Fl::get_font(FL_COURIER);   // before we replace them
  static std::set<std::string> kept;                     // FLTK keeps the pointers
  static const std::string sans = find_face({"Inter", "Noto Sans", "Open Sans", "Fira Sans", "Ubuntu", "DejaVu Sans", "Cantarell", "Liberation Sans"}, sans0);
  static const std::string mono = find_face({"JetBrains Mono", "IBM Plex Mono", "Iosevka", "Cascadia Mono", "Fira Mono", "DejaVu Sans Mono",
                                             "Noto Sans Mono", "Liberation Mono", "Ubuntu Mono", "Hack", "Source Code Pro", "Monospace"}, mono0);
  // The user's own choice wins over the theme's, which wins over the first installed one.
  auto list = [](const std::string& v) {     // "Tahoma, Verdana": the first one installed
    std::vector<std::string> r;
    for (size_t i = 0; i <= v.size();) { size_t e = v.find(',', i); if (e == std::string::npos) e = v.size(); std::string f = trim(v.substr(i, e - i)); if (!f.empty()) r.push_back(f); i = e + 1; }
    return r;
  };
  g_auto_mono = find_face(list(d.mono_font), mono); g_auto_ui = find_face(list(d.font), sans);
  const std::string m = find_face({g_fonts.mono}, g_auto_mono), u = d.mono ? m : find_face({g_fonts.ui}, g_auto_ui);
  // Every stock label/menu/dialog font becomes the chosen one, so widgets need no per-widget setup.
  for (int f = 0; f < 12; f++) Fl::set_font(static_cast<Fl_Font>(f), kept.insert(f >= FL_COURIER && f < FL_TIMES ? m : u).first->c_str());
  theme.font = FL_HELVETICA; theme.mono_font = FL_COURIER;
}

// ---------- applying and choosing ----------
static ThemeDef g_now;
static bool g_ready;                                      // windows may exist
static void forget_metrics();
static void relayout() {
  fileviews_restyle();
  for (Fl_Window* w = Fl::first_window(); w; w = Fl::next_window(w)) {
    w->resize(w->x(), w->y(), w->w(), w->h());   // lets windows re-lay out for the new row height
    w->redraw();
  }
}
static void apply(const ThemeDef& d) {
  for (int i = 0; i < kRoles; i++) Fl::set_color(theme.*kRoleSlots[i], rgb(d.rgb[static_cast<size_t>(i)]));
  auto part = [&](const char* r, int shift) { return static_cast<uchar>(d.rgb[static_cast<size_t>(role_index(r))] >> shift); };
  auto set = [&](const char* r, auto f) { f(part(r, 16), part(r, 8), part(r, 0)); };
  set("panel", [](uchar r, uchar g, uchar b) { Fl::background(r, g, b); });
  set("field", [](uchar r, uchar g, uchar b) { Fl::background2(r, g, b); });
  set("text", [](uchar r, uchar g, uchar b) { Fl::foreground(r, g, b); });
  set("sel_bg", [](uchar r, uchar g, uchar b) { Fl::set_color(FL_SELECTION_COLOR, r, g, b); });
  set("faint", [](uchar r, uchar g, uchar b) { Fl::set_color(FL_INACTIVE_COLOR, r, g, b); });
  set("menu", [](uchar r, uchar g, uchar b) { Fl::set_color(FL_LIGHT3, r, g, b); });       // FLTK draws menu dividers with these two
  set("outline", [](uchar r, uchar g, uchar b) { Fl::set_color(FL_DARK3, r, g, b); });
  const bool fonts = !g_ready || d.mono != theme.mono || d.font != g_now.font || d.mono_font != g_now.mono_font;
  theme.radius = d.radius; theme.caps = d.caps; theme.mono = d.mono; theme.lines = d.lines; theme.light = d.light;
  if (fonts) { apply_fonts(d); forget_metrics(); }
  g_now = d;
  apply_size();
  matte_set(d.rgb[static_cast<size_t>(role_index("bg"))]);
  if (g_ready) relayout();
}

static std::string cosmic_mode_dir() {
  const char* x = getenv("XDG_CONFIG_HOME");
  return (x && *x == '/' ? std::string(x) : home_dir() + "/.config") + "/cosmic/com.system76.CosmicTheme.Mode/v1";
}
static bool system_light() {                              // COSMIC's own switch; anything else counts as dark
  std::string s;
  return read_small(cosmic_mode_dir() + "/is_dark", s, 64) && trim(s.substr(0, s.find('\n'))) == "false";
}
std::string theme_mode() { const std::string m = cfg("theme_mode", "system"); return m == "dark" || m == "light" ? m : "system"; }
static bool want_light() { const std::string m = theme_mode(); return m == "system" ? system_light() : m == "light"; }
static std::string chosen(bool light) { return cfg(light ? "theme_light" : "theme_dark", light ? "blender-light" : "blender-dark"); }
std::string theme_current() { return g_now.id; }
void theme_restore() {
  const bool light = want_light();
  ThemeDef d; std::string err;
  if (!theme_load(chosen(light), d, err)) { err.clear(); theme_load(light ? "blender-light" : "blender-dark", d, err); }
  apply(d);
}
bool theme_preview(const std::string& id) {
  ThemeDef d; std::string err;
  if (!theme_load(id, d, err)) return false;
  apply(d);
  return true;
}
bool theme_set(const std::string& id, std::string* err) {
  ThemeDef d; std::string e;
  const bool ok = theme_load(id, d, e);
  if (err) *err = e;
  if (!ok) return false;
  cfg_set(d.light ? "theme_light" : "theme_dark", id);
  if (want_light() != d.light) cfg_set("theme_mode", d.light ? "light" : "dark");   // asked for now, so stop following the system
  apply(d);
  return true;
}
void theme_mode_set(const std::string& m) { cfg_set("theme_mode", m); theme_restore(); }
void theme_toggle_light() { theme_mode_set(theme.light ? "dark" : "light"); }

// ---------- choosing fonts ----------
static Fonts fonts_saved() { return {cfg("ui_font", ""), cfg("font", ""), std::clamp(atoi(cfg("font_size", "12").c_str()), 9, 24)}; }
Fonts fonts_current() { Fonts f = g_fonts; f.size = theme.size; return f; }
void fonts_preview(const Fonts& f) {
  g_fonts = f;
  theme.size = std::clamp(f.size, 9, 24);
  apply_fonts(g_now); forget_metrics();
  apply_size();
  relayout();
}
void fonts_set(const Fonts& f) {
  cfg_set("ui_font", f.ui); cfg_set("font", f.mono); cfg_set("font_size", std::to_string(std::clamp(f.size, 9, 24)));
  fonts_preview(f);
}
void fonts_restore() { fonts_preview(fonts_saved()); }
std::string fonts_automatic(bool mono) { return mono ? g_auto_mono : g_auto_ui; }

std::vector<std::string> font_families(bool mono_only) {
  auto lower = [](std::string s) { for (char& c : s) if (c >= 'A' && c <= 'Z') c += 32; return s; };
  std::unordered_set<std::string> usable;                 // what find_face can match
  const int count = Fl::set_fonts(nullptr);
  for (int i = FL_FREE_FONT; i < count; i++) {
    int attr = 0;
    const char* n = Fl::get_font_name(static_cast<Fl_Font>(i), &attr);
    if (n && !attr) usable.insert(lower(n));
  }
  std::map<std::string, std::string> found;               // by lower case, so the order ignores case
  FcPattern* any = FcPatternCreate();
  FcObjectSet* want = FcObjectSetBuild(FC_FAMILY, FC_SPACING, FC_CHARSET, FC_SCALABLE, static_cast<char*>(nullptr));
  FcFontSet* set = any && want ? FcFontList(nullptr, any, want) : nullptr;
  for (int i = 0; set && i < set->nfont; i++) {
    FcPattern* p = set->fonts[i];
    FcChar8* name = nullptr; FcCharSet* chars = nullptr; int spacing = FC_PROPORTIONAL; FcBool scalable = FcFalse;
    if (FcPatternGetString(p, FC_FAMILY, 0, &name) != FcResultMatch) continue;
    if (FcPatternGetBool(p, FC_SCALABLE, 0, &scalable) != FcResultMatch || !scalable) continue;
    if (FcPatternGetCharSet(p, FC_CHARSET, 0, &chars) != FcResultMatch || !FcCharSetHasChar(chars, 'a') || !FcCharSetHasChar(chars, 'Z') || !FcCharSetHasChar(chars, '0')) continue;
    FcPatternGetInteger(p, FC_SPACING, 0, &spacing);
    if (mono_only && spacing != FC_MONO && spacing != FC_DUAL) continue;
    const std::string family = reinterpret_cast<const char*>(name), key = lower(family);
    if (std::any_of(std::begin(kNormal), std::end(kNormal), [&](const char* w) { return usable.count(key + lower(w)) != 0; })) found.emplace(key, family);
  }
  if (set) FcFontSetDestroy(set);
  if (want) FcObjectSetDestroy(want);
  if (any) FcPatternDestroy(any);
  std::vector<std::string> out;
  for (auto& f : found) out.push_back(std::move(f.second));
  return out;
}

void theme_init() {
  Fl::scheme("none");
  for (Fl_Boxtype b : {FL_UP_BOX, FL_THIN_UP_BOX, FL_BORDER_BOX, FL_ENGRAVED_BOX, FL_EMBOSSED_BOX, FL_ROUND_UP_BOX})
    Fl::set_boxtype(b, box_up, 1, 1, 2, 2);
  for (Fl_Boxtype b : {FL_DOWN_BOX, FL_THIN_DOWN_BOX, FL_ROUND_DOWN_BOX}) Fl::set_boxtype(b, box_down, 1, 1, 2, 2);
  for (Fl_Boxtype b : {FL_UP_FRAME, FL_DOWN_FRAME, FL_THIN_UP_FRAME, FL_THIN_DOWN_FRAME, FL_ENGRAVED_FRAME, FL_EMBOSSED_FRAME})
    Fl::set_boxtype(b, frame, 1, 1, 2, 2);
  Fl::set_boxtype(field_box(), box_field, 3, 1, 6, 2);
  Fl::set_boxtype(thumb_box(), box_thumb, 0, 0, 0, 0);
  Fl::set_boxtype(static_cast<Fl_Boxtype>(kBox + 2), box_menu, 1, 1, 2, 2);
  Fl::set_boxtype(static_cast<Fl_Boxtype>(kBox + 3), box_item, 1, 1, 2, 2);

  // Text on a highlight uses the theme's own pair instead of FLTK's guess.
  fl_contrast_function([](Fl_Color fg, Fl_Color bg, int, int) -> Fl_Color { return bg == theme.accent_bg ? theme.accent_fg : bg == theme.sel_bg || bg == FL_SELECTION_COLOR ? theme.sel_fg : fg; });
  fl_contrast_mode(FL_CONTRAST_CUSTOM);

  Fl::visible_focus(1);
  Fl_Tooltip::color(theme.menu);
  Fl_Tooltip::textcolor(theme.menu_fg);
  Fl_Tooltip::margin_width(5);
  Fl_Tooltip::margin_height(3);

  g_fonts = fonts_saved();
  theme.size = g_fonts.size;
  theme_restore();
  g_ready = true;

  // Follow COSMIC's light/dark switch, and edits to the theme file in use.
  static std::unique_ptr<Watch> sys, mine;
  if (!access(cosmic_mode_dir().c_str(), R_OK)) sys = watch_dir(cosmic_mode_dir(), [] { if (theme_mode() == "system" && system_light() != theme.light) theme_restore(); });
  if (!access(themes_dir().c_str(), R_OK)) mine = watch_dir(themes_dir(), [] { if (g_now.user) theme_preview(std::string(g_now.id)); });
}

void scrollbars_set(int i) {
  if (i < 0 || i > 2 || i == scrollbars()) return;
  g_bars = i; cfg_set("scrollbars", kBars[i]);
  apply_size(); relayout();
}
void theme_zoom(int delta) {
  const int s = std::clamp(theme.size + delta, 9, 24);
  if (s == theme.size) return;
  theme.size = g_fonts.size = s;
  apply_size();
  cfg_set("font_size", std::to_string(s));
  relayout();
}

// ---------- text ----------
static int g_cw, g_cw_font = -1, g_cw_size = -1;
static bool g_mono;
static void forget_metrics() { g_cw_font = -1; }

int char_w() {
  if (g_cw_font != theme.font || g_cw_size != theme.size) {
    fl_font(theme.font, theme.size);
    const double m = fl_width("MMMMMMMMMM", 10), i = fl_width("iiiiiiiiii", 10);
    // Proportional fonts: a digit plus a little, since columns mostly hold digits and lower case.
    g_cw = std::max(1, static_cast<int>(m == i ? m / 10 + 0.5 : fl_width("0000000000", 10) / 10 + 0.99));
    g_mono = m == i && m == g_cw * 10.0;         // fractional advances must be measured
    g_cw_font = theme.font; g_cw_size = theme.size;
  }
  return g_cw;
}

static bool plain(std::string_view s) {
  for (unsigned char c : s) if (c < 0x20 || c > 0x7e) return false;
  return true;
}

std::string_view clean_name(std::string_view raw, std::string& buf) {
  if (plain(raw)) return raw;
  buf = to_utf8_display(std::string(raw));
  for (char& c : buf) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = '?';
  // Bidi overrides could make "exe.txt" read as another type; show them as '?'.
  for (size_t i = 0; i + 2 < buf.size(); i++) {
    const auto a = static_cast<unsigned char>(buf[i]), b = static_cast<unsigned char>(buf[i + 1]), c = static_cast<unsigned char>(buf[i + 2]);
    if (a == 0xE2 && ((b == 0x80 && c >= 0xAA && c <= 0xAE) || (b == 0x81 && c >= 0xA6 && c <= 0xA9))) buf.replace(i, 3, "?");
  }
  return buf;
}

static int width_of(std::string_view s, bool ascii) {
  const int cw = char_w();
  return ascii && g_mono ? static_cast<int>(s.size()) * cw : static_cast<int>(fl_width(s.data(), static_cast<int>(s.size())) + 0.999);
}
int text_w(std::string_view s) { char_w(); fl_font(theme.font, theme.size); return width_of(s, plain(s)); }

static size_t fit(std::string_view s, int w, bool ascii, bool from_end) {   // bytes of s that fit in w
  if (w <= 0) return 0;
  if (ascii && g_mono) return std::min<size_t>(s.size(), static_cast<size_t>(w / g_cw));
  auto boundary = [&](size_t n) {            // round n down to a whole number of characters
    if (from_end) { while (n && (static_cast<unsigned char>(s[s.size() - n]) & 0xC0) == 0x80) n--; }
    else while (n && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return n;
  };
  size_t lo = 0, hi = s.size();
  while (lo < hi) {
    const size_t mid = (lo + hi + 1) / 2, b = boundary(mid);
    const std::string_view part = from_end ? s.substr(s.size() - b) : s.substr(0, b);
    if (fl_width(part.data(), static_cast<int>(part.size())) <= w) lo = mid; else hi = mid - 1;
  }
  return boundary(lo);
}

int draw_line(std::string_view s, int x, int base, int w, Align a, bool middle, bool* cut) {
  if (cut) *cut = false;
  if (s.empty() || w <= 0) return 0;
  const int cw = char_w();
  bool ascii = plain(s.substr(0, 4096));
  if (s.size() > 4096) { s = s.substr(0, 4096); while (!s.empty() && (static_cast<unsigned char>(s.back()) & 0x80)) s.remove_suffix(1); }
  int tw = width_of(s, ascii);
  static std::string buf;
  if (tw > w) {
    if (cut) *cut = true;
    if (middle) {
      const size_t tail = fit(s, (w - cw) / 3, ascii, true), head = fit(s, w - cw - width_of(s.substr(s.size() - tail), ascii), ascii, false);
      buf.assign(s.substr(0, head)); buf += '~'; buf += s.substr(s.size() - tail);
    } else { buf.assign(s.substr(0, fit(s, w - cw, ascii, false))); buf += '~'; }
    s = buf;
    tw = std::min(w, width_of(s, ascii));
    a = Align::Left;
  }
  if (a == Align::Right) x += w - tw; else if (a == Align::Center) x += (w - tw) / 2;
  fl_draw(s.data(), static_cast<int>(s.size()), x, base);
  return tw;
}

int baseline_in(int y, int h) { fl_font(theme.font, theme.size); return y + (h - fl_height()) / 2 + fl_height() - fl_descent(); }

// ---------- type colours ----------
std::string_view ext_of(std::string_view name) {
  const size_t p = name.rfind('.');
  return p == std::string_view::npos || p == 0 || p + 1 == name.size() ? std::string_view{} : name.substr(p + 1);
}

Fl_Color type_color(const Entry& e) {
  if (e.kind == Kind::BrokenLink) return theme.bad;
  if (e.kind == Kind::Link) return theme.link;
  if (e.is_dir()) return theme.dir;
  if (e.kind == Kind::Other) return theme.dim;
  static constexpr struct { std::string_view exts; Fl_Color Theme::*role; } groups[] = {
    {" zip gz tgz xz bz2 zst 7z rar tar deb rpm iso img jar cab lz4 txz tbz ", &Theme::archive},
    {" png jpg jpeg gif bmp svg webp avif heic tif tiff ico psd xcf raw cr2 nef ", &Theme::image},
    {" mp4 mkv webm avi mov m4v mpg mpeg wmv mp3 flac wav ogg opus m4a aac ", &Theme::media},
    {" pdf doc docx odt rtf xls xlsx ods ppt pptx odp epub csv tex ", &Theme::doc},
    {" c h cc cpp hpp cxx rs go py js ts tsx jsx java kt rb php lua sh sql html css json toml yaml yml xml cmake ", &Theme::code},
  };
  const std::string_view x = ext_of(e.name);
  if (!x.empty() && x.size() <= 6) {
    char k[10]; size_t n = 0; k[n++] = ' ';
    for (char c : x) k[n++] = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    k[n++] = ' ';
    for (const auto& g : groups) if (g.exts.find(std::string_view(k, n)) != std::string_view::npos) return theme.*g.role;
  }
  return (e.mode & 0111) ? theme.exec : theme.text;
}
}

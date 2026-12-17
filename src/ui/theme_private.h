// Private to theme.cpp, themes_builtin.cpp and the UI checks.
#pragma once
#include "ui.h"
#include <array>
namespace tk::ui {
// Every colour is a slot in FLTK's colour table, so switching theme recolours existing widgets without touching them.
// X(field, name in theme files)
#define TK_THEME_ROLES(X) X(bg, "bg") X(panel, "panel") X(row_alt, "row_alt") X(grid, "grid") X(outline, "outline") X(header_bg, "bar") \
  X(section, "section") X(text, "text") X(dim, "dim") X(faint, "faint") X(heading, "heading") X(accent, "accent") X(accent_bg, "accent_bg") \
  X(accent_fg, "accent_fg") X(sel_bg, "sel_bg") X(sel_fg, "sel_fg") X(cursor, "cursor") X(button, "button") X(button_fg, "button_fg") \
  X(field, "field") X(field_fg, "field_fg") X(menu, "menu") X(menu_fg, "menu_fg") X(scroll, "scroll") X(good, "good") X(bad, "bad") \
  X(dir, "dir") X(link, "link") X(exec, "exec") X(archive, "archive") X(image, "image") X(media, "media") X(doc, "doc") X(code, "code")
constexpr int kRoles = 34;
struct ThemeDef {
  std::string id, name, font, mono_font;
  std::array<uint32_t, kRoles> rgb{};                  // 0xRRGGBB, in TK_THEME_ROLES order
  int radius = 0; bool light = false, caps = false, mono = false, lines = false, user = false;
};
const std::vector<std::pair<const char*, const char*>>& builtin_themes();
// Applies `text` on top of d. Unknown keys and bad values are skipped and described in err.
void theme_parse(const std::string& text, ThemeDef& d, std::string& err);
bool theme_load(const std::string& id, ThemeDef& d, std::string& err);
int role_index(const std::string& name);               // -1 if unknown
void matte_set(uint32_t rgb);                          // backdrop for transparent pictures (thumbs.cpp)
}

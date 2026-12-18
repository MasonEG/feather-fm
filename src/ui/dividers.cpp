// Dividers: the groups in the sidebar. Places, Devices and Network are always there; Bookmarks and any
// the user makes can be renamed, reordered and deleted. Places and the user's dividers hold folders.
#include "dialogs_private.h"
#include "widgets.h"
#include <algorithm>
#include <cstring>

namespace tk::ui {
namespace {
std::string one_line(std::string s) { for (char& c : s) if (c == '\n' || c == '\r') c = ' '; return s; }
std::string enc(const std::string& s) {     // one word in the settings file: %XX for anything unusual
  static const char* hex = "0123456789ABCDEF"; std::string o;
  for (unsigned char c : s) {
    if (isalnum(c) || strchr("/._-~:+@,=", c) || c >= 0x80) o += (char)c;
    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
  }
  return o;
}
std::string dec(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() + 0 && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) { o += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16); i += 2; }
    else o += s[i];
  }
  return o;
}
std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> v; size_t i = 0;
  while (i < s.size()) { size_t e = s.find(' ', i); if (e == std::string::npos) e = s.size(); if (e > i) v.push_back(s.substr(i, e - i)); i = e + 1; }
  return v;
}
DivKind kind_of(const std::string& id) { return id == "places" ? DivKind::Places : id == "devices" ? DivKind::Devices : id == "network" ? DivKind::Network : DivKind::Folders; }
const char* default_name(const std::string& id) { return id == "places" ? "Places" : id == "bookmarks" ? "Bookmarks" : id == "devices" ? "Devices" : id == "network" ? "Network" : "Folders"; }
std::vector<std::string> default_places() {
  std::vector<std::string> v{home_dir(), "recent:"};
  for (auto& p : places()) if (p.kind == PlaceKind::Xdg) v.push_back(p.path);
  v.push_back("trash:");
  return v;
}
std::function<void()>& on_change() { static std::function<void()> f; return f; }
}

bool Divider::fixed() const { return kind != DivKind::Folders; }
bool Divider::holds() const { return kind == DivKind::Places || kind == DivKind::Folders; }

std::vector<Divider> dividers() {
  std::vector<std::string> ids = split(cfg("dividers", "places bookmarks devices network"));
  for (const char* must : {"places", "devices", "network"}) if (std::find(ids.begin(), ids.end(), must) == ids.end()) ids.push_back(must);
  std::vector<Divider> out;
  for (auto& id : ids) {
    if (std::any_of(out.begin(), out.end(), [&](const Divider& d) { return d.id == id; })) continue;
    Divider d; d.id = id; d.kind = kind_of(id);
    d.name = d.fixed() && d.kind != DivKind::Places ? default_name(id) : cfg("divider." + id + ".name", "");
    if (d.name.empty()) d.name = default_name(id);
    if (d.holds()) {
      const std::string s = cfg("divider." + id + ".items", "");   // "-": emptied on purpose; nothing yet: the defaults
      if (s.empty() && d.kind == DivKind::Places) d.items = default_places();
      else if (s != "-") for (auto& w : split(s)) d.items.push_back(dec(w));
    }
    out.push_back(std::move(d));
  }
  return out;
}

void dividers_store(const std::vector<Divider>& v) {
  std::string ids;
  for (auto& d : v) {
    ids += (ids.empty() ? "" : " ") + d.id;
    if (d.kind != DivKind::Devices && d.kind != DivKind::Network) cfg_set("divider." + d.id + ".name", d.name == default_name(d.id) ? "" : one_line(d.name));
    if (d.holds()) { std::string s; for (auto& i : d.items) s += (s.empty() ? "" : " ") + enc(i); cfg_set("divider." + d.id + ".items", s.empty() ? "-" : s); }
  }
  cfg_set("dividers", ids);
  if (on_change()) on_change()();
}
void dividers_on_change(std::function<void()> f) { on_change() = std::move(f); }

std::string divider_new(const std::string& name) {
  auto v = dividers(); int n = 1; std::string id;
  do id = "d" + std::to_string(n++); while (std::any_of(v.begin(), v.end(), [&](const Divider& d) { return d.id == id; }) || !cfg("divider." + id + ".items", "").empty());
  Divider d; d.id = id; d.kind = DivKind::Folders; d.name = name;
  auto at = std::find_if(v.begin(), v.end(), [](const Divider& x) { return x.kind == DivKind::Devices; });   // before the automatic ones
  v.insert(at, d); dividers_store(v);
  return id;
}

std::string divider_add(const std::string& id, const std::string& path) {
  auto v = dividers();
  for (auto& d : v) if (d.id == id) {
    if (!d.holds()) return "";
    if (std::find(d.items.begin(), d.items.end(), path) != d.items.end()) return basename_of(path) + " is already in " + d.name;
    d.items.push_back(path); dividers_store(v);
    return "Added " + (path == "/" ? std::string("/") : basename_of(path)) + " to " + d.name;
  }
  return "";
}
void divider_remove(const std::string& id, const std::string& path) {
  auto v = dividers();
  for (auto& d : v) if (d.id == id) { auto it = std::find(d.items.begin(), d.items.end(), path); if (it != d.items.end()) { d.items.erase(it); dividers_store(v); } return; }
}

// ---------- Edit dividers ----------
void dlg_dividers() {
  static Dialog* open = nullptr;
  if (open) { open->show(); return; }
  Metrics m = metrics();
  auto* d = open = new Dialog(64 * m.ch, 16 * theme.row_h + 4 + 5 * m.row + 8 + 5 * m.gap + 2 * m.pad, "Edit dividers");
  struct State { std::vector<Divider> v; int div = 0; Btn *del = nullptr, *ren = nullptr, *add = nullptr, *rm = nullptr, *up = nullptr, *down = nullptr; };
  auto st = std::make_shared<State>(); st->v = dividers();
  const int W = d->w() - 2 * m.pad; int y = m.pad;
  new Label(m.pad, y, W, m.row, "Places, Devices and Network are always there; the rest are yours.", theme.dim); y += m.row;
  auto* dl = new ListBox(m.pad, y, W, 7 * theme.row_h + 2); y += dl->h() + m.gap;
  Buttons b1{d->w() - m.pad, y}; y += m.row + 2 + 2 * m.gap;
  auto* il_label = new Label(m.pad, y, W, m.row, "", theme.heading); y += m.row;
  auto* il = new ListBox(m.pad, y, W, 9 * theme.row_h + 2); y += il->h() + m.gap;
  Buttons b2{d->w() - m.pad, y};
  auto* msg = new Label(m.pad, d->h() - m.pad - m.row - 2, W - 12 * m.ch, m.row + 2, "", theme.dim);
  dl->draw_row = [st](int r, int x, int y, int w, int h, bool s) {
    const Divider& v = st->v[(size_t)r]; const int c = metrics().ch;
    draw_str(v.name, x, y, w - 22 * c, h, s ? theme.sel_fg : theme.heading);
    std::string note = v.kind == DivKind::Places ? count_of(v.items.size(), "item") + ", always there" : v.fixed() ? "filled in automatically" : count_of(v.items.size(), "folder");
    draw_str(note, x + w - 22 * c, y, 22 * c - c / 2, h, s ? theme.sel_fg : theme.dim, Al::Right);
  };
  il->draw_row = [st](int r, int x, int y, int w, int h, bool s) {
    const std::string& p = st->v[(size_t)st->div].items[(size_t)r];
    const bool special = p == "recent:" || p == "trash:";
    const std::string n = p == "recent:" ? "Recent" : p == "trash:" ? "Trash" : p == home_dir() ? "Home" : p == "/" ? "/" : basename_of(p);
    const int nw = std::min(w / 2, 16 * metrics().ch);
    draw_str(n, x, y, nw, h, s ? theme.sel_fg : theme.heading);
    if (!special) draw_str(p, x + nw, y, w - nw, h, s ? theme.sel_fg : theme.dim);
  };
  auto items_shown = [st, il, il_label] {
    const Divider& v = st->v[(size_t)st->div];
    il_label->set(v.holds() ? "In " + v.name : v.name + " shows drives and servers by itself");
    il->set_count(v.holds() ? (int)v.items.size() : 0); il->select(il->count() ? 0 : -1, false); il->redraw();
    auto on = [](Btn* b, bool yes) { if (!b) return; yes ? b->activate() : b->deactivate(); b->redraw(); };
    on(st->del, !v.fixed()); on(st->ren, v.kind == DivKind::Places || v.kind == DivKind::Folders);
    for (Btn* b : {st->add, st->rm, st->up, st->down}) on(b, v.holds());
  };
  auto save = [st, dl, items_shown](int sel_div, int sel_item = -1) {
    dividers_store(st->v); st->v = dividers();
    st->div = std::clamp(sel_div, 0, (int)st->v.size() - 1);
    dl->set_count((int)st->v.size()); dl->select(st->div, false); dl->redraw();
    items_shown();
    (void)sel_item;
  };
  dl->on_select = [st, items_shown](int r) { if (r >= 0) { st->div = r; items_shown(); } };
  auto cur = [st]() -> Divider& { return st->v[(size_t)st->div]; };
  auto move_div = [=](int dir) {
    int i = st->div, j = i + dir; if (j < 0 || j >= (int)st->v.size()) return;
    std::swap(st->v[(size_t)i], st->v[(size_t)j]); save(j);
  };
  b1.add("Down", [=] { move_div(1); });
  b1.add("Up", [=] { move_div(-1); });
  st->del = b1.add("Delete", [=] {
    Divider& v = cur();
    if (v.fixed()) { msg->set(v.name + " cannot be deleted.", theme.bad); return; }
    if (!v.items.empty() && !dlg_confirm("Delete divider", "Delete the divider \"" + v.name + "\" and its list of " + count_of(v.items.size(), "folder") + "?\nThe folders themselves are not touched.", "Delete", true)) return;
    if (!*d->alive) return;
    cfg_set("divider." + v.id + ".items", ""); cfg_set("divider." + v.id + ".name", "");
    const int i = st->div; st->v.erase(st->v.begin() + i); save(i); msg->set("Deleted.", theme.dim);
  }, true);
  st->ren = b1.add("Rename", [=] {
    Divider& v = cur();
    if (v.kind == DivKind::Devices || v.kind == DivKind::Network) { msg->set(v.name + " keeps its name.", theme.bad); return; }
    std::string n = v.name;
    if (!dlg_text("Rename divider", "Name:", n) || !*d->alive) return;
    n = one_line(n);
    while (!n.empty() && n.back() == ' ') n.pop_back();
    while (!n.empty() && n[0] == ' ') n.erase(0, 1);
    if (n.empty()) return;
    st->v[(size_t)st->div].name = n; save(st->div);
  });
  b1.add("New...", [=] {
    std::string n = "New divider";
    if (!dlg_text("New divider", "Name:", n) || !*d->alive) return;
    n = one_line(n); if (n.find_first_not_of(' ') == std::string::npos) return;
    const std::string id = divider_new(n); st->v = dividers();
    int at = 0; for (int k = 0; k < (int)st->v.size(); ++k) if (st->v[(size_t)k].id == id) at = k;
    save(at); msg->set("Add folders with right-click > Add to.", theme.dim);
  });
  auto move_item = [=](int dir) {
    Divider& v = cur(); int i = il->selected(), j = i + dir;
    if (!v.holds() || i < 0 || j < 0 || j >= (int)v.items.size()) return;
    std::swap(v.items[(size_t)i], v.items[(size_t)j]); save(st->div); il->select(j, false);
  };
  st->down = b2.add("Down", [=] { move_item(1); });
  st->up = b2.add("Up", [=] { move_item(-1); });
  st->rm = b2.add("Remove", [=] {
    Divider& v = cur(); int i = il->selected();
    if (!v.holds() || i < 0 || i >= (int)v.items.size()) return;
    v.items.erase(v.items.begin() + i); save(st->div); il->select(std::min(i, il->count() - 1), false); msg->set("Removed from the sidebar; the folder is untouched.", theme.dim);
  });
  st->add = b2.add("Add...", [=] {
    Divider& v = cur(); if (!v.holds()) { msg->set(v.name + " fills itself in.", theme.bad); return; }
    MainWindow* w = mw_active(); std::string p = w && w->view().source() == FileView::Source::Folder ? w->view().path() : home_dir();
    if (!dlg_text("Add to " + v.name, "Folder:", p) || !*d->alive) return;
    p = expand_path(p, home_dir()); while (p.size() > 1 && p.back() == '/') p.pop_back();
    if (p.empty()) return;
    auto& items = st->v[(size_t)st->div].items;
    if (std::find(items.begin(), items.end(), p) == items.end()) items.push_back(p);
    save(st->div); il->select(il->count() - 1, false);
  });
  Buttons b3{d->w() - m.pad, d->h() - m.pad - m.row - 2};
  d->def = b3.add("Close", [d] { d->dismiss(); });
  d->on_dismiss = [] { open = nullptr; };
  dl->set_count((int)st->v.size()); dl->select(0); items_shown(); dl->take_focus();
  d->present();
}
}  // namespace tk::ui

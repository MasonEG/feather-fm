// Content types, applications and launching.
#include "internal_read.h"
#include <algorithm>
#include <cstring>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <map>
#include <set>
#include <unistd.h>

namespace tk {
namespace {
std::string take(char* s) {
  std::string r = s ? s : "";
  g_free(s);
  return r;
}
std::string take(GError* e) {
  std::string s = e ? e->message : "Unknown error";
  if (e) g_error_free(e);
  return s;
}
struct Unref { void operator()(gpointer p) const { g_object_unref(p); } };
using AppPtr = std::unique_ptr<GAppInfo, Unref>;

std::string content_type(const std::string& path, std::string& err) {
  std::unique_ptr<GFile, Unref> f(g_file_new_for_path(path.c_str()));
  GError* e = nullptr;
  GFileInfo* i = g_file_query_info(f.get(), G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE, G_FILE_QUERY_INFO_NONE, nullptr, &e);
  if (!i) return err = take(e), "";
  const char* t = g_file_info_get_content_type(i);
  std::string s = t ? t : "application/octet-stream";
  g_object_unref(i);
  return s;
}

std::string app_id(GAppInfo* a) { const char* s = g_app_info_get_id(a); return s ? s : ""; }

// True if the app would execute the file it is given (python3 %f, java -jar, wine ...), as opposed to an
// app that merely happens to be written in such a language (python3 /usr/bin/editor %f).
bool is_runner(GAppInfo* a) {
  const char* cmd = g_app_info_get_commandline(a);
  char** argv = nullptr;
  int n = 0;
  if (!cmd || !g_shell_parse_argv(cmd, &n, &argv, nullptr)) return false;
  int i = 0;
  auto base = [&](int k) { return std::string(basename(argv[k])); };
  if (base(0) == "env")
    for (i = 1; i < n && (argv[i][0] == '-' || strchr(argv[i], '=')); i++) {}
  bool yes = false;
  if (i < n) {
    std::string b = base(i);
    auto starts = [&](std::initializer_list<const char*> l) {
      return std::any_of(l.begin(), l.end(), [&](const char* s) { return b.rfind(s, 0) == 0; });
    };
    static const std::set<std::string> shells = {"sh", "bash", "dash", "zsh", "ksh", "fish", "node", "nodejs", "java", "mono", "gjs"};
    if (starts({"wine", "cautious-launcher", "jexec", "AppImageLauncher", "run-detectors", "proton"})) yes = true;
    else if (shells.count(b) || starts({"python", "perl", "ruby", "php", "lua"})) {
      yes = true;
      for (int k = i + 1; k < n && yes; k++) {
        if (argv[k][0] == '%') break;
        if (!strcmp(argv[k], "-m") || !strcmp(argv[k], "-c") || !strcmp(argv[k], "-cp") || argv[k][0] != '-') yes = false;
      }
    }
  }
  g_strfreev(argv);
  return yes;
}

// The app a plain double click uses. Never one that would run the file itself.
AppPtr safe_default(const std::string& type, std::string& err) {
  auto is = [&](const char* t) { return g_content_type_is_a(type.c_str(), t); };
  auto def = [](const char* t) { return AppPtr(g_app_info_get_default_for_type(t, FALSE)); };
  bool text = is("text/plain"), desktop = is("application/x-desktop");
  bool program = !text && !desktop &&
                 (is("application/x-executable") || is("application/x-pie-executable") || is("application/x-sharedlib") ||
                  is("application/x-ms-dos-executable") || is("application/x-msdownload") || is("application/x-msi") ||
                  is("application/vnd.microsoft.portable-executable") || type.find("appimage") != type.npos);
  if (program) return err = "This is a program. It was not run; choose an application to open it with", nullptr;
  if (!desktop) {
    AppPtr a = def(type.c_str());
    if (a && !is_runner(a.get())) return a;
    if (a && !text) return err = "The default application would run this file; choose an application to open it with", nullptr;
  }
  if (text || desktop) {
    AppPtr a = def("text/plain");
    if (a && !is_runner(a.get())) return a;
  }
  err = "No application is set up for " + type;
  return nullptr;
}

AppPtr find_app(const std::string& id) { return AppPtr(reinterpret_cast<GAppInfo*>(g_desktop_app_info_new(id.c_str()))); }

void detach(gpointer) { setsid(); }  // in the child, before exec

std::string launch(GAppInfo* a, const std::vector<std::string>& paths) {
  GList* uris = nullptr;
  for (auto it = paths.rbegin(); it != paths.rend(); ++it) uris = g_list_prepend(uris, g_strdup(path_to_uri(*it).c_str()));
  GError* e = nullptr;
  // GLib builds an argv from the Exec key; no shell. The process is re-parented and has its own session.
  auto flags = GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL);
  bool ok = G_IS_DESKTOP_APP_INFO(a)
                ? g_desktop_app_info_launch_uris_as_manager(G_DESKTOP_APP_INFO(a), uris, nullptr, flags, detach, nullptr, nullptr, nullptr, &e)
                : g_app_info_launch_uris(a, uris, nullptr, &e);
  g_list_free_full(uris, g_free);
  return ok ? "" : std::string(g_app_info_get_name(a)) + ": " + take(e);
}

void quiet_bus() {  // GLib would otherwise exit the process when the session bus goes away
  static const bool once = [] {
    if (GDBusConnection* b = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr)) {
      g_dbus_connection_set_exit_on_close(b, FALSE);
      g_object_unref(b);
    }
    return true;
  }();
  (void)once;
}
}  // namespace

void mime_of(const std::string& path, std::function<void(std::string, std::string)> done) {
  rd::Cb<std::string, std::string> cb(std::move(done));
  rd::submit(rd::Lane::Quick, path, [path, cb] {
    std::string err, t = content_type(path, err);
    cb.once(nullptr, t, t.empty() ? "" : take(g_content_type_get_description(t.c_str())));
  });
}

void apps_for(const std::string& path, std::function<void(std::vector<App>)> done) {
  rd::Cb<std::vector<App>> cb(std::move(done));
  rd::submit(rd::Lane::Quick, path, [path, cb] {
    std::vector<App> out;
    std::set<std::string> seen;
    auto add = [&](GAppInfo* a, bool def) {
      std::string id = app_id(a);
      if (!id.empty() && seen.insert(id).second) out.push_back({id, g_app_info_get_display_name(a), def});
    };
    auto add_all = [&](GList* l, bool visible_only) {
      for (GList* i = l; i; i = i->next)
        if (!visible_only || g_app_info_should_show(G_APP_INFO(i->data))) add(G_APP_INFO(i->data), false);
      g_list_free_full(l, g_object_unref);
    };
    std::string err, t = content_type(path, err);
    if (!t.empty()) {
      AppPtr d(g_app_info_get_default_for_type(t.c_str(), FALSE));
      if (d) add(d.get(), true);
      add_all(g_app_info_get_recommended_for_type(t.c_str()), false);
    }
    size_t rest = out.size();
    add_all(g_app_info_get_all(), true);
    std::sort(out.begin() + long(rest), out.end(), [](const App& a, const App& b) {
      std::string x = rd::fold(a.name), y = rd::fold(b.name);
      return x != y ? x < y : a.id < b.id;
    });
    cb.once(nullptr, std::move(out));
  });
}

void open_files(const std::vector<std::string>& paths, const std::string& id, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  if (paths.empty()) return cb.once(nullptr, "");
  rd::submit(rd::Lane::Quick, paths[0], [paths, id, cb] {
    quiet_bus();
    std::string errs;
    auto fail = [&](const std::string& e) { if (!e.empty()) errs += (errs.empty() ? "" : "; ") + e; };
    if (!id.empty()) {
      AppPtr a = find_app(id);
      fail(a ? launch(a.get(), paths) : "Application not found: " + id);
      return cb.once(nullptr, errs);
    }
    // One launch per application, so five images open in one viewer.
    std::vector<std::pair<AppPtr, std::vector<std::string>>> groups;
    for (auto& p : paths) {
      std::string err, t = content_type(p, err);
      AppPtr a = t.empty() ? nullptr : safe_default(t, err);
      if (!a) {
        fail(to_utf8_display(basename_of(p)) + ": " + err);
        continue;
      }
      auto g = std::find_if(groups.begin(), groups.end(), [&](auto& x) { return g_app_info_equal(x.first.get(), a.get()); });
      if (g == groups.end()) groups.emplace_back(std::move(a), std::vector{p});
      else g->second.push_back(p);
    }
    for (auto& [a, v] : groups) fail(launch(a.get(), v));
    cb.once(nullptr, errs);
  });
}

void set_default_app(const std::string& path, const std::string& id, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  rd::submit(rd::Lane::Quick, path, [path, id, cb] {
    std::string err, t = content_type(path, err);
    if (t.empty()) return cb.once(nullptr, err);
    AppPtr a = find_app(id);
    if (!a) return cb.once(nullptr, "Application not found: " + id);
    GError* e = nullptr;
    cb.once(nullptr, g_app_info_set_as_default_for_type(a.get(), t.c_str(), &e) ? "" : take(e));
  });
}

void open_terminal(const std::string& dir, Done done) {
  rd::Cb<std::string> cb(std::move(done));
  rd::submit(rd::Lane::Quick, dir, [dir, cb] {
    std::vector<std::string> tries;
    if (const char* t = getenv("TERMINAL"); t && *t) tries.push_back(t);
    for (auto t : {"cosmic-term", "x-terminal-emulator", "xdg-terminal-exec"}) tries.push_back(t);
    std::string err = "No terminal emulator found";
    for (auto& t : tries) {
      char** argv = nullptr;
      if (!g_shell_parse_argv(t.c_str(), nullptr, &argv, nullptr)) continue;  // splits only; nothing is expanded
      std::string prog = take(g_find_program_in_path(argv[0]));
      bool ok = false;
      if (!prog.empty()) {
        GError* e = nullptr;
        auto flags = GSpawnFlags(G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL);
        ok = g_spawn_async(dir.c_str(), argv, nullptr, flags, detach, nullptr, nullptr, &e);
        if (!ok) err = take(e);
      }
      g_strfreev(argv);
      if (ok) return cb.once(nullptr, "");
    }
    cb.once(nullptr, err);
  });
}
}  // namespace tk

// Runs only inside a mkdtemp directory with HOME and the XDG variables pointing there.
#include "../src/core/internal_read.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
using namespace tk;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static int failures = 0;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } } while (0)

static std::mutex qm;
static std::condition_variable qcv;
static std::deque<Fn> queue;
static const std::thread::id ui = std::this_thread::get_id();

template <class P> static bool pump(P until, int ms = 10000) {  // stands in for the UI loop
  auto end = Clock::now() + std::chrono::milliseconds(ms);
  while (!until()) {
    std::unique_lock l(qm);
    if (!qcv.wait_until(l, end, [] { return !queue.empty(); })) return until();
    Fn f = std::move(queue.front());
    queue.pop_front();
    l.unlock();
    f();
  }
  return true;
}
[[maybe_unused]] static void idle(int ms) { pump([] { return false; }, ms); }
static void put(const std::string& p, const std::string& s = "") { std::ofstream(p, std::ios::binary) << s; }
[[maybe_unused]] static std::string get(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}
static std::string setup() {
  char t[] = "/tmp/feather-fm-test-XXXXXX";
  if (!mkdtemp(t)) std::exit(2);
  std::string d = t;
  for (auto s : {"/home", "/config", "/data", "/sys", "/w"}) fs::create_directory(d + s);
  setenv("HOME", (d + "/home").c_str(), 1);
  setenv("XDG_CONFIG_HOME", (d + "/config").c_str(), 1);
  setenv("XDG_DATA_HOME", (d + "/data").c_str(), 1);
  setenv("XDG_CACHE_HOME", (d + "/home/.cache").c_str(), 1);
  setenv("XDG_DATA_DIRS", (d + "/sys").c_str(), 1);
  setenv("XDG_CONFIG_DIRS", (d + "/sys").c_str(), 1);
  setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent", 1);
  setenv("GIO_USE_VFS", "local", 1);
  setenv("GIO_USE_VOLUME_MONITOR", "unix", 1);
  set_poster([](Fn f) {
    { std::lock_guard l(qm); queue.push_back(std::move(f)); }
    qcv.notify_one();
  });
  return d;
}
static int finish(const std::string& d) {
  read_shutdown();
  queue.clear();
  fs::remove_all(d);
  std::puts(failures ? "FAILED" : "ok");
  return failures != 0;
}

static std::string app(const std::string& d, const std::string& name, const std::string& exec, const std::string& mime) {
  put(d + "/data/applications/" + name + ".desktop",
      "[Desktop Entry]\nType=Application\nName=" + name + "\nExec=" + exec + "\nMimeType=" + mime + "\n");
  return name + ".desktop";
}
static std::string open_wait(const std::vector<std::string>& p, const std::string& id = "") {
  std::string e = "?";
  bool done = false;
  open_files(p, id, [&](std::string x) { e = x; done = true; });
  CHECK(pump([&] { return done; }));
  return e;
}
static std::string wait_file(const std::string& p) {
  for (int i = 0; i < 300 && !fs::exists(p); i++) usleep(10000);
  usleep(50000);
  return get(p);
}

int main() {
  std::string d = setup(), home = d + "/home", bm = d + "/config/gtk-3.0/bookmarks";
  std::error_code ec;
  fs::create_directories(d + "/data/applications");
  fs::create_directory_symlink("/usr/share/mime", d + "/sys/mime", ec);

  // ---- places before and after start
  CHECK(places().size() == 3 && places()[0].path == home);
  fs::create_directory(home + "/Docs X");
  put(d + "/config/user-dirs.dirs", "# c\nXDG_DOCUMENTS_DIR=\"$HOME/Docs X\"\nXDG_MUSIC_DIR=\"$HOME/gone\"\nXDG_VIDEOS_DIR=\"$HOME/\"\n");
  int changed = 0;
  places_start([&] { CHECK(std::this_thread::get_id() == ui); changed++; });
  CHECK(pump([&] { return changed > 0; }));
  auto has = [](PlaceKind k, const std::string& path, const std::string& label = "") {
    for (auto& p : places()) if (p.kind == k && p.path == path && (label.empty() || p.label == label)) return true;
    return false;
  };
  CHECK(has(PlaceKind::Xdg, home + "/Docs X", "Docs X") && !has(PlaceKind::Xdg, home + "/gone") && !has(PlaceKind::Xdg, home));
  CHECK(has(PlaceKind::Trash, "trash:") && has(PlaceKind::Root, "/"));

  // ---- bookmarks
  add_bookmark(home + "/new dir");
  CHECK(pump([&] { return has(PlaceKind::Bookmark, home + "/new dir"); }, 3000));
  const std::string original = "file:///srv/a%20b My Label\nsftp://host/x Remote box\n\nfile:///keep";
  put(d + "/config/real-bookmarks", original);
  chmod((d + "/config/real-bookmarks").c_str(), 0600);
  fs::remove(bm);
  fs::create_symlink("../real-bookmarks", bm);  // also exercises the external change watch
  CHECK(pump([&] { return has(PlaceKind::Bookmark, "/srv/a b", "My Label"); }, 3000));
  CHECK(has(PlaceKind::Bookmark, "sftp://host/x", "Remote box"));
  for (auto& p : places()) if (p.path == "sftp://host/x") CHECK(!p.mounted);
  add_bookmark("/srv/a b/");  // already there: file untouched
  add_bookmark(home + "/\xff");
  CHECK(pump([&] { return has(PlaceKind::Bookmark, home + "/\xff"); }, 3000));
  CHECK(get(bm) == original + "\n" + path_to_uri(home + "/\xff") + "\n");
  CHECK(fs::is_symlink(bm));
  struct stat s;
  CHECK(stat(bm.c_str(), &s) == 0 && (s.st_mode & 0777) == 0600);
  remove_bookmark(home + "/\xff");
  remove_bookmark("/srv/a b");
  CHECK(pump([&] { return !has(PlaceKind::Bookmark, "/srv/a b"); }, 3000));
  CHECK(get(bm) == "sftp://host/x Remote box\n\nfile:///keep\n");
  for (auto& f : fs::directory_iterator(d + "/config")) CHECK(f.path().string().find("bookmarks.") == std::string::npos);

  // ---- volumes: only failures, nothing real is touched
  std::string e1, e2, e3, e4, p4;
  int n = 0;
  mount_place("v:/nope", [&](std::string, std::string e) { e1 = e; n++; });
  unmount_place("v:/nope", true, [&](std::string e) { e2 = e; n++; });
  mount_uri("not a uri", nullptr, [&](std::string, std::string e) { e3 = e; n++; });
  mount_uri("file://" + home, nullptr, [&](std::string p, std::string e) { p4 = p; e4 = e; n++; });
  CHECK(pump([&] { return n == 4; }));
  CHECK(!e1.empty() && !e2.empty() && !e3.empty() && e4.empty() && p4 == home);

  Space sp;
  bool done = false;
  disk_space(d, [&](Space x) { sp = x; done = true; });
  CHECK(pump([&] { return done; }) && sp.total > 0 && sp.free <= sp.total);

  // ---- recent
  put(home + "/old.txt");
  put(home + "/new \xc3\xa9.txt");
  auto item = [&](const std::string& p, const char* t) {
    return "<bookmark href=\"" + path_to_uri(p) + "\" added=\"" + t + "\" modified=\"" + t + "\" visited=\"" + t + "\"/>";
  };
  put(d + "/data/recently-used.xbel", "<?xml version=\"1.0\"?><xbel version=\"1.0\">" + item(home + "/old.txt", "2020-01-01T00:00:00Z") +
      item(home + "/gone.txt", "2024-01-01T00:00:00Z") + item(home + "/new \xc3\xa9.txt", "2023-01-01T00:00:00Z") + "</xbel>");
  std::vector<std::string> rec;
  for (int i = 0; i < 20 && rec.empty(); i++) rec = recent_files(10);
  CHECK((rec == std::vector<std::string>{home + "/new \xc3\xa9.txt", home + "/old.txt"}));
  CHECK(recent_files(1).size() == 1);

  // ---- opening: every application here is a script made by this test
  std::string out = d + "/out";
  put(d + "/viewer", "#!/bin/sh\n{ for a in \"$@\"; do echo \"$a\"; done; cut -d' ' -f6 /proc/$$/stat; echo $$; } > " + out + ".tmp\nmv " + out + ".tmp " + out + "\n");
  chmod((d + "/viewer").c_str(), 0755);
  fs::create_directory(d + "/bin");
  put(d + "/bin/python3", "#!/bin/sh\ntouch " + d + "/EXECUTED\n");  // stands in for an interpreter
  chmod((d + "/bin/python3").c_str(), 0755);
  auto viewer = app(d, "viewer", d + "/viewer %F", "text/plain;");
  app(d, "other", d + "/viewer --other %F", "image/png;");
  app(d, "pyrun", d + "/bin/python3 %f", "text/x-python;application/x-java-archive;");
  put(d + "/data/applications/mimeapps.list", "[Default Applications]\ntext/plain=viewer.desktop\ntext/x-python=pyrun.desktop\napplication/x-java-archive=pyrun.desktop\n");
  std::string evil = home + "/a;touch $(echo PWNED) `id`.txt", sec = home + "/b.txt";
  put(evil, "hello");
  put(sec, "hello");
  std::string mime, desc;
  done = false;
  mime_of(sec, [&](std::string m, std::string x) { mime = m; desc = x; done = true; });
  CHECK(pump([&] { return done; }) && mime == "text/plain" && !desc.empty());

  std::vector<App> apps;
  done = false;
  apps_for(sec, [&](std::vector<App> a) { apps = a; done = true; });
  CHECK(pump([&] { return done; }));
  CHECK(apps.size() == 3 && apps[0].id == viewer && apps[0].is_default && !apps[1].is_default);

  CHECK(open_wait({evil, sec}) == "");
  std::istringstream got(wait_file(out));
  std::string l1, l2, sid, pid;
  std::getline(got, l1), std::getline(got, l2), std::getline(got, sid), std::getline(got, pid);
  CHECK(l1 == evil && l2 == sec && sid == pid);  // literal names, own session
  fs::remove(out);

  put(home + "/script.py", "#!/usr/bin/env python3\nprint(1)\n");
  chmod((home + "/script.py").c_str(), 0755);
  CHECK(open_wait({home + "/script.py"}) == "");
  CHECK(wait_file(out).rfind(home + "/script.py\n", 0) == 0);  // went to the text viewer
  fs::remove(out);
  fs::copy_file("/proc/self/exe", home + "/prog");
  CHECK(!open_wait({home + "/prog"}).empty());
  put(home + "/x.jar", "PK\x03\x04");
  CHECK(!open_wait({home + "/x.jar"}).empty());
  put(home + "/l.desktop", "[Desktop Entry]\nType=Application\nName=x\nExec=touch " + d + "/EXECUTED\n");
  chmod((home + "/l.desktop").c_str(), 0755);
  CHECK(open_wait({home + "/l.desktop"}) == "");
  CHECK(wait_file(out).rfind(home + "/l.desktop\n", 0) == 0);
  CHECK(!open_wait({home + "/nofile"}).empty() && !open_wait({sec}, "nope.desktop").empty());
  fs::remove(out);

  std::string err = "?";
  done = false;
  set_default_app(sec, "other.desktop", [&](std::string e) { err = e; done = true; });
  CHECK(pump([&] { return done; }) && err.empty());
  CHECK(get(d + "/config/mimeapps.list").find("text/plain=other.desktop") != std::string::npos);
  CHECK(open_wait({sec}) == "" && wait_file(out).rfind("--other\n", 0) == 0);
  CHECK(!fs::exists(d + "/EXECUTED"));

  // ---- terminal
  put(d + "/term", "#!/bin/sh\n{ echo \"$1\"; pwd; } > " + out + "2.tmp; mv " + out + "2.tmp " + out + "2\n");
  chmod((d + "/term").c_str(), 0755);
  setenv("TERMINAL", (d + "/term 'a b'").c_str(), 1);
  fs::create_directory(home + "/t $x");
  done = false;
  open_terminal(home + "/t $x", [&](std::string e) { err = e; done = true; });
  CHECK(pump([&] { return done; }) && err.empty());
  CHECK(wait_file(out + "2") == "a b\n" + home + "/t $x\n");
  return finish(d);
}

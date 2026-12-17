#include "harness.h"
#include <cstring>
#include <elf.h>

static std::string T;
static std::string script(const std::string& rel, const std::string& body, int mode = 0755) {
  std::string p = T + "/w/" + rel; fs::create_directories(parent(p)); put(p, body); chmod(p.c_str(), mode_t(mode)); return p;
}
static RunInfo info(const std::string& p) { RunInfo r; bool d = false; run_info(p, [&](RunInfo i) { r = std::move(i); d = true; }); CHECK(pump([&] { return d; })); return r; }
static std::string go(const std::string& p, const std::string& c, bool term) { std::string e = "?"; bool d = false; run_file(p, c, term, [&](std::string x) { e = x; d = true; }); CHECK(pump([&] { return d; })); return e; }
static std::string wait_file(const std::string& p) { for (int i = 0; i < 300 && !fs::exists(p); i++) usleep(10000); usleep(80000); return get(p); }
static bool has(const RunInfo& i, const std::string& c) { return std::find(i.commands.begin(), i.commands.end(), c) != i.commands.end(); }
static std::string elf(int type, bool appimage = false) {
  std::string s(128, '\0'); memcpy(&s[0], ELFMAG, 4); s[4] = 2; s[5] = 1; s[16] = char(type); if (appimage) { s[8] = 'A'; s[9] = 'I'; s[10] = 2; } return s;
}

int main() {
  T = setup();
  // Only invented programs are on PATH.
  std::string bin = T + "/bin"; fs::create_directory(bin);
  auto prog = [&](const std::string& n) { put(bin + "/" + n, "#!/bin/sh\necho " + n + " \"$PWD\" \"$@\" > \"" + T + "/ran\"\n"); chmod((bin + "/" + n).c_str(), 0755); };
  prog("python3"); prog("node"); prog("uv");
  setenv("PATH", bin.c_str(), 1);
  std::string term = script("../term", "#!/bin/sh\n[ \"$1\" = -e ] && shift\nexec \"$@\" </dev/null >\"" + T + "/screen\"\n");
  run_setup(run_default_rules(), term);

  // ---- what Execute and Execute with offer
  auto a = info(script("main.py", "print(1)\n", 0644));
  CHECK(a.known && !a.can_execute && a.offer && !a.needs_x && a.type == "py" && a.commands.size() == 2 && a.commands[0] == "python3" && a.commands[1] == "uv run");
  a = info(script("x.py", "print(1)\n")); CHECK(a.can_execute && a.how == "python3");
  a = info(script("env.py", "#!/usr/bin/env python3\n")); CHECK(a.can_execute && a.how.empty() && a.commands[0] == "python3");
  a = info(script("envs.py", "#!/usr/bin/env -S X=1 python3 -u\n")); CHECK(a.can_execute && has(a, "python3 -u"));
  a = info(script("gone.py", "#!/usr/bin/env python2.1\n")); CHECK(!a.can_execute && a.why.find("python2.1") != a.why.npos && has(a, "python3"));
  a = info(script("gone2.py", "#!/opt/none/python\n")); CHECK(!a.can_execute && a.offer);
  a = info(script("dos.py", "#!/usr/bin/env python3\r\nprint(1)\r\n")); CHECK(!a.can_execute && a.why.find("Windows") != a.why.npos && has(a, "python3"));
  a = info(script("empty.py", "#!\n")); CHECK(!a.can_execute);
  a = info(script("noexec.sh", "#!/bin/sh\n", 0644)); CHECK(!a.can_execute && a.needs_x && has(a, "/bin/sh"));
  a = info(script("x.rb", "puts 1\n")); CHECK(!a.can_execute && a.offer && a.why == "ruby is not installed." && a.commands.empty());
  a = info(script("tool3", "echo hi\n")); CHECK(!a.can_execute && a.offer && has(a, "python3"));
  a = info(script("tool", elf(ET_DYN))); CHECK(a.can_execute && !a.gui && a.commands.empty());
  a = info(script("tool2", elf(ET_EXEC), 0644)); CHECK(!a.can_execute && a.needs_x && a.offer);
  a = info(script("App.AppImage", elf(ET_EXEC, true))); CHECK(a.can_execute && a.gui);
  for (auto n : {"lib.so", "lib.so.6"}) { a = info(script(n, elf(ET_DYN))); CHECK(!a.can_execute && !a.offer); }
  a = info(script("o.o", elf(ET_REL))); CHECK(!a.offer);
  a = info(script("photo.jpg", "\xff\xd8\xff", 0755)); CHECK(a.known && !a.can_execute && !a.offer);   // drives where everything is "executable"
  a = info(script("notes.txt", "hi", 0644)); CHECK(!a.offer);
  a = info(T + "/w"); CHECK(a.known && !a.offer);
  a = info(T + "/none"); CHECK(a.known && !a.offer);
  script("proj/.venv/bin/python", "#!/bin/sh\n"); script("proj/main.py", "", 0644); script("proj/sub dir/x.py", "", 0644);
  CHECK(info(T + "/w/proj/main.py").commands[0] == ".venv/bin/python");
  CHECK(info(T + "/w/proj/sub dir/x.py").commands[0].find("/proj/.venv/bin/python") != std::string::npos);
  CHECK(run_info_wait(T + "/w/x.py", 2000).can_execute);
  run_setup({{"Foo, .bar", "node --x %f -y"}}, term);
  a = info(script("a.FOO", "")); CHECK(a.can_execute && a.how == "node --x %f -y");
  CHECK(info(script("b.bar", "")).can_execute && !info(script("b.py", "")).can_execute);
  run_setup(run_default_rules(), term);

  // ---- running: the folder, and names that a shell would trip over
  std::string odd = script("odd $(touch pwned) 'q' \";\n x/-rf `id` %f.py", "", 0644), ran = T + "/ran";
  CHECK(go(odd, "python3", true) == "");
  CHECK(wait_file(ran) == "python3 " + parent(odd) + " " + odd + "\n");
  CHECK(!fs::exists(parent(odd) + "/pwned") && !fs::exists(T + "/w/pwned"));
  CHECK(wait_file(T + "/screen").find("[Finished.") != std::string::npos);
  fs::remove(ran); CHECK(go(odd, "node '--a b' %f tail", false) == ""); CHECK(wait_file(ran) == "node " + parent(odd) + " --a b " + odd + " tail\n");
  fs::remove(ran); CHECK(go(T + "/w/x.py", "", true) == ""); CHECK(wait_file(ran).rfind("python3 ", 0) == 0);
  fs::remove(T + "/screen"); CHECK(go(script("fail", "#!/bin/sh\nexit 7\n"), "", true) == ""); CHECK(wait_file(T + "/screen").find("code 7") != std::string::npos);
  CHECK(go(T + "/w/fail", "", false).find("code 7") != std::string::npos);
  CHECK(go(script("ok", "#!/bin/sh\n"), "", false) == "");
  fs::remove(ran); CHECK(go(T + "/w/main.py", "", true) == "It is not marked executable."); usleep(100000); CHECK(!fs::exists(ran));
  CHECK(go(T + "/w/main.py", "nothere -x", true) == "nothere is not installed");
  CHECK(go(T + "/w/main.py", "'unclosed", true).find("Not a valid") == 0);
  std::vector<bool> f; find_commands({"python3", "java -jar", ""}, [&](std::vector<bool> v) { f = v; }); CHECK(pump([&] { return !f.empty(); }) && f == std::vector<bool>({true, false, false}));
  run_setup({}, "no-such-terminal"); CHECK(go(T + "/w/x.py", "python3", true).find("no-such-terminal") != std::string::npos);
  run_setup({}, term + " --own-option"); fs::remove(T + "/screen");
  return finish(T);
}

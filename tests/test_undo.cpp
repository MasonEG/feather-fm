#define TK_HARNESS_ONLY
#include "test_ops.cpp"
static OpStatus U() { return run([](OpDone d) { undo(d); }); }
static OpStatus Rd() { return run([](OpDone d) { redo(d); }); }
int main() {
  harness_init();
  CHECK(!can_undo() && !can_redo()); CHECK(U().state == OpState::Failed);
  S a = dir("a"), b = dir("b"); put(a + "/f", "f"); put(a + "/d/g", "g");
  // copy: undo trashes, redo brings back, a second undo works again
  CHECK(good(run([&](OpDone d) { op_copy({a + "/f", a + "/d"}, b, d); }))); CHECK(undo_label() == "Copy 2 items");
  CHECK(good(U())); CHECK(count(b) == 0); CHECK(get(a + "/d/g") == "g"); CHECK(redo_label() == "Copy 2 items" && !can_undo());
  CHECK(good(Rd())); CHECK(get(b + "/f") == "f" && get(b + "/d/g") == "g"); CHECK(good(U())); CHECK(count(b) == 0); CHECK(good(Rd()));
  // edited since: stays
  put(b + "/f", "edited!"); auto s = U(); CHECK(s.state == OpState::Failed && s.errors.size() == 1); CHECK(get(b + "/f") == "edited!"); CHECK(!there(b + "/d"));
  CHECK(good(run([&](OpDone d) { op_copy({a + "/d"}, b, d); }))); CHECK(!can_redo()); put(b + "/d/later", "x"); CHECK(U().state == OpState::Failed); CHECK(get(b + "/d/later") == "x");
  // replace: the overwritten file returns
  put(a + "/r", "new"); put(b + "/r", "precious"); answer(Conflict::Replace);
  CHECK(good(run([&](OpDone d) { op_copy({a + "/r"}, b, d); }))); CHECK(get(b + "/r") == "new"); CHECK(good(U())); CHECK(get(b + "/r") == "precious"); CHECK(good(Rd())); CHECK(get(b + "/r") == "new"); CHECK(good(U())); CHECK(get(b + "/r") == "precious");
  CHECK(good(run([&](OpDone d) { op_move({a + "/r"}, b, d); }))); CHECK(!there(a + "/r")); CHECK(good(U())); CHECK(get(a + "/r") == "new" && get(b + "/r") == "precious");
  // move: never overwrites what appeared at the old place
  CHECK(good(run([&](OpDone d) { op_move({a + "/f"}, dir("c"), d); }))); put(a + "/f", "appeared"); CHECK(U().state == OpState::Failed); CHECK(get(a + "/f") == "appeared" && get(T + "/c/f") == "f");
  // rename
  CHECK(good(run([&](OpDone d) { op_rename({{a + "/f", "f2"}}, d); }))); put(a + "/f", "again"); CHECK(U().state == OpState::Failed); CHECK(get(a + "/f") == "again" && get(a + "/f2") == "appeared");
  // the renamed file was swapped for another one
  fs::remove(a + "/f"); CHECK(good(run([&](OpDone d) { op_rename({{a + "/f2", "f3"}}, d); }))); put(T + "/other", "other"); fs::rename(T + "/other", a + "/f3"); CHECK(U().state == OpState::Failed); CHECK(get(a + "/f3") == "other");
  // merging move restores the folder structure
  put(T + "/m/d/s/one", "1"); put(T + "/m/d/two", "2"); put(T + "/n/d/s/three", "3"); chmod((T + "/m/d/s").c_str(), 0710); answer(Conflict::Merge, true);
  CHECK(good(run([&](OpDone d) { op_move({T + "/m/d"}, T + "/n", d); }))); CHECK(!there(T + "/m/d")); CHECK(get(T + "/n/d/s/one") == "1");
  CHECK(good(U())); CHECK(get(T + "/m/d/s/one") == "1" && get(T + "/m/d/two") == "2" && get(T + "/n/d/s/three") == "3" && !there(T + "/n/d/s/one")); CHECK((ls(T + "/m/d/s").st_mode & 0777) == 0710);
  CHECK(good(Rd())); CHECK(!there(T + "/m/d") && get(T + "/n/d/two") == "2"); on_conflict = nullptr;
  // trash, mkdir, mkfile, link
  put(a + "/t/x", "x"); CHECK(good(run([&](OpDone d) { op_trash({a + "/t"}, d); }))); CHECK(good(U())); CHECK(get(a + "/t/x") == "x"); CHECK(good(Rd())); CHECK(!there(a + "/t")); put(a + "/t", "taken"); CHECK(U().state == OpState::Failed); CHECK(get(a + "/t") == "taken");
  CHECK(good(run([&](OpDone d) { op_mkdir(a, "nd", d); }))); CHECK(good(run([&](OpDone d) { op_mkfile(a + "/nd", "nf", d); }))); CHECK(good(U())); CHECK(good(U())); CHECK(!there(a + "/nd")); CHECK(good(Rd())); CHECK(good(Rd())); CHECK(there(a + "/nd/nf"));
  put(a + "/nd/nf", "typed"); CHECK(U().state == OpState::Failed); CHECK(get(a + "/nd/nf") == "typed"); CHECK(U().state == OpState::Failed); CHECK(get(a + "/nd/nf") == "typed");
  CHECK(good(run([&](OpDone d) { op_link({a + "/nd"}, b, d); }))); CHECK(good(U())); CHECK(!there(b + "/nd") && there(a + "/nd/nf"));
  // chmod does not undo over a later change
  put(a + "/p", "p"); chmod((a + "/p").c_str(), 0600); CHECK(good(run([&](OpDone d) { op_chmod({a + "/p"}, 0644, false, d); }))); chmod((a + "/p").c_str(), 0400); CHECK(U().state == OpState::Failed); CHECK((ls(a + "/p").st_mode & 0777) == 0400);
  // chmod then undo both: the copy is still recognised
  CHECK(good(run([&](OpDone d) { op_copy({a + "/nd"}, dir("e"), d); }))); CHECK(good(run([&](OpDone d) { op_chmod({T + "/e/nd"}, 0700, true, d); }))); CHECK(good(U())); CHECK(good(U())); CHECK(count(T + "/e") == 0);
  // many undos at once run in order
  put(a + "/z0", "z"); for (int i = 0; i < 10; i++) CHECK(good(run([&](OpDone d) { op_rename({{a + "/z" + std::to_string(i), "z" + std::to_string(i + 1)}}, d); })));
  int n = 0; for (int i = 0; i < 10; i++) undo([&](const OpStatus& st) { CHECK(good(st)); n++; }); CHECK(pump([&] { return n == 10; })); CHECK(get(a + "/z0") == "z");
  // cancelled before it starts: nothing is lost from the stack
  CHECK(good(run([&](OpDone d) { op_rename({{a + "/z0", "q"}}, d); }))); bool done = false; OpStatus st; undo([&](const OpStatus& x) { st = x; done = true; }); for (auto& o : ops_active()) op_cancel(o.id); CHECK(pump([&] { return done; }));
  if (st.state == OpState::Cancelled) { CHECK(get(a + "/q") == "z"); CHECK(can_undo()); CHECK(good(U())); } CHECK(get(a + "/z0") == "z");
  return harness_end("test_undo");
}

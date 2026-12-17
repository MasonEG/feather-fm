#define TK_HARNESS_ONLY
#include "test_ops.cpp"
static std::vector<TrashItem> listing() { std::vector<TrashItem> r; bool d = false; list_trash([&](std::vector<TrashItem> v) { r = std::move(v); d = true; }); CHECK(pump([&] { return d; })); return r; }
int main() {
  harness_init();
  S a = dir("a"), files = trash_dir() + "/files", info = trash_dir() + "/info";
  CHECK(trash_dirs_to_watch() == std::vector<S>{files}); CHECK(listing().empty());
  S odd = "ümlaut 100% \xff.txt";
  put(a + "/x.txt", "1"); put(a + "/s/x.txt", "2"); put(a + "/" + odd, "odd"); put(a + "/dir/in", "in"); put(a + "/outside/v", "v"); fs::create_directory_symlink(a + "/outside", a + "/dir/ln"); fs::create_directory_symlink(a + "/outside", a + "/ln");
  CHECK(good(run([&](OpDone d) { op_trash({a + "/x.txt", a + "/s/x.txt", a + "/" + odd, a + "/dir", a + "/ln"}, d); })));
  CHECK(!there(a + "/x.txt") && !there(a + "/dir")); CHECK(get(a + "/outside/v") == "v");
  auto v = listing(); CHECK(v.size() == 5); int seen = 0;
  for (auto& t : v) {
    CHECK(t.deleted_at > time(nullptr) - 3700 && t.deleted_at <= time(nullptr) + 1); CHECK(there(t.trashed_path));
    if (t.original_path == a + "/" + odd) { seen++; CHECK(t.name == odd); }
    if (t.original_path == a + "/s/x.txt") { seen++; CHECK(get(t.trashed_path) == "2"); }
  }
  CHECK(seen == 2);
  auto where = [&](const S& orig) { for (auto& t : listing()) if (t.original_path == orig) return t.trashed_path; return S(); };
  // trashing something that is in the trash, and the trash itself
  CHECK(run([&](OpDone d) { op_trash({files + "/x.txt"}, d); }).state == OpState::Failed); CHECK(there(files + "/x.txt"));
  CHECK(run([&](OpDone d) { op_trash({trash_dir()}, d); }).state == OpState::Failed); CHECK(there(files + "/x.txt"));
  // restore recreates a missing folder, removes the info file and asks on conflicts
  fs::remove_all(a + "/s"); CHECK(good(run([&](OpDone d) { op_restore({where(a + "/s/x.txt"), where(a + "/" + odd), where(a + "/dir")}, d); })));
  CHECK(get(a + "/s/x.txt") == "2" && get(a + "/" + odd) == "odd" && get(a + "/dir/in") == "in"); CHECK(count(info) == 2);
  put(a + "/x.txt", "newer"); answer(Conflict::Skip); run([&](OpDone d) { op_restore({where(a + "/x.txt")}, d); }); CHECK(asked == 1); CHECK(get(a + "/x.txt") == "newer"); CHECK(!where(a + "/x.txt").empty());
  answer(Conflict::KeepBoth); CHECK(good(run([&](OpDone d) { op_restore({where(a + "/x.txt")}, d); }))); CHECK(get(a + "/x.txt") == "newer" && get(a + "/x (copy).txt") == "1"); CHECK(count(info) == 1);
  CHECK(good(run([&](OpDone d) { undo(d); }))); CHECK(!there(a + "/x (copy).txt")); CHECK(good(run([&](OpDone d) { redo(d); }))); CHECK(get(a + "/x (copy).txt") == "1");
  for (S p : {a + "/x.txt", files + "/nope", files + "/../info/ln.trashinfo"}) CHECK(run([&](OpDone d) { op_restore({p}, d); }).state == OpState::Failed);
  put(files + "/evil", "e"); put(info + "/evil.trashinfo", "[Trash Info]\nPath=" + a + "/../../etc/evil\nDeletionDate=2024-01-01T00:00:00\n");
  CHECK(run([&](OpDone d) { op_restore({files + "/evil"}, d); }).state == OpState::Failed); CHECK(there(files + "/evil"));
  // moving something out of the trash by hand leaves no stale info behind
  put(a + "/hand", "h"); CHECK(good(run([&](OpDone d) { op_trash({a + "/hand"}, d); }))); CHECK(good(run([&](OpDone d) { op_move({files + "/hand"}, dir("hand"), d); }))); CHECK(get(T + "/hand/hand") == "h" && !there(info + "/hand.trashinfo"));
  // deleting one item from the trash also drops its info
  CHECK(good(run([&](OpDone d) { op_delete_permanently({files + "/evil"}, d); }))); CHECK(!there(files + "/evil") && !there(info + "/evil.trashinfo"));
  // empty: checked again right before, must stay inside the temp dir
  auto roots = opsi::trash_roots(false);
  if (roots.size() != 1 || roots[0].dir.rfind(T + "/", 0) != 0) { fprintf(stderr, "unsafe trash dir, aborting\n"); abort(); }
  put(a + "/ro/f", "f"); fs::create_directory_symlink(a + "/outside", a + "/dir/ln2");
  CHECK(good(run([&](OpDone d) { op_trash({a + "/ro", a + "/dir"}, d); }))); CHECK(count(files) == 3); chmod((files + "/ro").c_str(), 0555);   // read only folders must not survive
  put(info + "/old.trashinfo", "x"); timespec old[2] = {{1000, 0}, {1000, 0}}; utimensat(AT_FDCWD, (info + "/old.trashinfo").c_str(), old, 0); put(info + "/fresh.trashinfo", "x");
  CHECK(good(run([&](OpDone d) { op_empty_trash(d); }))); CHECK(count(files) == 0); CHECK(count(info) == 1 && there(info + "/fresh.trashinfo")); CHECK(get(a + "/outside/v") == "v"); CHECK(listing().empty());
  // undo after the trash was emptied only reports
  auto s = run([&](OpDone d) { undo(d); }); CHECK(s.state == OpState::Failed); CHECK(s.errors.size() == 2);
  return harness_end("test_trash");
}

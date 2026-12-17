#define TK_HARNESS_ONLY
#include "test_ops.cpp"
#include <archive.h>
#include <archive_entry.h>
struct E { S path; int type; S data; int mode = 0644; };   // data: contents, link target or hard link target (type 0)
static void make(const S& out, const std::vector<E>& v, bool zip = false) {
  archive* a = archive_write_new(); zip ? archive_write_set_format_zip(a) : archive_write_set_format_pax_restricted(a); archive_write_open_filename(a, out.c_str());
  for (auto& e : v) {
    archive_entry* x = archive_entry_new(); archive_entry_set_pathname(x, e.path.c_str()); archive_entry_set_perm(x, mode_t(e.mode)); archive_entry_set_filetype(x, e.type ? unsigned(e.type) : unsigned(AE_IFREG)); archive_entry_set_mtime(x, 1000000, 0);
    if (e.type == AE_IFLNK) archive_entry_set_symlink(x, e.data.c_str()); else if (!e.type) archive_entry_set_hardlink(x, e.data.c_str()); else if (e.type == AE_IFREG) archive_entry_set_size(x, la_int64_t(e.data.size()));
    archive_write_header(a, x); if (e.type == AE_IFREG) archive_write_data(a, e.data.data(), e.data.size()); archive_entry_free(x);
  }
  archive_write_close(a); archive_write_free(a);
}
int main() {
  harness_init();
  CHECK(is_archive("A.TAR.GZ") && is_archive("x.7z") && is_archive("x.rar") && is_archive("x.gz") && !is_archive("x.txt") && !is_archive(".zip") && !is_archive("gz"));
  S a = dir("a"); S data(1500000, 'q'); for (size_t i = 0; i < data.size(); i += 7) data[i] = char(i * 31);
  put(a + "/d/big", data); put(a + "/d/empty", ""); put(a + "/d/s/ünï", "u"); fs::create_directory(a + "/d/hollow"); fs::create_symlink("s/ünï", a + "/d/l"); chmod((a + "/d/big").c_str(), 0750); put(a + "/one.txt", "one"); put(a + "/o/one.txt", "two");
  for (S x : {".zip", ".tar.gz", ".tar.xz", ".tar.zst", ".7z"}) {
    S o = dir("rt" + x), ar = o + "/pack" + x;
    auto s = run([&](OpDone d) { op_compress({a + "/d"}, ar, d); }); CHECK(good(s)); CHECK(s.results == std::vector<S>{ar}); CHECK(s.bytes_done == s.bytes_total);
    s = run([&](OpDone d) { op_extract(ar, o, d); }); CHECK(good(s)); CHECK(s.results == std::vector<S>{o + "/d"});
    CHECK(get(o + "/d/big") == data); CHECK(there(o + "/d/empty") && there(o + "/d/hollow")); CHECK(get(o + "/d/s/ünï") == "u"); CHECK(get(o + "/d/l") == "u"); CHECK((ls(o + "/d/big").st_mode & 0100) && ls(o + "/d/big").st_mtime == ls(a + "/d/big").st_mtime);
    // again: existing data is never touched
    put(o + "/d/big", "mine"); s = run([&](OpDone d) { op_extract(ar, o, d); }); CHECK(good(s)); CHECK(get(o + "/d/big") == "mine" && get(o + "/d (copy)/big") == data);
    CHECK(good(run([&](OpDone d) { undo(d); }))); CHECK(!there(o + "/d (copy)"));
    // several items, same names: own folder
    S m = o + "/multi" + x; CHECK(good(run([&](OpDone d) { op_compress({a + "/one.txt", a + "/o/one.txt"}, m, d); }))); CHECK(good(run([&](OpDone d) { op_extract(m, o, d); }))); CHECK(get(o + "/multi/one.txt") == "one" && get(o + "/multi/one (copy).txt") == "two"); CHECK(count(o) == 4); CHECK(no_temp(o));
  }
  // existing archive: ask
  S z = T + "/rt.zip/pack.zip"; S before = get(z); answer(Conflict::Skip); run([&](OpDone d) { op_compress({a + "/one.txt"}, z, d); }); CHECK(asked == 1 && get(z) == before);
  answer(Conflict::Replace); CHECK(good(run([&](OpDone d) { op_compress({a + "/one.txt"}, z, d); }))); CHECK(get(z) != before); CHECK(good(run([&](OpDone d) { undo(d); }))); CHECK(get(z) == before); on_conflict = nullptr;
  CHECK(run([&](OpDone d) { op_compress({a}, a + "/x.rar", d); }).state == OpState::Failed);
  CHECK(good(run([&](OpDone d) { op_compress({a}, a + "/self.tar.gz", d); }))); fs::remove(a + "/self.tar.gz");
  // hostile archives
  S v = dir("victim"); put(v + "/file", "safe"); S h = dir("hostile");
  auto bad = [&](const S& name, const std::vector<E>& e, size_t errors, bool zip = false) {
    S out = dir("hx/" + name + "/in/out"), ar = h + "/" + name + (zip ? ".zip" : ".tar"); make(ar, e, zip);
    auto s = run([&](OpDone d) { op_extract(ar, out, d); }); if (s.errors.size() != errors) { fprintf(stderr, "%s:\n", name.c_str()); show(s); } CHECK(s.errors.size() == errors);
    CHECK(get(v + "/file") == "safe" && count(v) == 1); CHECK(count(T + "/hx/" + name) == 1 && count(T + "/hx/" + name + "/in") == 1); CHECK(no_temp(T + "/hx")); return out;
  };
  for (bool zip : {false, true}) {
    S t = zip ? "z" : "t";
    S o = bad("dots" + t, {{"../evil", AE_IFREG, "x"}, {"a/../../evil", AE_IFREG, "x"}, {"fine", AE_IFREG, "ok"}}, 2, zip); CHECK(get(o + "/fine") == "ok");
    bad("abs" + t, {{v + "/evil", AE_IFREG, "x"}}, 1, zip);
    bad("through" + t, {{"l", AE_IFLNK, v}, {"l/evil", AE_IFREG, "x"}, {"l/file", AE_IFREG, "x"}}, 3, zip);
    bad("same" + t, {{"l", AE_IFLNK, v + "/file"}, {"l", AE_IFREG, "x"}}, 0, zip);
    bad("climb" + t, {{"d/l", AE_IFLNK, "../../victim"}, {"d/ok", AE_IFLNK, "f"}, {"d/f", AE_IFREG, "f"}}, 1, zip);
    o = bad("trick" + t, {{"a/b/x", AE_IFLNK, "../.."}, {"y", AE_IFLNK, "a/b/x/../.."}, {"f", AE_IFREG, "f"}}, 1, zip); CHECK(!there(o + "/trick" + t + "/y"));
    o = bad("sibling" + t, {{"d/l", AE_IFLNK, "../passwd"}, {"d/f", AE_IFREG, "f"}}, 1, zip); CHECK(there(o + "/d/f") && !there(o + "/d/l"));
  }
  S o = bad("hard", {{"f", AE_IFREG, "f", 04755}, {"g", 0, "f"}, {"h", 0, v + "/file"}, {"i", 0, "../../victim/file"}, {"fifo", AE_IFIFO, ""}}, 3); CHECK(get(o + "/hard/g") == "f"); CHECK((ls(o + "/hard/f").st_mode & 07000) == 0); CHECK(count(o + "/hard") == 2);
  o = bad("dup", {{"d/f", AE_IFREG, "first"}, {"d/f", AE_IFREG, "second"}, {"./d/./g", AE_IFREG, "g"}}, 0); CHECK(get(o + "/d/f") == "second" && get(o + "/d/g") == "g");
  o = bad("rodir", {{"d", AE_IFDIR, "", 0555}, {"d/f", AE_IFREG, "f"}}, 0); CHECK(get(o + "/d/f") == "f");
  // damaged, not an archive, single compressed file
  S good_tgz = get(T + "/rt.tar.gz/pack.tar.gz"); S c = dir("cut"); put(c + "/cut.tar.gz", good_tgz.substr(0, good_tgz.size() / 2)); put(c + "/text.zip", "hello"); put(c + "/flip.zip", before);
  CHECK(run([&](OpDone d) { op_extract(c + "/cut.tar.gz", c, d); }).state == OpState::Failed); CHECK(run([&](OpDone d) { op_extract(c + "/text.zip", c, d); }).state == OpState::Failed); CHECK(run([&](OpDone d) { op_extract(c + "/none.zip", c, d); }).state == OpState::Failed);
  CHECK(count(c) == 3);
  S f = before; f[f.size() / 2] ^= 0x55; put(c + "/flip.zip", f); auto s = run([&](OpDone d) { op_extract(c + "/flip.zip", c, d); }); CHECK(s.state == OpState::Failed); CHECK(get(c + "/d/big") == "<missing>");
  { archive* w = archive_write_new(); archive_write_set_format_raw(w); archive_write_add_filter_gzip(w); S p = c + "/note.txt.gz"; archive_write_open_filename(w, p.c_str()); archive_entry* e = archive_entry_new(); archive_entry_set_filetype(e, AE_IFREG); archive_entry_set_pathname(e, "x"); archive_write_header(w, e); archive_write_data(w, "note", 4); archive_entry_free(e); archive_write_close(w); archive_write_free(w); }
  CHECK(good(run([&](OpDone d) { op_extract(c + "/note.txt.gz", c, d); }))); CHECK(get(c + "/note.txt") == "note");
  // cancelled compress leaves nothing
  S k = dir("k"); for (int i = 0; i < 60; i++) put(T + "/lots/" + std::to_string(i), data);
  for (S x : {".zip", ".tar.gz", ".tar.xz", ".tar.zst", ".7z"}) {
    auto r = std::make_shared<R>(); r->id = op_compress({T + "/lots"}, k + "/l" + x, [r](const OpStatus& o) { r->st = o; r->done = true; });
    while (!r->done) { pump([&] { return r->done; }, 1); for (auto& o : ops_active()) if (o.bytes_done > 300000) op_cancel(o.id); }
    CHECK(r->st.state == OpState::Cancelled); CHECK(count(k) == 0);
  }
  return harness_end("test_archive");
}

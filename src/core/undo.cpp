#include "internal_ops.h"
#include <cerrno>
#include <deque>
#include <fcntl.h>
#include <unistd.h>

namespace tk::opsi {
namespace {
std::mutex& um = *new std::mutex;                       // leaked: workers may outlive static destructors
std::deque<Record>&undos = *new std::deque<Record>, &redos = *new std::deque<Record>;
constexpr size_t kMax = 50;
void push(std::deque<Record>& q, Record r) { if (r.steps.empty()) return; q.push_back(std::move(r)); if (q.size() > kMax) q.pop_front(); }

void apply(Ctx& c, const Step& s) {
  struct stat st;
  auto same = [&] {
    if (lstat(s.a.c_str(), &st)) { c.err(s.a, kerr(errno)); return false; }
    if (st.st_ino != s.ino || st.st_dev != s.dev) { c.err(s.a, "is no longer the same file; left untouched"); return false; }
    return true;
  };
  switch (s.type) {
    case Step::Trash: {
      if (lstat(s.a.c_str(), &st)) { c.err(s.a, kerr(errno)); return; }
      bool ok; uint64_t fp = tree_fp(s.a, ok);
      if (!ok || !s.fp || fp != s.fp) { c.err(s.a, "has changed since; left in place"); return; }
      do_trash(c, s.a);
      return;
    }
    case Step::Restore:
      if (lstat(s.a.c_str(), &st)) { c.err(s.b, "is no longer in the trash"); return; }
      if (same()) do_restore(c, s.a, &s.b, true);
      return;
    case Step::Move: {
      if (!same()) return;
      Fd a = open_dir(parent(s.a)), b = open_dir(parent(s.b));
      if (!a || !b) { c.err(s.b, "the original folder is not available"); return; }
      std::string out;
      if (transfer(c, {a, basename_of(s.a), s.a}, {b, basename_of(s.b), s.b}, true, &out) == Res::Done) c.result(out);
      return;
    }
    case Step::Rename: rename_batch(c, s.names); return;
    case Step::Chmod: if (chmod_exact(c, s)) c.result(s.a); return;
    case Step::MkDir: {
      if (mkdir(s.a.c_str(), 0700)) { c.err(s.a, kerr(errno)); return; }
      (void)!chmod(s.a.c_str(), s.mode);
      Step u; u.type = Step::RmDir; u.a = s.a; u.mode = s.mode;
      if (lstat(s.a.c_str(), &st) == 0) { u.dev = st.st_dev; u.ino = st.st_ino; }
      c.steps.push_back(u);
      return;
    }
    case Step::RmDir: {                                   // only ever removes an empty folder
      if (!same()) return;
      if (rmdir(s.a.c_str())) { c.err(s.a, kerr(errno)); return; }
      Step u; u.type = Step::MkDir; u.a = s.a; u.mode = s.mode; c.steps.push_back(u);
      return;
    }
  }
}

void start(Mode mode, OpDone done) {
  Record r; bool none;
  {
    std::lock_guard l(um); auto& q = mode == Mode::Undo ? undos : redos;
    if (!(none = q.empty())) { r = std::move(q.back()); q.pop_back(); }
  }
  if (none) {
    if (done) post([done, mode] { OpStatus s; s.state = OpState::Failed; s.errors = {mode == Mode::Undo ? "nothing to undo" : "nothing to redo"}; done(s); });
    return;
  }
  Spec s; s.kind = r.kind; s.mode = mode; s.quick = true; s.done = std::move(done);
  s.title = std::string(mode == Mode::Undo ? "Undo: " : "Redo: ") + r.label;
  s.rec = r;
  s.run = [r = std::move(r), mode](Ctx& c) mutable {
    c.no_conflict = true;
    c.total(0, r.steps.size());
    try {
      while (!r.steps.empty()) {
        c.check();
        apply(c, r.steps.back());                         // a step that throws has rolled itself back and is kept
        r.steps.pop_back();
      }
    } catch (...) { undo_put_back(mode, std::move(r)); throw; }
  };
  submit(std::move(s));
}
}  // namespace

void undo_push(Mode m, Record r) {
  if (r.steps.empty()) return;
  std::lock_guard l(um);
  if (m == Mode::Normal) redos.clear();
  push(m == Mode::Undo ? redos : undos, std::move(r));
}
void undo_put_back(Mode m, Record r) { std::lock_guard l(um); push(m == Mode::Undo ? undos : redos, std::move(r)); }
void undo_clear() { std::lock_guard l(um); undos.clear(); redos.clear(); }
}  // namespace tk::opsi

namespace tk {
using namespace opsi;
bool can_undo() { std::lock_guard l(um); return !undos.empty(); }
bool can_redo() { std::lock_guard l(um); return !redos.empty(); }
std::string undo_label() { std::lock_guard l(um); return undos.empty() ? "" : undos.back().label; }
std::string redo_label() { std::lock_guard l(um); return redos.empty() ? "" : redos.back().label; }
void undo(OpDone d) { start(Mode::Undo, std::move(d)); }
void redo(OpDone d) { start(Mode::Redo, std::move(d)); }
}  // namespace tk

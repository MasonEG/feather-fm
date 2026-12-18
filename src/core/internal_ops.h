// Private to ops/trash/archive/undo/treesize.
#pragma once
#include "core.h"
#include <condition_variable>
#include <map>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <unordered_map>

namespace tk::opsi {

struct Cancelled {};                        // thrown by Ctx::check(); every temp object is RAII guarded
struct Fatal { std::string what; };         // aborts the op (disk full, read-only destination...)

struct Fd {
  int fd = -1;
  Fd() = default; explicit Fd(int f) : fd(f) {}
  Fd(Fd&& o) noexcept : fd(o.fd) { o.fd = -1; }
  Fd& operator=(Fd&& o) noexcept { if (this != &o) { reset(); fd = o.fd; o.fd = -1; } return *this; }
  Fd(const Fd&) = delete; Fd& operator=(const Fd&) = delete;
  ~Fd() { reset(); }
  void reset(); int close_checked();        // returns 0 or errno
  explicit operator bool() const { return fd >= 0; }
  operator int() const { return fd; }
};

struct RenameItem { std::string dir, from, to; uint64_t dev = 0, ino = 0; };

// One primitive of an undo/redo record. Records are executed back to front.
struct Step {
  enum Type : uint8_t { Trash, Restore, Move, Rename, Chmod, MkDir, RmDir } type{};
  std::string a, b;                         // Trash: a. Restore: a=trashed b=original. Move: a -> b. others: a
  uint64_t dev = 0, ino = 0;                // identity of the object at a
  uint64_t fp = 0;                          // Trash: fingerprint of the tree
  uint32_t mode = 0, expect = 0;
  std::vector<RenameItem> names;            // Rename only
};
struct Record { std::string label; OpKind kind{}; std::vector<Step> steps; };
enum class Mode : uint8_t { Normal, Undo, Redo };

struct Op;
struct Ctx {
  Op& op;
  std::vector<Step> steps;                  // inverse steps of what has been done so far
  bool no_conflict = false;                 // conflicts are errors (undo must never prompt or overwrite)
  bool restoring = false;                   // moves out of the trash are undone by trashing, not by moving back
  std::optional<ConflictAnswer> all_dirs, all_files;
  std::vector<char> buf;
  uint64_t stage_dev = 0, stage_ino = 0;

  explicit Ctx(Op& o) : op(o) {}
  void check();                             // cancellation + pause point
  bool cancelled() const;
  void current(const std::string& path);
  void total(uint64_t bytes, uint64_t files);
  void bytes(uint64_t n); void bytes_abs(uint64_t n); void file();
  void err(const std::string& path, const std::string& msg);
  void err(const std::string& path, int e);  // throws Fatal for ENOSPC, EDQUOT, EROFS
  void result(const std::string& path);
  size_t errors() const;
  Conflict ask(const std::string& src, const std::string& dst, const struct stat& s, const struct stat& d);
  char* buffer(size_t n) { if (buf.size() < n) buf.resize(n); return buf.data(); }
};

struct Spec {
  OpKind kind{}; std::string title, label; bool quick = false; Mode mode = Mode::Normal;
  std::function<void(Ctx&)> run; OpDone done; Record rec;
};
uint64_t submit(Spec);
void spawn_bg(std::function<void(Cancel&)> fn);       // joined by core_shutdown
std::string items_label(const std::vector<std::string>& v);

// ---------- undo stack ----------
void undo_push(Mode, Record);                         // called when an op finishes
void undo_put_back(Mode, Record);                     // unexecuted remainder of a cancelled undo/redo
void undo_clear();

// ---------- fs primitives (ops.cpp) ----------
std::string norm(const std::string& path);            // strips trailing slashes; "" if unusable
std::string kerr(int e);
bool valid_name(const std::string& n, std::string& why);
Fd open_dir(const std::string& path);                 // follows a final symlink
Fd open_dir_at(int dfd, const std::string& name);     // never follows a final symlink
int list_names(int dfd, std::vector<std::string>& out);   // 0 or errno
int rename_noreplace(int ofd, const std::string& o, int nfd, const std::string& n); // 0 or errno
std::string temp_name();
std::string copy_name(const std::string& name, bool is_dir, int n, const char* word = "copy");
std::string unique_name(int dfd, const std::string& name, bool is_dir, const char* word = "copy");
bool is_protected(const struct stat& st);             // "/", the home directory and its ancestors
bool is_mount_root(int dfd, const std::string& name);
uint64_t tree_fp(const std::string& path, bool& ok);  // names, inodes, sizes, mtimes below path
Step trash_step(const std::string& path);              // undo of a creation; records the current fingerprint
struct Manifest { struct E { int64_t ns; uint64_t size; bool dir; }; std::map<std::pair<uint64_t, uint64_t>, E> m; };
void scan(Ctx&, int dfd, const std::string& name);     // adds the tree to the op totals
// Recursive delete by dirfd; never follows links or crosses mounts. c==nullptr: own temp data, silent.
bool remove_tree(Ctx* c, int dfd, const std::string& name, const std::string& path, bool force);
// Commits a finished temp object under its final name; takes the KeepBoth name when the name was taken meanwhile.
// Returns the final name, or "" after reporting an error (temp object is left for the caller).
std::string commit(Ctx&, int dfd, const std::string& tmp, const std::string& name, const std::string& dir, bool replace);
enum class Res : uint8_t { Done, Skipped, Failed };
struct Loc { int dfd; std::string name, path; };
Res transfer(Ctx&, const Loc& s, const Loc& d, bool move, std::string* final_path);
bool rename_batch(Ctx&, std::vector<RenameItem> items);
bool chmod_exact(Ctx&, const Step&);
Entry entry_from(const std::string& name, const struct stat& st);

struct TempGuard {                          // removes an unfinished temp object
  int dfd; std::string name; bool armed = true;
  TempGuard(int d, std::string n) : dfd(d), name(std::move(n)) {}
  ~TempGuard() { if (armed) remove_tree(nullptr, dfd, name, name, true); }
  TempGuard(const TempGuard&) = delete;
};

// ---------- trash.cpp ----------
struct TrashRoot { std::string dir, topdir; };        // topdir empty for the home trash
std::vector<TrashRoot> trash_roots(bool skip_remote, const std::string& except = "");   // except: one remote mount to keep
extern std::atomic<bool> g_home_trash_only;           // test seam: ignore per-volume trashes
// Moves path to the trash through GIO. On success trashed is its new path ("" if it could not be located).
bool trash_path(const std::string& path, std::string& trashed, std::string& err);
bool do_trash(Ctx&, const std::string& path);         // trash_path + undo step + reporting
bool do_restore(Ctx&, const std::string& trashed, const std::string* orig, bool make_parent);
bool trash_untrash(const std::string& trashed, const std::string& orig);  // rollback helper, NOREPLACE
void forget_trashinfo(const std::string& trashed);    // unlinks info once files/X is gone
bool in_trash(const std::string& path);
}

// Shared contract between core (no FLTK) and ui. Do not change signatures without telling the lead.
// Threading rule: every public function is called on the UI thread and must not block on file I/O.
// Every callback is delivered on the UI thread through tk::post().
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace tk {

using Fn = std::function<void()>;
void set_poster(std::function<void(Fn)> p);   // ui installs an Fl::awake based poster; tests install a queue
void post(Fn f);                              // callable from any thread
struct Cancel { std::atomic<bool> flag{false}; };
using CancelPtr = std::shared_ptr<Cancel>;

// ---------- entries / listing (listing.cpp) ----------
enum class Kind : uint8_t { File, Dir, Link, BrokenLink, Other };
struct Entry {                 // keep small: folders may hold 100k of these
  std::string name;            // raw bytes of the basename (may be invalid UTF-8)
  uint64_t size = 0;
  int64_t mtime = 0;           // seconds
  uint32_t mode = 0, uid = 0, gid = 0;
  Kind kind = Kind::File;
  bool link_to_dir = false;
  bool is_dir() const { return kind == Kind::Dir || link_to_dir; }
  bool hidden() const { return !name.empty() && name[0] == '.'; }
};
enum class SortKey : uint8_t { Name, Size, Type, Modified, Mode };
struct Sort { SortKey key = SortKey::Name; bool desc = false; bool dirs_first = true; };
bool entry_less(const Entry& a, const Entry& b, const Sort& s);     // natural order: file2 < file10
std::string type_label(const Entry& e);                             // short: DIR, LINK, PDF, TXT...

using Entries = std::shared_ptr<std::vector<Entry>>;
// Calls done once. err is empty on success.
CancelPtr list_dir(const std::string& path, std::function<void(Entries, std::string err)> done);
// inotify watch, debounced ~150ms. Destroying the Watch stops callbacks. overflow/self-delete also call changed.
class Watch { public: virtual ~Watch() = default; };
std::unique_ptr<Watch> watch_dir(const std::string& path, Fn changed);

std::string fmt_size(uint64_t), fmt_time(int64_t), fmt_mode(uint32_t);
std::string owner_name(uint32_t uid), group_name(uint32_t gid);     // cached
std::string home_dir(), join(const std::string& dir, const std::string& name),
            parent(const std::string& path), basename_of(const std::string& path),
            expand_path(const std::string& typed, const std::string& cwd); // ~, relative, file:// URIs
std::string to_utf8_display(const std::string& raw);                 // replaces invalid bytes
std::string path_to_uri(const std::string&); std::string uri_to_path(const std::string&);

// ---------- search (search.cpp) ----------
struct SearchOpts { std::string query; bool content = false; bool hidden = false; size_t limit = 10000; };
struct Hit { std::string path; Entry entry; std::string snippet; };
// Case-insensitive; a query with * or ? is a glob, otherwise substring. Does not follow dir symlinks.
// batch may be called many times; done once (truncated = hit limit).
CancelPtr search(const std::string& root, const SearchOpts&,
                 std::function<void(std::vector<Hit>)> batch, std::function<void(bool truncated)> done);

// ---------- places (places.cpp) ----------
enum class PlaceKind : uint8_t { Home, Xdg, Trash, Root, Bookmark, Volume, Network };
struct Place { PlaceKind kind; std::string label, path; std::string id; // id: volume/mount id
               bool mounted = true, can_eject = false; };
void places_start(Fn changed);               // starts GVolumeMonitor on a private GMainContext thread
std::vector<Place> places();                 // snapshot, thread-safe, no I/O
void add_bookmark(const std::string& path); void remove_bookmark(const std::string& path); // ~/.config/gtk-3.0/bookmarks
using Done = std::function<void(std::string err)>;
void mount_place(const std::string& id, std::function<void(std::string path, std::string err)> done);
void unmount_place(const std::string& id, bool eject, Done done);
struct Credentials { bool ok = false; std::string user, domain, password; bool anonymous = false; };
// Connect to sftp:// smb:// etc. ask is invoked on the UI thread and must call reply exactly once.
void mount_uri(const std::string& uri,
               std::function<void(std::string message, std::string default_user, std::function<void(Credentials)> reply)> ask,
               std::function<void(std::string path, std::string err)> done);
struct Space { uint64_t total = 0, free = 0; };
void disk_space(const std::string& path, std::function<void(Space)> done);
std::vector<std::string> recent_files(size_t max);       // recently-used.xbel, existing files only

// ---------- opening (openers.cpp) ----------
struct App { std::string id, name; bool is_default = false; };
void mime_of(const std::string& path, std::function<void(std::string mime, std::string description)> done);
void apps_for(const std::string& path, std::function<void(std::vector<App>)> done); // default first, then all others
void open_files(const std::vector<std::string>& paths, const std::string& app_id, Done done); // "" = default app
void set_default_app(const std::string& path, const std::string& app_id, Done done);
void open_terminal(const std::string& dir, Done done);   // $TERMINAL, cosmic-term, x-terminal-emulator

// ---------- operations (ops.cpp, trash.cpp, archive.cpp) ----------
enum class OpKind : uint8_t { Copy, Move, Link, Trash, Restore, Delete, EmptyTrash, Rename, MkDir, MkFile, Chmod, Compress, Extract };
enum class Conflict : uint8_t { Skip, Replace, KeepBoth, Merge, CancelAll };
struct ConflictInfo { std::string src, dst; Entry src_entry, dst_entry; };
struct ConflictAnswer { Conflict action = Conflict::Skip; bool apply_to_all = false; };
enum class OpState : uint8_t { Queued, Running, Paused, Waiting, Done, Failed, Cancelled };
struct OpStatus {
  uint64_t id = 0; OpKind kind{}; OpState state{}; std::string title, current;
  uint64_t bytes_done = 0, bytes_total = 0, files_done = 0, files_total = 0; double bytes_per_sec = 0;
  std::vector<std::string> errors;           // "path: message"; op continues past per-file errors
  std::vector<std::string> results;          // created paths, so the ui can select them
};
struct OpHooks {
  std::function<void(const OpStatus&)> progress;   // at most ~10/s, plus one final call with a terminal state
  // reply exactly once; worker waits. If unset, Skip.
  std::function<void(ConflictInfo, std::function<void(ConflictAnswer)> reply)> conflict;
};
void ops_set_hooks(OpHooks);                        // app-wide, all ops report here
using OpDone = std::function<void(const OpStatus&)>;
uint64_t op_copy(std::vector<std::string> src, std::string dst_dir, OpDone = {});   // same dir => KeepBoth "(copy)"
uint64_t op_move(std::vector<std::string> src, std::string dst_dir, OpDone = {});
uint64_t op_link(std::vector<std::string> src, std::string dst_dir, OpDone = {});
uint64_t op_trash(std::vector<std::string> src, OpDone = {});         // NEVER falls back to permanent delete
uint64_t op_delete_permanently(std::vector<std::string> src, OpDone = {}); // ui must confirm first
uint64_t op_empty_trash(OpDone = {});                                  // ui must confirm first
uint64_t op_rename(std::vector<std::pair<std::string, std::string>> path_to_newname, OpDone = {}); // batch, refuses collisions, handles swaps
uint64_t op_mkdir(std::string dir, std::string name, OpDone = {});
uint64_t op_mkfile(std::string dir, std::string name, OpDone = {});
uint64_t op_chmod(std::vector<std::string> paths, uint32_t mode, bool recursive, OpDone = {}); // recursive: keeps x only on dirs unless set
uint64_t op_compress(std::vector<std::string> src, std::string archive_path, OpDone = {});  // .zip .tar.gz .tar.xz .tar.zst .7z
uint64_t op_extract(std::string archive, std::string dst_dir, OpDone = {}); // safe against .. / absolute / symlink escapes
bool is_archive(const std::string& name);
void op_cancel(uint64_t id); void op_pause(uint64_t id, bool paused);
std::vector<OpStatus> ops_active();

struct TrashItem { std::string name, original_path, trashed_path; int64_t deleted_at = 0; Entry entry; };
void list_trash(std::function<void(std::vector<TrashItem>)> done);      // home trash + mounted volumes' trashes
std::vector<std::string> trash_dirs_to_watch();
uint64_t op_restore(std::vector<std::string> trashed_paths, OpDone = {});

bool can_undo(), can_redo(); std::string undo_label(), redo_label();
void undo(OpDone = {}), redo(OpDone = {});  // copy(undo=trash), move, rename, mkdir/mkfile(undo=trash), trash, link, chmod

struct TreeSize { uint64_t bytes = 0, files = 0, dirs = 0; };
CancelPtr tree_size(std::vector<std::string> paths, std::function<void(TreeSize, bool finished)> cb); // incremental

void core_shutdown();     // cancel work, join threads
}

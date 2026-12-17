#include "internal_ops.h"
#include <chrono>
#include <fcntl.h>
#include <set>
#include <sys/vfs.h>
#include <linux/magic.h>

namespace tk {
using namespace opsi;
CancelPtr tree_size(std::vector<std::string> paths, std::function<void(TreeSize, bool)> cb) {
  auto user = std::make_shared<Cancel>();
  spawn_bg([paths = std::move(paths), cb = std::make_shared<std::function<void(TreeSize, bool)>>(std::move(cb)), user](Cancel& down) mutable {
    struct Last { decltype(cb)& p; ~Last() { post([q = std::move(p)] {}); } } last_ref{cb};   // the callback dies on the ui thread
    TreeSize t; std::set<std::pair<uint64_t, uint64_t>> linked;
    auto last = std::chrono::steady_clock::now();
    auto stop = [&] { return user->flag || down.flag; };
    auto send = [&](bool fin) { post([cb, user, t, fin] { if (!user->flag && *cb) (*cb)(t, fin); }); };
    auto add = [&](const struct stat& st) {
      if (S_ISDIR(st.st_mode)) { t.dirs++; return; }
      t.files++;
      if (st.st_nlink < 2 || linked.insert({st.st_dev, st.st_ino}).second) t.bytes += uint64_t(st.st_size);
    };
    std::vector<std::string> stack;                       // paths, so that deep trees do not eat descriptors
    for (auto& p : paths) {
      struct stat st;
      if (stop()) return;
      if (lstat(p.c_str(), &st)) continue;
      add(st);
      if (S_ISDIR(st.st_mode)) stack.push_back(p);
    }
    while (!stack.empty()) {
      std::string dir = std::move(stack.back()); stack.pop_back();
      Fd d = open_dir_at(AT_FDCWD, dir);
      struct statfs fs; std::vector<std::string> names;
      if (!d || (fstatfs(d, &fs) == 0 && (fs.f_type == PROC_SUPER_MAGIC || fs.f_type == SYSFS_MAGIC))) continue;
      list_names(d, names);
      for (auto& n : names) {
        if (stop()) return;
        struct stat st;
        if (fstatat(d, n.c_str(), &st, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT)) continue;
        add(st);
        if (S_ISDIR(st.st_mode)) stack.push_back(join(dir, n));
        if (auto now = std::chrono::steady_clock::now(); now - last > std::chrono::milliseconds(120)) { last = now; send(false); }
      }
    }
    send(true);
  });
  return user;
}
}  // namespace tk

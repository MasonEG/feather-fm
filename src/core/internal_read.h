// Private to the read side of the core (post, listing, search, places, openers, util).
#pragma once
#include "core.h"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string_view>
#include <tuple>
#include <utility>

namespace tk {
void read_shutdown();  // cancels and joins every read-side thread; later requests are dropped

namespace rd {
bool quitting();

// Bounded worker pools. path is only used to find out which network mount a job may hang on, so that
// one dead mount can never take more than two workers. A pool grows a little while its workers are stuck.
enum class Lane { Quick, Bulk };
void submit(Lane lane, std::string path, Fn job);
void pools_shutdown();
bool join_for(pthread_t t, int ms);  // false: still running, left detached

std::vector<std::string> net_mounts();  // mount points of network-like filesystems; reads only /proc
std::string net_mount_of(const std::string& path, const std::vector<std::string>& mounts);  // "" if local

// Inotify watch whose callback runs on the watch thread.
std::unique_ptr<Watch> watch_dir_raw(const std::string& path, Fn changed);
void watch_shutdown();

void gio_run(Fn f);              // run on the GIO thread, in order
void gio_after(int ms, Fn f);
void gio_shutdown();

// statx relative to dfd. False if the file vanished. dtype is dirent::d_type.
bool fill_entry(int dfd, const char* name, unsigned char dtype, Entry& e);
void warm_names(uint32_t uid, uint32_t gid);

uint32_t decode(const unsigned char*& p, const unsigned char* end);  // invalid byte b => 0x110000 + b
uint32_t lower(uint32_t c);
std::string fold(std::string_view s);                                // lower-cased utf-8, invalid bytes kept
std::string config_dir(), data_dir();
std::string errno_text(int e);

// A UI callback that worker threads carry around. It is invoked and destroyed on the UI thread only.
template <class... A>
struct Cb {
  std::shared_ptr<std::function<void(A...)>> p;
  Cb(std::function<void(A...)> f) : p(std::make_shared<std::function<void(A...)>>(std::move(f))) {}
  void once(const CancelPtr& c, A... a) const {
    post([p = p, c, t = std::make_tuple(std::move(a)...)]() mutable {
      auto f = std::move(*p);
      *p = nullptr;
      if (f && !(c && c->flag) && !quitting()) std::apply(f, std::move(t));
    });
  }
  void many(const CancelPtr& c, A... a) const {
    post([p = p, c, t = std::make_tuple(std::move(a)...)]() mutable {
      if (*p && !(c && c->flag) && !quitting()) std::apply(*p, std::move(t));
    });
  }
  void drop() const { post([p = p] { *p = nullptr; }); }
};
// For the few places that need an answer before they can draw (menus): runs job on a worker and waits at
// most ms for it, so a dead mount costs one short pause. A default T means it was too slow.
template <class T, class F>
T wait_for(const std::string& path, int ms, F job) {
  struct S { std::mutex m; std::condition_variable cv; bool done = false; T v{}; };
  auto s = std::make_shared<S>();
  submit(Lane::Quick, path, [s, job] { T v = job(); std::lock_guard l(s->m); s->v = std::move(v); s->done = true; s->cv.notify_one(); });
  std::unique_lock l(s->m);
  return s->cv.wait_for(l, std::chrono::milliseconds(ms), [&] { return s->done; }) ? std::move(s->v) : T{};
}
}  // namespace rd
}  // namespace tk

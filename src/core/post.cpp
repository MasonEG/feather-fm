// UI poster and the worker pools.
#include "internal_read.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <fstream>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <time.h>

namespace tk {
namespace {
std::mutex& poster_mutex() { static auto* m = new std::mutex; return *m; }
std::shared_ptr<std::function<void(Fn)>>& poster() {
  static auto* p = new std::shared_ptr<std::function<void(Fn)>>;
  return *p;
}
std::atomic<bool> g_quit{false};
}  // namespace

void set_poster(std::function<void(Fn)> p) {
  auto n = p ? std::make_shared<std::function<void(Fn)>>(std::move(p)) : nullptr;
  std::lock_guard l(poster_mutex());
  poster().swap(n);
}

void post(Fn f) {
  std::shared_ptr<std::function<void(Fn)>> p;
  {
    std::lock_guard l(poster_mutex());
    p = poster();
  }
  if (p && f) (*p)(std::move(f));
}

void read_shutdown() {
  if (g_quit.exchange(true)) return;
  rd::watch_shutdown();
  rd::gio_shutdown();
  rd::pools_shutdown();
}

namespace rd {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool quitting() { return g_quit.load(std::memory_order_relaxed); }

bool join_for(pthread_t t, int ms) {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
  if (pthread_timedjoin_np(t, nullptr, &ts) == 0) return true;
  pthread_detach(t);  // stuck in the kernel on a dead mount: nothing can stop it
  return false;
}

std::vector<std::string> net_mounts() {
  static auto* m = new std::mutex;
  static auto* cached = new std::vector<std::string>;
  static Clock::time_point at{};
  std::lock_guard l(*m);
  if (at != Clock::time_point{} && Clock::now() - at < 500ms) return *cached;
  cached->clear();
  std::ifstream in("/proc/self/mountinfo");
  std::string line;
  while (std::getline(in, line)) {
    size_t sep = line.find(" - ");
    if (sep == std::string::npos) continue;
    std::string type = line.substr(sep + 3, line.find(' ', sep + 3) - sep - 3);
    static const char* const net[] = {"nfs", "nfs4", "cifs", "smb3", "smbfs", "ncpfs", "afs", "9p", "ceph",
                                      "glusterfs", "davfs", "autofs", "coda", "lustre", "fuse"};
    bool is_net = type.rfind("fuse.", 0) == 0;
    for (auto n : net) is_net |= type == n;
    if (!is_net) continue;
    std::istringstream ss(line);
    std::string f, path;
    for (int i = 0; i < 5; i++) ss >> f;
    for (size_t i = 0; i < f.size(); i++) {  // \040 style escapes
      if (f[i] == '\\' && i + 3 < f.size()) {
        path += char((f[i + 1] - '0') * 64 + (f[i + 2] - '0') * 8 + (f[i + 3] - '0'));
        i += 3;
      } else path += f[i];
    }
    cached->push_back(path);
  }
  at = Clock::now();
  return *cached;
}

std::string net_mount_of(const std::string& path, const std::vector<std::string>& mounts) {
  std::string best;
  for (auto& m : mounts)
    if (m.size() > best.size() && path.compare(0, m.size(), m) == 0 &&
        (path.size() == m.size() || path[m.size()] == '/'))
      best = m;
  return best;
}

namespace {
struct Job {
  std::string path, key;
  bool keyed = false;
  Fn run;
  Clock::time_point queued;
};

struct Pool {
  size_t base, cap;
  std::deque<Job> q;
  std::vector<pthread_t> threads;
  size_t idle = 0;
  std::condition_variable cv;
  std::map<std::string, int> busy;             // per network mount
  std::map<std::string, std::deque<Job>> parked;
  Pool(size_t b, size_t c) : base(b), cap(c) {}
};

struct Pools {
  std::mutex m;
  Pool quick{3, 12}, bulk{2, 5};
  std::condition_variable sup_cv;
  pthread_t sup{};
  bool sup_started = false, stop = false;
};
Pools& pools() { static auto* p = new Pools; return *p; }

constexpr int kPerMount = 2;

void* worker(void* arg) {
  Pool& p = *static_cast<Pool*>(arg);
  Pools& g = pools();
  std::unique_lock l(g.m);
  while (!g.stop) {
    if (p.q.empty()) {
      p.idle++;
      bool got = p.cv.wait_for(l, 5s, [&] { return g.stop || !p.q.empty(); });
      p.idle--;
      if (!got && p.threads.size() > p.base) {  // surplus worker
        std::erase_if(p.threads, [](pthread_t t) { return pthread_equal(t, pthread_self()); });
        pthread_detach(pthread_self());
        return nullptr;
      }
      continue;
    }
    Job j = std::move(p.q.front());
    p.q.pop_front();
    if (!j.keyed) {
      l.unlock();
      j.key = net_mount_of(j.path, net_mounts());
      j.keyed = true;
      l.lock();
    }
    if (!j.key.empty()) {
      if (p.busy[j.key] >= kPerMount) {
        auto& park = p.parked[j.key];
        park.push_back(std::move(j));
        continue;
      }
      p.busy[j.key]++;
    }
    l.unlock();
    try {
      j.run();
    } catch (const std::exception& e) {
      std::fprintf(stderr, "feather-fs: worker: %s\n", e.what());
    }
    j.run = nullptr;
    l.lock();
    if (!j.key.empty()) {
      if (--p.busy[j.key] == 0) p.busy.erase(j.key);
      auto it = p.parked.find(j.key);
      if (it != p.parked.end()) {
        p.q.push_front(std::move(it->second.front()));
        it->second.pop_front();
        if (it->second.empty()) p.parked.erase(it);
      }
    }
  }
  return nullptr;
}

void spawn(Pool& p) {  // locked
  pthread_t t;
  if (pthread_create(&t, nullptr, worker, &p) == 0) p.threads.push_back(t);
}

// Adds a worker when a job has waited too long because the others are stuck.
void* supervisor(void*) {
  Pools& g = pools();
  std::unique_lock l(g.m);
  while (!g.stop) {
    if (g.quick.q.empty() && g.bulk.q.empty()) {
      g.sup_cv.wait(l);
      continue;
    }
    g.sup_cv.wait_for(l, 100ms);
    for (Pool* p : {&g.quick, &g.bulk})
      if (!g.stop && !p->q.empty() && !p->idle && p->threads.size() < p->cap &&
          Clock::now() - p->q.front().queued > 250ms)
        spawn(*p);
  }
  return nullptr;
}
}  // namespace

void submit(Lane lane, std::string path, Fn run) {
  Pools& g = pools();
  Pool& p = lane == Lane::Quick ? g.quick : g.bulk;
  std::lock_guard l(g.m);
  if (g.stop || quitting()) return;
  if (!g.sup_started) g.sup_started = pthread_create(&g.sup, nullptr, supervisor, nullptr) == 0;
  p.q.push_back({std::move(path), {}, false, std::move(run), Clock::now()});
  if (p.idle < p.q.size() && p.threads.size() < p.base) spawn(p);
  p.cv.notify_one();
  if (p.idle < p.q.size()) g.sup_cv.notify_one();
}

void pools_shutdown() {
  Pools& g = pools();
  std::vector<pthread_t> ts;
  std::deque<Job> dropped;
  {
    std::lock_guard l(g.m);
    g.stop = true;
    for (Pool* p : {&g.quick, &g.bulk}) {
      ts.insert(ts.end(), p->threads.begin(), p->threads.end());
      p->threads.clear();
      for (auto& j : p->q) dropped.push_back(std::move(j));
      p->q.clear();
      for (auto& [k, v] : p->parked)
        for (auto& j : v) dropped.push_back(std::move(j));
      p->parked.clear();
      p->cv.notify_all();
    }
    if (g.sup_started) ts.push_back(g.sup), g.sup_started = false;
    g.sup_cv.notify_all();
  }
  auto deadline = Clock::now() + 2s;
  for (auto t : ts) {
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    join_for(t, int(std::max<long long>(left, 1)));
  }
}
}  // namespace rd
}  // namespace tk

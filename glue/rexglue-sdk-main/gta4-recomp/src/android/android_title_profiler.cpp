// Title thread profiler (gta4_title_profiler, Debug Log runs): what the game's
// main loop thread (the one that waits for frame slots, runs the draw lists
// and captures) does in the frames that make the 1% lows.
//
// Run 32: the slow frames are the title thread itself (45-120 ms of CPU in one
// frame, the render thread waiting on it), in cool and hot minutes alike. The
// recompiled code sets ctx.lr before every guest call, so a sampler thread
// reading the title thread's ctx.lr about once a millisecond sees the guest
// call site the thread is under (host hooks such as the capture count against
// the guest call that entered them). Each sample is weighted by the run time
// the thread got since the last one (/proc schedstat), so waiting costs
// nothing. A frame over gta4_title_profiler_long_ms logs its top call sites;
// every 10 s the average frame's top sites are logged to compare with.
#include "android/android_title_profiler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>

#include <rex/cvar.h>
#include <rex/system/thread_state.h>

#include "gta4_gpu_pass_context.h"

extern std::atomic<uint64_t> g_repeated_texture_binds;

REXCVAR_DEFINE_BOOL(gta4_title_profiler, false, "GTA IV/Performance",
                    "Sample the game's main loop thread (~1 kHz, on a little core) and log the "
                    "guest call sites its slow frames spend their time in (Debug Log runs)");
REXCVAR_DEFINE_UINT32(gta4_title_profiler_long_ms, 45, "GTA IV/Performance",
                      "Title thread CPU time in one frame (ms) that counts as a slow frame for "
                      "gta4_title_profiler")
    .range(20, 500);

namespace gta4::android {
namespace {

std::atomic<PPCContext*> g_title_context{nullptr};
std::atomic<int> g_title_tid{0};
std::atomic<uint32_t> g_title_frame{0};

int64_t NowNs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

// The thread's total run time (ns), from an open /proc/.../schedstat.
int64_t RunNs(int fd) {
  char buffer[96];
  const ssize_t length = pread(fd, buffer, sizeof(buffer) - 1, 0);
  if (length <= 0) return -1;
  buffer[length] = 0;
  return int64_t(std::strtoll(buffer, nullptr, 10));
}

using Sites = std::unordered_map<uint32_t, int64_t>;  // guest lr -> run ns

// Every thread's run time (ns, from schedstat) and name: which threads are
// busy besides the title thread (the update thread, the render worker, the
// recorder), so the next limit after the title thread is known.
struct ThreadTime { int64_t run = 0; std::string name; };
std::unordered_map<int, ThreadTime> ReadThreadTimes() {
  std::unordered_map<int, ThreadTime> times;
  DIR* tasks = opendir("/proc/self/task");
  if (!tasks) return times;
  while (dirent* entry = readdir(tasks)) {
    const int tid = std::atoi(entry->d_name);
    if (tid <= 0) continue;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    ThreadTime time;
    time.run = RunNs(fd);
    close(fd);
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    const int name_fd = open(path, O_RDONLY | O_CLOEXEC);
    if (name_fd >= 0) {
      char name[32] = {};
      const ssize_t length = read(name_fd, name, sizeof(name) - 1);
      close(name_fd);
      if (length > 0) {
        name[length] = 0;
        if (name[length - 1] == 10) name[length - 1] = 0;  // the trailing newline
        time.name = name;
      }
    }
    if (time.run >= 0) times.emplace(tid, std::move(time));
  }
  closedir(tasks);
  return times;
}

std::string BusyThreads(std::unordered_map<int, ThreadTime>& last, double frames) {
  auto now = ReadThreadTimes();
  std::vector<std::pair<int64_t, int>> busy;
  for (const auto& [tid, time] : now) {
    const auto before = last.find(tid);
    if (before == last.end() || time.run < before->second.run) continue;
    busy.emplace_back(time.run - before->second.run, tid);
  }
  std::sort(busy.rbegin(), busy.rend());
  std::string line;
  char item[80];
  for (size_t index = 0; index < busy.size() && index < 8; ++index) {
    std::snprintf(item, sizeof(item), " %s:%d=%.1f", now[busy[index].second].name.c_str(),
                  busy[index].second, double(busy[index].first) / 1e6 / frames);
    line += item;
  }
  last = std::move(now);
  return line;
}

std::string Top(const Sites& sites, double divide, size_t count) {
  std::vector<std::pair<int64_t, uint32_t>> sorted;
  sorted.reserve(sites.size());
  for (const auto& [site, ns] : sites) sorted.emplace_back(ns, site);
  std::sort(sorted.rbegin(), sorted.rend());
  if (sorted.size() > count) sorted.resize(count);
  std::string line;
  char item[48];
  for (const auto& [ns, site] : sorted) {
    std::snprintf(item, sizeof(item), " %08X=%.1f", site, double(ns) / 1e6 / divide);
    line += item;
  }
  return line;
}

void SamplerLoop() {
  // Off the big cores: the title thread and the renderer need them.
  cpu_set_t little;
  CPU_ZERO(&little);
  for (int cpu = 0; cpu < 4; ++cpu) CPU_SET(cpu, &little);
  sched_setaffinity(0, sizeof(little), &little);

  int fd = -1, fd_tid = 0;
  int64_t last_run = -1;
  uint32_t frame = 0;
  int64_t frame_run = 0, frame_begin = NowNs();
  Sites frame_sites, normal_sites;
  std::unordered_map<int, ThreadTime> thread_times = ReadThreadTimes();
  uint64_t normal_frames = 0, long_frames = 0;
  int64_t normal_run = 0, window_begin = NowNs();
  for (;;) {
    if (!REXCVAR_GET(gta4_title_profiler)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      continue;
    }
    const timespec delay{0, 1'000'000};
    nanosleep(&delay, nullptr);
    PPCContext* context = g_title_context.load(std::memory_order_acquire);
    const int tid = g_title_tid.load(std::memory_order_relaxed);
    if (!context || !tid) continue;
    if (fd_tid != tid) {
      if (fd >= 0) close(fd);
      char path[64];
      std::snprintf(path, sizeof(path), "/proc/self/task/%d/schedstat", tid);
      fd = open(path, O_RDONLY | O_CLOEXEC);
      fd_tid = tid;
      last_run = -1;
      if (fd < 0) {
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "gta4-title-profile: cannot read %s", path);
        continue;
      }
    }
    const int64_t run = RunNs(fd);
    const uint32_t site = uint32_t(__atomic_load_n(&context->lr, __ATOMIC_RELAXED));
    if (run >= 0 && last_run >= 0 && run > last_run) {
      const int64_t delta = run - last_run;
      frame_sites[site] += delta;
      frame_run += delta;
    }
    last_run = run;

    const uint32_t current = g_title_frame.load(std::memory_order_relaxed);
    if (current == frame) continue;
    // A frame ended (the samples since then count to the next one: at most
    // a millisecond off).
    frame = current;
    const int64_t now = NowNs();
    const double run_ms = double(frame_run) / 1e6;
    if (run_ms >= double(REXCVAR_GET(gta4_title_profiler_long_ms))) {
      ++long_frames;
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "gta4-title-profile: slow frame=%u cpu=%.1fms wall=%.1fms top ms:%s",
                          frame, run_ms, double(now - frame_begin) / 1e6, Top(frame_sites, 1.0, 14).c_str());
    } else {
      ++normal_frames;
      normal_run += frame_run;
      for (const auto& [s, ns] : frame_sites) normal_sites[s] += ns;
    }
    frame_sites.clear();
    frame_run = 0;
    frame_begin = now;
    if (now - window_begin >= 10'000'000'000ll && normal_frames) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "gta4-title-profile: threads cpu ms/frame:%s",
                          BusyThreads(thread_times, double(normal_frames + long_frames)).c_str());
      {
        const double frames = double(normal_frames + long_frames);
        __android_log_print(
            ANDROID_LOG_WARN, "LibertyRecomp",
            "gta4-title-profile: submit batches/frame=%.1f batched commands/frame=%.1f "
            "repeated texture binds skipped/frame=%.1f",
            double(gta4::gpu_pass::batches_sent.exchange(0)) / frames,
            double(gta4::gpu_pass::batched_commands.exchange(0)) / frames,
            double(g_repeated_texture_binds.exchange(0)) / frames);
      }
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "gta4-title-profile: normal frames=%llu avg cpu=%.1fms slow frames=%llu "
                          "| top ms/frame:%s",
                          (unsigned long long)normal_frames,
                          double(normal_run) / 1e6 / double(normal_frames),
                          (unsigned long long)long_frames,
                          Top(normal_sites, double(normal_frames), 20).c_str());
      normal_sites.clear();
      normal_frames = long_frames = 0;
      normal_run = 0;
      window_begin = now;
    }
  }
}

}  // namespace

void TitleProfilerFrame() noexcept {
  if (!g_title_context.load(std::memory_order_relaxed)) {
    if (auto* state = rex::runtime::ThreadState::Get()) {
      g_title_tid.store(int(gettid()), std::memory_order_relaxed);
      g_title_context.store(state->context(), std::memory_order_release);
      std::thread(SamplerLoop).detach();
    }
  }
  g_title_frame.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace gta4::android

// Keeps the busiest threads of the process on dedicated big cores.
//
// Six threads carry the frame (guest render thread, recorder, command worker,
// and three lighter ones) and the scheduler moves them freely: the guest
// render thread was seen on a little core while the prime core idled, and the
// recorder spent ~30% of each frame off-CPU. Every two seconds this ranks the
// process's threads by CPU time over the last interval, gives the top ones a
// big core each (fastest first) and confines every other thread to the
// remaining cores. Threads are re-ranked continuously, so roles that move
// between threads (loading, cutscenes) follow.
//
// Audio threads (named audio threads, AAudio's realtime callback) are never
// confined: on the leftover cores they compete with streaming and loading,
// and the little cores alone cannot decode XMA through a load spike.
//
// gta4_frame_thread_group (the rework, docs/TODO.md "Thread pinning rework"):
// the N busiest threads (the game render thread, the recorder, the render
// worker, the game's main thread, ...) share the big cores as a group: every
// core faster than the slowest cluster (Dimensity 8300: cores 4-7, the A715s),
// never one core alone. A lone prime core is the worst placement: Android
// parks it when idle and a thread allowed only there waits for it (the Dark
// Souls II recomp measured 50-65 ms stalls). Every other thread, audio
// included, keeps every core. Checked once a second: the group follows the
// busiest threads, and a grouped thread whose mask Android reset (moving the
// app between cpusets resets every thread to all cores) is pinned again and
// counted (thread-pinning: ... resets=). When on, it replaces
// gta4_thread_pinning.
#include <dirent.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <android/log.h>

#include <rex/cvar.h>

REXCVAR_DEFINE_UINT32(gta4_thread_pinning, 0, "GTA IV/Performance",
                      "Give the N busiest threads a big core each and keep the others off them "
                      "(0 = leave scheduling to Android)")
    .range(0, 4);
REXCVAR_DEFINE_UINT32(gta4_frame_thread_group, 0, "GTA IV/Performance",
                      "Keep the N busiest threads on the big cores as a group, re-pinned every "
                      "second (0 = off; replaces gta4_thread_pinning when on)")
    .range(0, 6);

namespace {

struct ThreadStat {
  uint64_t ticks = 0;
  bool audio = false;  // high priority or realtime: left on every core
};

ThreadStat ReadThreadStat(pid_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
  FILE* file = std::fopen(path, "r");
  if (!file) return {};
  char buffer[512];
  const size_t length = std::fread(buffer, 1, sizeof(buffer) - 1, file);
  std::fclose(file);
  buffer[length] = 0;
  // Fields after the parenthesized name: state is field 3, utime 14, stime 15.
  const char* p = std::strrchr(buffer, ')');
  if (!p) return {};
  // Field 19 is nice, 41 the scheduling policy (1 FIFO, 2 RR).
  unsigned long long utime = 0, stime = 0;
  long nice = 0, policy = 0;
  int field = 2;
  for (const char* c = p + 1; *c && field < 41; ++c) {
    if (*c == ' ') {
      ++field;
      if (field == 14) utime = std::strtoull(c + 1, nullptr, 10);
      if (field == 15) stime = std::strtoull(c + 1, nullptr, 10);
      if (field == 19) nice = std::strtol(c + 1, nullptr, 10);
      if (field == 41) policy = std::strtol(c + 1, nullptr, 10);
    }
  }
  // Audio by name, as the CPU boost session does (android_performance_hint.cpp):
  // the guest's own threads (XThread...) can run at nice -16 too, and a
  // priority rule took the game render thread for an audio thread, so the
  // frame-thread group never held it (run 23: only the render worker,
  // recorder and streaming threads were grouped). Realtime threads (AAudio's
  // callback) stay audio.
  const char* name_begin = std::strchr(buffer, '(');
  const std::string_view name =
      name_begin && name_begin < p ? std::string_view(name_begin + 1, size_t(p - name_begin - 1))
                                   : std::string_view();
  const bool audio_name = name.rfind("Audio Worker", 0) == 0 || name.rfind("XMA Decoder", 0) == 0 ||
                          name.rfind("SDLAudioPump", 0) == 0 || name.rfind("AudioTrack", 0) == 0;
  (void)nice;
  return {utime + stime, audio_name || policy == 1 || policy == 2};
}

std::vector<int> CoresByMaxFrequency() {
  std::vector<std::pair<long, int>> cores;
  const long count = sysconf(_SC_NPROCESSORS_CONF);
  for (int cpu = 0; cpu < count && cpu < CPU_SETSIZE; ++cpu) {
    char path[96];
    std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    long frequency = 0;
    if (FILE* file = std::fopen(path, "r")) {
      if (std::fscanf(file, "%ld", &frequency) != 1) frequency = 0;
      std::fclose(file);
    }
    cores.emplace_back(frequency, cpu);
  }
  std::stable_sort(cores.begin(), cores.end(),
                   [](const auto& a, const auto& b) { return a.first > b.first; });
  std::vector<int> result;
  for (const auto& [frequency, cpu] : cores) result.push_back(cpu);
  return result;
}

void SetAffinity(pid_t tid, const cpu_set_t& set) {
  syscall(__NR_sched_setaffinity, tid, sizeof(set), &set);
}

bool GetAffinity(pid_t tid, cpu_set_t& set) {
  CPU_ZERO(&set);
  return syscall(__NR_sched_getaffinity, tid, sizeof(set), &set) > 0;
}

long MaxFrequency(int cpu) {
  char path[96];
  std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
  long frequency = 0;
  if (FILE* file = std::fopen(path, "r")) {
    if (std::fscanf(file, "%ld", &frequency) != 1) frequency = 0;
    std::fclose(file);
  }
  return frequency;
}

std::string ThreadName(pid_t tid) {
  char path[64];
  std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
  char name[32] = {};
  if (FILE* file = std::fopen(path, "r")) {
    if (std::fgets(name, sizeof(name), file)) name[std::strcspn(name, "\n")] = 0;
    std::fclose(file);
  }
  return name[0] ? std::string(name) : std::string("?");
}

// gta4_frame_thread_group: the N busiest non-audio threads on the big cores.
class FrameThreadGroup {
 public:
  explicit FrameThreadGroup(const std::vector<int>& cores) {
    CPU_ZERO(&all_);
    CPU_ZERO(&big_);
    long slowest = 0;
    for (int cpu : cores) {
      CPU_SET(cpu, &all_);
      const long frequency = MaxFrequency(cpu);
      if (frequency > 0 && (!slowest || frequency < slowest)) slowest = frequency;
    }
    for (int cpu : cores) {
      if (MaxFrequency(cpu) > slowest) {
        CPU_SET(cpu, &big_);
        ++big_count_;
      }
    }
    usable_ = big_count_ >= 2 && big_count_ < int(cores.size());
  }

  // usage: (CPU ticks over the last second, tid), busiest first.
  void Apply(uint32_t size, const std::vector<std::pair<uint64_t, pid_t>>& usage) {
    if (!usable_) {
      if (size && !warned_) {
        warned_ = true;
        __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                            "thread-pinning: group off, no separate big cores (%d)", big_count_);
      }
      return;
    }
    std::vector<pid_t> group;
    // At least 10 ticks (10% of a core) in the last second.
    for (const auto& entry : usage) {
      if (group.size() >= size || entry.first < 10) break;
      group.push_back(entry.second);
    }
    for (pid_t tid : members_) {
      if (std::find(group.begin(), group.end(), tid) == group.end()) SetAffinity(tid, all_);
    }
    for (pid_t tid : group) {
      cpu_set_t current;
      const bool member = std::find(members_.begin(), members_.end(), tid) != members_.end();
      if (GetAffinity(tid, current) && CPU_EQUAL(&current, &big_)) continue;
      if (member) ++resets_;  // Android put it back on every core
      SetAffinity(tid, big_);
    }
    std::vector<pid_t> sorted = group;
    std::sort(sorted.begin(), sorted.end());
    if (sorted != logged_group_) {
      logged_group_ = sorted;
      std::string names;
      for (pid_t tid : group) names += " " + ThreadName(tid) + ":" + std::to_string(tid);
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "thread-pinning: group of %zu on %d big cores, resets=%llu:%s",
                          group.size(), big_count_, (unsigned long long)resets_, names.c_str());
    }
    members_ = std::move(group);
  }

  // Back to every core (the setting was turned off).
  void Release() {
    for (pid_t tid : members_) SetAffinity(tid, all_);
    if (!members_.empty()) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp",
                          "thread-pinning: group released, resets=%llu",
                          (unsigned long long)resets_);
    }
    members_.clear();
    logged_group_.clear();
  }

 private:
  cpu_set_t all_, big_;
  int big_count_ = 0;
  bool usable_ = false, warned_ = false;
  uint64_t resets_ = 0;
  std::vector<pid_t> members_, logged_group_;
};

void PinningLoop() {
  const std::vector<int> cores = CoresByMaxFrequency();
  if (cores.size() < 6) return;
  const pid_t self = pid_t(syscall(__NR_gettid));
  FrameThreadGroup frame_group(cores);
  uint32_t group_applied = 0;
  std::unordered_map<pid_t, uint64_t> previous;
  uint32_t applied = 0;
  for (uint64_t tick = 1;; ++tick) {
    // Once a second for the group (so a reset mask is fixed quickly); the
    // older per-core pinning keeps its two-second period.
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const uint32_t group_size = std::min<uint32_t>(REXCVAR_GET(gta4_frame_thread_group), 6);
    if (!group_size && !group_applied && tick % 2 != 0) continue;
    const uint32_t pinned =
        group_size ? 0 : std::min<uint32_t>(REXCVAR_GET(gta4_thread_pinning), 4);
    std::vector<std::pair<uint64_t, pid_t>> usage;
    std::vector<pid_t> audio;
    std::unordered_map<pid_t, uint64_t> current;
    if (DIR* directory = opendir("/proc/self/task")) {
      while (dirent* entry = readdir(directory)) {
        const pid_t tid = pid_t(std::atoi(entry->d_name));
        if (tid <= 0 || tid == self) continue;
        const ThreadStat stat = ReadThreadStat(tid);
        const uint64_t ticks = stat.ticks;
        current[tid] = ticks;
        if (stat.audio) {
          audio.push_back(tid);
          continue;
        }
        const auto old = previous.find(tid);
        usage.emplace_back(old != previous.end() && ticks >= old->second ? ticks - old->second : 0,
                           tid);
      }
      closedir(directory);
    }
    previous.swap(current);
    std::sort(usage.rbegin(), usage.rend());
    if (group_size) {
      if (applied) {  // the per-core pinning was on: undo it first
        cpu_set_t all;
        CPU_ZERO(&all);
        for (int cpu : cores) CPU_SET(cpu, &all);
        for (const auto& entry : usage) SetAffinity(entry.second, all);
        applied = 0;
      }
      frame_group.Apply(group_size, usage);
      group_applied = group_size;
      continue;
    }
    if (group_applied) {
      frame_group.Release();
      group_applied = 0;
    }
    if (!pinned && !applied) continue;
    cpu_set_t rest;
    CPU_ZERO(&rest);
    for (size_t i = pinned; i < cores.size(); ++i) CPU_SET(cores[i], &rest);
    for (size_t i = 0; i < usage.size(); ++i) {
      cpu_set_t set;
      CPU_ZERO(&set);
      if (!pinned) {
        for (int cpu : cores) CPU_SET(cpu, &set);
      } else if (i < pinned) {
        CPU_SET(cores[i], &set);
      } else {
        set = rest;
      }
      SetAffinity(usage[i].second, set);
    }
    cpu_set_t all;
    CPU_ZERO(&all);
    for (int cpu : cores) CPU_SET(cpu, &all);
    for (pid_t tid : audio) SetAffinity(tid, all);
    if (pinned != applied) {
      __android_log_print(ANDROID_LOG_WARN, "LibertyRecomp", "thread-pinning: %u threads on cores %d,%d,%d",
                          pinned, cores[0], cores[1], cores[2]);
    }
    applied = pinned;
  }
}

const bool g_pinning_started = [] {
  std::thread(PinningLoop).detach();
  return true;
}();

}  // namespace

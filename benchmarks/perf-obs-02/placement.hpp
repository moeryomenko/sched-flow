#pragma once

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <dirent.h>
#include <memory>
#include <ostream>
#include <sched.h>
#include <string_view>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace perf_placement {
struct thread {
  int tid{};
  std::vector<int> cpus;
  bool operator==(const thread &) const = default;
};

struct snapshot {
  bool available{};
  int caller_cpu{-1};
  int caller_tid{-1};
  std::vector<thread> threads;
};

inline auto only_allowed_cpu() noexcept -> int {
  cpu_set_t mask;
  CPU_ZERO(&mask);
  if (::sched_getaffinity(0, sizeof(mask), &mask) != 0 || CPU_COUNT(&mask) != 1)
    return -1;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
    if (CPU_ISSET(cpu, &mask))
      return cpu;
  return -1;
}

inline auto capture() -> snapshot {
  snapshot result;

  result.caller_cpu = ::sched_getcpu();
  result.caller_tid = static_cast<int>(::syscall(SYS_gettid));
  const std::unique_ptr<DIR, decltype(&closedir)> directory(
      ::opendir("/proc/self/task"), &closedir);
  if (!directory || result.caller_cpu < 0 || result.caller_tid <= 0)
    return result;

  result.available = true;
  for (;;) {
    errno = 0;
    auto *entry = ::readdir(directory.get());
    if (entry == nullptr) {
      if (errno != 0)
        result.available = false;
      break;
    }
    const std::string_view name(entry->d_name);

    int tid{};

    const auto [end, error] =
        std::from_chars(name.data(), name.data() + name.size(), tid);
    if (error != std::errc{} || end != name.data() + name.size() || tid <= 0)
      continue;

    cpu_set_t mask;
    CPU_ZERO(&mask);
    if (::sched_getaffinity(tid, sizeof(mask), &mask) != 0) {
      result.available = false;
      continue;
    }

    thread item{.tid = tid, .cpus = {}};
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
      if (CPU_ISSET(cpu, &mask))
        item.cpus.push_back(cpu);
    result.threads.push_back(std::move(item));
  }
  std::sort(result.threads.begin(), result.threads.end(),
            [](const thread &a, const thread &b) { return a.tid < b.tid; });
  if (result.threads.empty())
    result.available = false;

  return result;
}

inline auto matched(const snapshot &before, const snapshot &after,
                    int expected_cpu) noexcept -> bool {
  if (!before.available || !after.available ||
      before.caller_cpu != expected_cpu || after.caller_cpu != expected_cpu ||
      before.caller_tid != after.caller_tid || before.threads != after.threads)
    return false;

  if (std::none_of(
          before.threads.begin(), before.threads.end(),
          [&](const thread &item) { return item.tid == before.caller_tid; }))
    return false;

  return std::all_of(before.threads.begin(), before.threads.end(),
                     [expected_cpu](const thread &item) {
                       return item.cpus.size() == 1 &&
                              item.cpus[0] == expected_cpu;
                     });
}

inline void write_threads(std::ostream &out, const snapshot &state) {
  out << '[';

  for (std::size_t i = 0; i < state.threads.size(); ++i) {
    if (i != 0)
      out << ',';

    out << "{\"tid\":" << state.threads[i].tid << ",\"cpus\":[";
    for (std::size_t j = 0; j < state.threads[i].cpus.size(); ++j) {
      if (j != 0)
        out << ',';

      out << state.threads[i].cpus[j];
    }

    out << "]}";
  }

  out << ']';
}

inline void write(std::ostream &out, const snapshot &before,
                  const snapshot &after, int expected_cpu) {
  out << ",\"placement\":{\"status\":\""
      << (matched(before, after, expected_cpu) ? "matched_at_snapshots"
                                               : "invalid")
      << "\",\"expected_cpu\":" << expected_cpu
      << ",\"caller_cpu_before\":" << before.caller_cpu
      << ",\"caller_cpu_after\":" << after.caller_cpu << ",\"threads_before\":";

  write_threads(out, before);

  out << ",\"threads_after\":";

  write_threads(out, after);

  out << '}';
}
} // namespace perf_placement

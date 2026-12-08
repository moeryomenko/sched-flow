#pragma once

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <sys/resource.h>

namespace perf_measure {
inline auto process_cpu_ns() -> std::uint64_t {
  rusage usage{};
  if (::getrusage(RUSAGE_SELF, &usage) != 0)
    throw std::runtime_error("getrusage failed");
  const auto ns = [](timeval time) {
    return static_cast<std::uint64_t>(time.tv_sec) * 1'000'000'000ULL +
           static_cast<std::uint64_t>(time.tv_usec) * 1'000ULL;
  };

  return ns(usage.ru_utime) + ns(usage.ru_stime);
}

struct window {
  using clock = std::chrono::steady_clock;
  clock::time_point wall_start{};
  std::uint64_t cpu_start{};
  std::uint64_t execution_wall_ns{}, execution_cpu_ns{};
  std::uint64_t drain_wall_ns{}, drain_cpu_ns{};

  void begin() {
    cpu_start = process_cpu_ns();
    wall_start = clock::now();
  }
  void finish_execution() {
    const auto now = clock::now();

    execution_cpu_ns = process_cpu_ns() - cpu_start;
    execution_wall_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - wall_start)
            .count());
  }
  void finish_drain() {
    const auto now = clock::now();

    drain_cpu_ns = process_cpu_ns() - cpu_start;
    drain_wall_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - wall_start)
            .count());
  }
};
} // namespace perf_measure

#pragma once

#include "fixture.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <time.h>
#include <utility>
#include <vector>

namespace contention_fixture {
using clock_type = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;
inline constexpr auto worker_timeout = std::chrono::seconds{10};

inline auto number(std::string_view text, unsigned limit) -> unsigned {
  unsigned value{};

  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value == 0 ||
      value > limit)
    throw std::invalid_argument("argument outside benchmark bounds");

  return value;
}

inline auto process_cpu_time() -> std::optional<ns> {
  timespec timestamp{};
  if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &timestamp) != 0)
    return std::nullopt;
  return std::chrono::seconds{timestamp.tv_sec} + ns{timestamp.tv_nsec};
}

struct elapsed {
  ns wall;
  std::optional<ns> cpu;
  bool failed;
  std::vector<cpu_fixture::observations> placement;
  std::optional<std::uint64_t> voluntary_switches;
  std::optional<std::uint64_t> involuntary_switches;
};

inline auto worker_cpus(std::string_view text, unsigned expected)
    -> std::vector<int> {
  std::vector<int> cpus;
  cpus.reserve(expected);
  for (;;) {
    const auto comma = text.find(',');
    const auto field = text.substr(0, comma);

    int cpu{};
    const auto [end, error] =
        std::from_chars(field.data(), field.data() + field.size(), cpu);
    if (error != std::errc{} || end != field.data() + field.size() || cpu < 0 ||
        cpu >= CPU_SETSIZE)
      throw std::invalid_argument("invalid logical CPU ID");
    if (cpus.size() == expected)
      throw std::invalid_argument("supply one logical CPU per fixture thread");

    cpus.push_back(cpu);

    if (comma == std::string_view::npos)
      break;

    text.remove_prefix(comma + 1);
  }
  if (cpus.size() != expected)
    throw std::invalid_argument("supply one logical CPU per fixture thread");

  return cpus;
}

inline void write_placement(elapsed const &timing) {
  if (timing.placement.empty())
    return;

  std::cout << ",\"thread_placement\":[" << std::boolalpha;

  bool first = true;
  for (const auto &place : timing.placement) {
    if (!first)
      std::cout << ',';

    cpu_fixture::print(place);

    first = false;
  }

  std::cout << ']';
}

template <typename Execute>
auto run_workers(unsigned count, std::span<const int> cpus, Execute execute)
    -> elapsed {
  std::vector<std::exception_ptr> errors(count);

  std::vector<cpu_fixture::observations> placement(cpus.size());
  if (!cpus.empty() && cpus.size() != count)
    throw std::invalid_argument("invalid thread placement count");

  std::atomic_uint ready{};

  std::atomic_bool started{}, failed{};

  clock_type::time_point deadline;

  std::vector<std::jthread> workers;
  workers.reserve(count);
  try {
    for (unsigned id = 0; id < count; ++id) {
      workers.emplace_back([&, id] {
        try {
          if (!cpus.empty() && !placement[id].pin(cpus[id]))
            throw cpu_fixture::unsupported(
                "requested thread CPU cannot be pinned");
        } catch (...) {
          errors[id] = std::current_exception();

          failed.store(true, std::memory_order_relaxed);
        }

        ready.fetch_add(1, std::memory_order_release);
        ready.notify_one();

        started.wait(false, std::memory_order_acquire);

        if (failed.load(std::memory_order_relaxed))
          return;
        try {
          execute(id, failed, deadline);
          if (!cpus.empty()) {
            placement[id].sample();

            placement[id].verify(cpus[id]);
            if (!placement[id].verified || placement[id].migrations != 0)
              throw std::runtime_error("fixture thread placement changed");
          }
        } catch (...) {
          errors[id] = std::current_exception();

          failed.store(true, std::memory_order_relaxed);
        }
      });
    }
  } catch (...) {
    failed.store(true, std::memory_order_relaxed);

    started.store(true, std::memory_order_release);
    started.notify_all();

    throw;
  }

  for (auto observed = ready.load(std::memory_order_acquire); observed < count;
       observed = ready.load(std::memory_order_acquire))
    ready.wait(observed, std::memory_order_acquire);

  rusage before{}, after{};
  const bool usage_start = ::getrusage(RUSAGE_SELF, &before) == 0;
  const auto cpu_start = process_cpu_time();

  const auto start = clock_type::now();
  deadline = start + worker_timeout;

  started.store(true, std::memory_order_release);
  started.notify_all();

  for (auto &worker : workers)
    worker.join();

  const auto wall = std::chrono::duration_cast<ns>(clock_type::now() - start);

  const auto cpu_end = process_cpu_time();
  const bool usage_end = ::getrusage(RUSAGE_SELF, &after) == 0;
  for (const auto &error : errors)
    if (error)
      std::rethrow_exception(error);

  const auto switches = [&](long start,
                            long end) -> std::optional<std::uint64_t> {
    if (!usage_start || !usage_end || start < 0 || end < start)
      return std::nullopt;

    return static_cast<std::uint64_t>(end - start);
  };

  return {wall,
          cpu_start && cpu_end && *cpu_end >= *cpu_start
              ? std::optional<ns>{*cpu_end - *cpu_start}
              : std::nullopt,
          failed.load(std::memory_order_relaxed),
          std::move(placement),
          switches(before.ru_nvcsw, after.ru_nvcsw),
          switches(before.ru_nivcsw, after.ru_nivcsw)};
}
} // namespace contention_fixture

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cpuid.h>
#include <cstdint>
#include <immintrin.h>
#include <iostream>
#include <limits>
#include <numeric>
#include <sched.h>
#include <span>
#include <stdexcept>
#include <string>
#include <time.h>
#include <type_traits>
#include <vector>

namespace cpu_fixture {

using clock = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;
using tick = ns::rep;
using word = std::uint32_t;
constexpr auto max_chains = 8U;
constexpr auto max_window = 250'000'000LL;
constexpr auto unwritten = std::numeric_limits<word>::max();

struct unsupported : std::runtime_error {
  using std::runtime_error::runtime_error;
};

inline void require(bool valid, char const *message) {
  if (!valid)
    throw std::runtime_error(message);
}

inline auto since(clock::time_point origin) noexcept -> tick {
  return std::chrono::duration_cast<ns>(clock::now() - origin).count();
}

inline auto thread_cpu_time() noexcept -> tick {
  timespec time{};
  if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0)
    return -1;
  return time.tv_sec * 1'000'000'000LL + time.tv_nsec;
}

struct observations {
  int first{-1};
  int last{-1};
  unsigned samples{};
  unsigned migrations{};
  bool verified{};

  void sample() noexcept {
    const auto cpu = ::sched_getcpu();
    if (samples == 0)
      first = cpu;
    else if (last != cpu)
      ++migrations;

    last = cpu;
    ++samples;
    verified &= cpu >= 0;
  }

  auto pin(int cpu) noexcept -> bool {
    cpu_set_t before{}, requested{};
    CPU_ZERO(&requested);
    if (cpu < 0 || cpu >= CPU_SETSIZE ||
        ::sched_getaffinity(0, sizeof(before), &before) != 0 ||
        !CPU_ISSET(cpu, &before))
      return false;
    CPU_SET(cpu, &requested);
    verified = ::sched_setaffinity(0, sizeof(requested), &requested) == 0;

    sample();
    verify(cpu);

    return verified;
  }

  void verify(int cpu) noexcept {
    cpu_set_t effective{};
    verified &= ::sched_getaffinity(0, sizeof(effective), &effective) == 0 &&
                CPU_COUNT(&effective) == 1 && CPU_ISSET(cpu, &effective) &&
                last == cpu;
  }
};

inline void print(observations const &place) {
  std::cout << "{\"initial_cpu\":" << place.first
            << ",\"final_cpu\":" << place.last
            << ",\"samples\":" << place.samples
            << ",\"observed_migrations\":" << place.migrations
            << ",\"affinity_verified\":" << place.verified << '}';
}

inline void advance(std::span<word const> next, word &position,
                    std::size_t hops) noexcept {
  for (std::size_t hop = 0; hop != hops; ++hop)
    position = next[position];
}

struct cycle {
  struct parameters {
    std::size_t elements;
    word seed;
  };
  std::vector<word> next;
  std::vector<word> order;
  std::uint64_t hash = 14695981039346656037ULL;

  explicit cycle(parameters input)
      : next(input.elements), order(input.elements) {
    auto seed = input.seed;

    std::iota(order.begin(), order.end(), word{0});
    // Fixed LCG + Fisher–Yates means the table does not depend on the
    // standard library's shuffle/bounded-distribution implementation.
    for (auto count = order.size(); count > 1; --count) {
      seed = seed * 1664525U + 1013904223U;
      std::swap(order[count - 1], order[seed % count]);
    }
    for (std::size_t index = 0; index != order.size(); ++index)
      next[order[index]] = order[(index + 1) % order.size()];

    // Following the actual graph must visit the entire permutation in order
    // exactly once and then close. Hash words in traversal order.
    auto cursor = order.front();
    for (const auto vertex : order) {
      require(cursor == vertex, "successor graph is not the expected cycle");
      hash = (hash ^ cursor) * 1099511628211ULL;
      cursor = next[cursor];
    }

    require(cursor == order.front(), "successor cycle did not close");
  }
};

template <typename T>
auto prepare_cache(std::span<T> table, bool cold, std::size_t line_bytes)
    -> std::uint64_t {
  if (cold) {
    unsigned eax{}, ebx{}, ecx{}, edx{};
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx) || !(edx & (1U << 19U)) ||
        std::size_t{8} * ((ebx >> 8U) & 0xFFU) != line_bytes)
      throw unsupported("cold preparation requires matching CLFLUSH support");
  }

  const auto stride = line_bytes / sizeof(word);
  const auto bits = [](T value) {
    if constexpr (std::is_floating_point_v<T>)
      return std::bit_cast<word>(value);
    else
      return value;
  };
  std::uint64_t sum{};
  for (std::size_t index = 0; index < table.size(); index += stride) {
    if (cold)
      _mm_clflush(&table[index]);
    else
      sum += bits(table[index]);
  }
  // The vector's first word need not start a cache line.
  if (cold) {
    _mm_clflush(&table.back());
    _mm_mfence();
  } else {
    sum += bits(table.back());
  }

  return sum;
}

} // namespace cpu_fixture

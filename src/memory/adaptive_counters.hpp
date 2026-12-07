#pragma once

#include <cstdint>

namespace sched_flow::memory::detail {
struct adaptive_counters {
  std::uint64_t attempts{};
  std::uint64_t misses{};
  std::uint64_t frees{};
  std::uint64_t overflows{};
};
} // namespace sched_flow::memory::detail

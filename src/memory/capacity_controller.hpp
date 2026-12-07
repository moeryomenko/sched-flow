#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace sched_flow::memory::detail {

// Normalized signals are integers in [0, 1000]; larger inputs are clamped.
struct capacity_sample {
  std::uint32_t refill = 0;
  std::uint32_t overflow = 0;
  std::uint32_t backlog = 0;
  std::uint32_t utilization = 0;
};

struct capacity_slot {
  std::size_t capacity = 0;
  std::size_t minimum = 0;
  std::size_t maximum = 0;
  std::uint32_t demand = 0;
  std::uint32_t residence = 0;
};

struct capacity_policy {
  bool enabled = false;
  std::size_t budget = 0;
  std::size_t step = 1;
  std::uint32_t minimum_residence = 2;
};

// Slots include workers and transfers in caller-defined stable order. Samples
// must match slots. The caller serializes access and owns all storage.
// Returns false without modifying state if the spans have different lengths.
bool propose_capacities(std::span<capacity_slot> slots,
                        std::span<const capacity_sample> samples,
                        capacity_policy policy, bool pressure) noexcept;

} // namespace sched_flow::memory::detail

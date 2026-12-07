#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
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

struct capacity_id {
  std::uint64_t id = 0;
  std::uint64_t generation = 0;
  auto operator<=>(capacity_id const &) const = default;
};

struct capacity_request {
  capacity_id worker;
  std::optional<capacity_id> core;
  std::size_t limit = 0;
  std::size_t weight = 1;
};

// Each scratch span must have at least one entry per request. Scratch may
// change on failure; output does not. Unknown cores form singleton groups.
struct capacity_target_entry {
  std::size_t index;
  std::size_t limit;
  std::size_t weight;
  std::size_t grant;
};

bool fair_capacity_targets(std::span<const capacity_request> requests,
                           std::size_t budget, std::uint64_t epoch,
                           std::span<std::size_t> output,
                           std::span<capacity_target_entry> workers,
                           std::span<capacity_target_entry> groups) noexcept;

inline constexpr std::uint32_t capacity_demand_scale = 1024;

struct adaptive_capacity_slot {
  std::size_t capacity = 0;
  std::size_t minimum = 0;
  std::size_t maximum = 0;
  std::size_t requested = 0;
  std::uint32_t demand = 0; // 0..1000 in units of 1/capacity_demand_scale
  std::uint32_t residence = 0;
};

struct adaptive_capacity_input {
  capacity_id worker;
  std::optional<capacity_id> core;
  std::size_t weight = 1;
  capacity_sample sample;
  bool sample_valid = false;
};

struct adaptive_capacity_scratch {
  std::span<capacity_request> requests;
  std::span<capacity_target_entry> workers;
  std::span<capacity_target_entry> groups;
  std::span<std::size_t> floors;
  std::span<std::size_t> shares;
};

// Proposes one epoch using the worker budget after transfer quota. The caller
// owns the spans and serializes access. Slot changes commit a policy proposal,
// never allocator credit; the publisher must still apply the ACK protocol.
// Scratch spans must be disjoint and have at least one entry per slot.
bool propose_adaptive_capacities(std::span<adaptive_capacity_slot> slots,
                                 std::span<const adaptive_capacity_input> input,
                                 capacity_policy policy, std::uint64_t epoch,
                                 bool pressure,
                                 adaptive_capacity_scratch scratch) noexcept;

} // namespace sched_flow::memory::detail

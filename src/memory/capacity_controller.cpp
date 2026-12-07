#include "capacity_controller.hpp"

#include <algorithm>
#include <bit>
#include <limits>

namespace sched_flow::memory::detail {
namespace {

// Compare fractions via Euclidean division without forming cross-products.
bool fraction_less(std::size_t lhs, std::size_t lhs_denominator,
                   std::size_t rhs, std::size_t rhs_denominator) noexcept {
  bool reversed = false;

  for (;;) {
    auto const lhs_whole = lhs / lhs_denominator;

    auto const rhs_whole = rhs / rhs_denominator;
    if (lhs_whole != rhs_whole)
      return reversed ? lhs_whole > rhs_whole : lhs_whole < rhs_whole;

    lhs %= lhs_denominator;

    rhs %= rhs_denominator;
    if (!lhs || !rhs)
      return reversed ? lhs > rhs : lhs < rhs;

    std::swap(lhs, lhs_denominator);

    std::swap(rhs, rhs_denominator);

    reversed = !reversed;
  }
}

// Compute floor(value * weight / total), with weight <= total. The quotient
// is bounded by the value. Modular additions avoid overflowing the remainder.
std::size_t proportional_share(std::size_t value, std::size_t weight,
                               std::size_t total) noexcept {
  if (weight == total)
    return value;
  if (value <= std::numeric_limits<std::size_t>::max() / weight)
    return value * weight / total;

  std::size_t quotient = 0;

  std::size_t remainder = 0;

  auto add = [&](std::size_t amount) {
    if (amount >= total - remainder) {
      remainder = amount - (total - remainder);
      ++quotient;
    } else {
      remainder += amount;
    }
  };
  for (auto bit = std::bit_floor(value); bit != 0; bit >>= 1) {
    quotient *= 2;

    add(remainder);
    if (value & bit)
      add(weight);
  }

  return quotient;
}

template <typename StableOrder>
void distribute(std::span<capacity_target_entry> entries, std::size_t budget,
                std::uint64_t epoch, StableOrder stable_order) noexcept {
  std::size_t weight = 0;
  for (auto const &entry : entries)
    weight += entry.weight;

  std::sort(entries.begin(), entries.end(), [](auto const &a, auto const &b) {
    return fraction_less(a.limit, a.weight, b.limit, b.weight);
  });

  auto active = entries;
  while (!active.empty() && !fraction_less(budget, weight, active.front().limit,
                                           active.front().weight)) {
    auto &entry = active.front();

    entry.grant = entry.limit;
    budget -= entry.limit;
    weight -= entry.weight;
    active = active.subspan(1);
  }
  if (active.empty())
    return;

  auto spare = budget;
  for (auto &entry : active) {
    entry.grant = proportional_share(budget, entry.weight, weight);
    spare -= entry.grant;
  }

  if (!spare)
    return;

  // Every active entry is strictly below its integral cap. Rounding leaves
  // fewer than active.size() bytes, so each entry receives at most one.
  std::sort(active.begin(), active.end(), stable_order);

  auto const start = static_cast<std::size_t>(epoch % active.size());
  for (auto &entry :
       active.subspan(start).first(std::min(spare, active.size() - start)))
    ++entry.grant;

  spare -= std::min(spare, active.size() - start);
  for (auto &entry : active.first(spare))
    ++entry.grant;
}

} // namespace

bool fair_capacity_targets(std::span<const capacity_request> requests,
                           std::size_t budget, std::uint64_t epoch,
                           std::span<std::size_t> output,
                           std::span<capacity_target_entry> workers,
                           std::span<capacity_target_entry> groups) noexcept {
  auto const size = requests.size();
  if (output.size() != size || workers.size() < size || groups.size() < size)
    return false;

  workers = workers.first(size);

  std::size_t total_weight = 0;

  for (std::size_t i = 0; i < size; ++i) {
    auto const &request = requests[i];

    if (!request.weight ||
        request.weight > std::numeric_limits<std::size_t>::max() - total_weight)
      return false;

    total_weight += request.weight;
    workers[i] = {i, request.limit, request.weight, 0};
  }

  auto worker_order = [&](auto const &a, auto const &b) {
    return requests[a.index].worker < requests[b.index].worker;
  };

  std::sort(workers.begin(), workers.end(), worker_order);
  if (std::adjacent_find(
          workers.begin(), workers.end(), [&](auto const &a, auto const &b) {
            return requests[a.index].worker == requests[b.index].worker;
          }) != workers.end())
    return false;

  // Stable worker order also provides deterministic ordering for unknown
  // singleton cores; using the ID as a secondary key avoids allocating sort.
  std::sort(workers.begin(), workers.end(), [&](auto const &a, auto const &b) {
    auto const &lhs = requests[a.index].core;
    auto const &rhs = requests[b.index].core;

    return lhs == rhs ? worker_order(a, b) : lhs < rhs;
  });

  std::size_t group_count = 0;

  for (std::size_t index = 0; index < size;) {
    auto const start = index;
    auto const &core = requests[workers[index].index].core;

    std::size_t limit = 0;
    do {
      limit += std::min(budget - limit, workers[index].limit);
      ++index;
    } while (core && index < size &&
             requests[workers[index].index].core == core);

    groups[group_count++] = {start, limit, 1, 0};
  }

  groups = groups.first(group_count);

  auto group_order = [](auto const &a, auto const &b) {
    return a.index < b.index;
  };

  distribute(groups, budget, epoch, group_order);

  std::sort(groups.begin(), groups.end(), group_order);
  for (std::size_t i = 0; i < group_count; ++i) {
    auto const &group = groups[i];
    auto const end = i + 1 == group_count ? size : groups[i + 1].index;

    auto members = workers.subspan(group.index, end - group.index);

    distribute(members, group.grant, epoch, worker_order);
    for (auto const &entry : members)
      output[entry.index] = entry.grant;
  }

  return true;
}

bool propose_adaptive_capacities(std::span<adaptive_capacity_slot> slots,
                                 std::span<const adaptive_capacity_input> input,
                                 capacity_policy policy, std::uint64_t epoch,
                                 bool pressure,
                                 adaptive_capacity_scratch scratch) noexcept {
  auto const size = slots.size();
  if (!policy.enabled || input.size() != size ||
      scratch.requests.size() < size || scratch.floors.size() < size ||
      scratch.shares.size() < size)
    return false;

  auto requests = scratch.requests.first(size);
  auto floors = scratch.floors.first(size);

  auto shares = scratch.shares.first(size);
  for (std::size_t i = 0; i < size; ++i) {
    requests[i] = {input[i].worker, input[i].core,
                   std::min(slots[i].minimum, slots[i].maximum),
                   input[i].weight};
  }

  auto solve = [&](std::size_t budget, std::span<std::size_t> output) {
    return fair_capacity_targets(requests, budget, epoch, output,
                                 scratch.workers, scratch.groups);
  };
  if (!solve(policy.budget, floors))
    return false;

  if (pressure) {
    for (auto &slot : slots) {
      slot.capacity = 0;
      slot.residence = 0;
    }

    return true;
  }

  std::size_t discretionary = policy.budget;
  for (std::size_t i = 0; i < size; ++i) {
    discretionary -= floors[i];
    auto const &slot = slots[i];
    requests[i].limit =
        std::clamp(slot.capacity, floors[i], slot.maximum) - floors[i];
  }
  // Identity and scratch were validated above. Additional solves change only
  // the limits and budget, which accept the full size_t range.
  (void)solve(discretionary, shares);

  for (std::size_t i = 0; i < size; ++i) {
    auto &slot = slots[i];
    slot.capacity = floors[i] + shares[i];
    auto const minimum = std::min(slot.minimum, slot.maximum);

    if (input[i].sample_valid) {
      auto const &sample = input[i].sample;

      auto const scale = capacity_demand_scale;
      auto const score = (3 * std::min(sample.refill, 1000U) +
                          std::min(sample.utilization, 1000U)) *
                         scale / 4;

      slot.demand = (3 * std::min(slot.demand, 1000 * scale) + score) / 4;
      if (slot.demand > 600 * scale)
        slot.requested = slot.maximum;
      else if (slot.demand < 400 * scale)
        slot.requested = minimum;
    }

    requests[i].limit =
        std::clamp(slot.requested, minimum, slot.maximum) - minimum;
  }

  (void)solve(discretionary, shares);

  auto remaining = policy.budget;

  for (std::size_t i = 0; i < size; ++i) {
    auto &slot = slots[i];
    auto const target = floors[i] + shares[i];

    requests[i].limit = 0;
    if (input[i].sample_valid) {
      if (slot.residence < policy.minimum_residence) {
        ++slot.residence;
      } else if (slot.capacity > target) {
        auto const decrease = std::min(policy.step, slot.capacity - target);

        slot.capacity -= decrease;
        if (decrease)
          slot.residence = 0;
      } else {
        requests[i].limit = std::min(policy.step, target - slot.capacity);
      }
    }

    remaining -= slot.capacity;
  }

  (void)solve(remaining, shares);
  for (std::size_t i = 0; i < size; ++i) {
    slots[i].capacity += shares[i];
    if (shares[i])
      slots[i].residence = 0;
  }

  return true;
}

bool propose_capacities(std::span<capacity_slot> slots,
                        std::span<const capacity_sample> samples,
                        capacity_policy policy, bool pressure) noexcept {
  if (slots.size() != samples.size()) {
    return false;
  }

  std::size_t extra = policy.budget;

  if (!pressure) {
    for (const auto &slot : slots) {
      extra -= std::min(extra, std::min(slot.minimum, slot.maximum));
    }
  }

  std::size_t minimum_remaining = policy.budget - extra;

  for (std::size_t i = 0; i < slots.size(); ++i) {
    auto &slot = slots[i];
    const auto &sample = samples[i];

    const auto ceiling = slot.maximum;
    const auto floor = std::min(slot.minimum, ceiling);

    auto capacity = std::min(slot.capacity, ceiling);

    const auto unadjusted = capacity;
    if (pressure) {
      capacity = 0;
      slot.residence = 0;
    } else if (policy.enabled) {
      const auto score =
          (std::min(sample.refill, 1000U) + std::min(sample.overflow, 1000U) +
           std::min(sample.backlog, 1000U) +
           std::min(sample.utilization, 1000U)) /
          4U;
      slot.demand = (3U * std::min(slot.demand, 1000U) + score) / 4U;

      if (slot.residence < policy.minimum_residence) {
        ++slot.residence;
      } else if (slot.demand > 600U && capacity < ceiling) {
        capacity += std::min(policy.step, ceiling - capacity);
      } else if (slot.demand < 400U && capacity > floor) {
        capacity -= std::min(policy.step, capacity - floor);
      }
    }
    // Reserve all feasible minima before distributing discretionary bytes.
    const auto minimum = pressure ? 0 : std::min(floor, minimum_remaining);
    minimum_remaining -= minimum;
    const auto discretionary = capacity > minimum ? capacity - minimum : 0;
    const auto grant = pressure ? 0 : std::min(discretionary, extra);

    const auto baseline = unadjusted > minimum ? unadjusted - minimum : 0;

    const auto baseline_grant = pressure ? 0 : std::min(baseline, extra);
    if (!pressure && policy.enabled && grant != baseline_grant) {
      slot.residence = 0;
    }

    extra -= grant;
    slot.capacity = minimum + grant;
  }

  return true;
}

} // namespace sched_flow::memory::detail

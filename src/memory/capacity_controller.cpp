#include "capacity_controller.hpp"

#include <algorithm>

namespace sched_flow::memory::detail {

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

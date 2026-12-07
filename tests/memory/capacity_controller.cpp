#include "../../src/memory/capacity_controller.hpp"

#include <array>
#include <cstdlib>
#include <limits>

using namespace sched_flow::memory::detail;

void check(bool value) {
  if (!value)
    std::abort();
}

int main() {
  constexpr auto max = std::numeric_limits<std::size_t>::max();
  std::array<capacity_slot, 2> slots{{{8, 6, max}, {7, 6, max}}};

  std::array<capacity_sample, 2> samples{};

  capacity_policy policy{};

  policy.budget = 20;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 8 && slots[1].capacity == 7);

  policy.budget = 10;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 6 && slots[1].capacity == 4);
  slots[0].capacity = max;
  slots[1].capacity = max;
  policy.budget = max;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == max - 6 && slots[1].capacity == 6);
  slots = {{{15, 5, 20}, {5, 5, 20}}};
  policy.budget = 10;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 5 && slots[1].capacity == 5);

  policy.budget = 5;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 5 && slots[1].capacity == 0);
  const auto before = slots[0].capacity;
  check(!propose_capacities(slots, std::span{samples}.first(1), policy, false));
  check(slots[0].capacity == before);
  slots = {{{10, 0, 20}, {10, 0, 20}}};
  samples = {{{1000, 1000, 1000, 1000}, {0, 0, 0, 0}}};

  policy = {true, 40, 2, 2};
  for (int i = 0; i < 4; ++i) {
    check(propose_capacities(slots, samples, policy, false));
  }

  check(slots[0].capacity == 12 && slots[1].capacity == 8);
  const auto steady = slots;

  samples = {{{0, 0, 0, 0}, {1000, 1000, 1000, 1000}}};
  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == steady[0].capacity);
  check(slots[1].capacity == steady[1].capacity);
  check(propose_capacities(slots, samples, policy, true));
  check(slots[0].capacity == 0 && slots[1].capacity == 0);
  slots[0].minimum = 3;
  slots[1].minimum = 4;
  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 3 && slots[1].capacity == 4);
  slots = {{{10, 0, 20, 1000, 2}, {0, 0, 0}}};
  samples = {{{1000, 1000, 1000, 1000}, {}}};
  policy = {true, 20, 0, 2};
  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 10 && slots[0].residence == 2);

  policy.step = 2;
  policy.budget = 10;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 10 && slots[0].residence == 2);

  policy.budget = 20;

  check(propose_capacities(slots, samples, policy, false));
  check(slots[0].capacity == 12 && slots[0].residence == 0);

  policy = {true, 40, 2, 2};
  slots = {{{10, 0, 20, 500, 0}, {10, 0, 20, 500, 0}}};

  for (int i = 0; i < 20; ++i) {
    const auto value = i % 2 == 0 ? 600U : 400U;
    samples = {{{value, value, value, value}, {value, value, value, value}}};
    check(propose_capacities(slots, samples, policy, false));
    check(slots[0].capacity == 10 && slots[1].capacity == 10);
  }
}

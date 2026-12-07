#include "../../src/memory/capacity_controller.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>

using namespace sched_flow::memory::detail;

void check(bool value) {
  if (!value)
    std::abort();
}

void check_fair_targets() {
  constexpr auto max = std::numeric_limits<std::size_t>::max();

  std::array<capacity_request, 4> requests{};

  std::array<capacity_target_entry, 4> workers{}, groups{};

  std::array<std::size_t, 4> grants{};

  for (std::size_t i = 0; i < requests.size(); ++i)
    requests[i] = {{i, 1}, {}, 12, 1};

  auto solve = [&](std::size_t budget, std::uint64_t epoch) {
    return fair_capacity_targets(requests, budget, epoch, grants, workers,
                                 groups);
  };
  check(solve(42, 0));

  check((grants == std::array<std::size_t, 4>{11, 11, 10, 10}));

  check(solve(42, 2));

  check((grants == std::array<std::size_t, 4>{10, 10, 11, 11}));

  std::reverse(requests.begin(), requests.end());

  check(solve(42, 2));

  check((grants == std::array<std::size_t, 4>{11, 11, 10, 10}));

  for (auto &request : requests) {
    request.limit = max;
    request.core = capacity_id{1, 1};
  }

  requests[3].core = capacity_id{2, 1};

  check(solve(12, 0));

  check((grants == std::array<std::size_t, 4>{2, 2, 2, 6}));

  for (auto &request : requests)
    request.core = capacity_id{1, 1};

  requests[0].weight = 2;

  check(solve(20, 0));

  check((grants == std::array<std::size_t, 4>{8, 4, 4, 4}));

  check(solve(max, 1));

  auto remaining = max;
  for (auto grant : grants) {
    check(grant <= remaining);
    remaining -= grant;
  }

  check(remaining == 0);

  auto const previous = grants;

  requests[0].worker = requests[1].worker;

  check(!solve(20, 0));

  check(grants == previous);

  requests[0].worker = {99, 1};
  requests[0].weight = 0;

  check(!solve(20, 0));

  check(grants == previous);
}

void check_adaptive_epoch() {
  constexpr auto high = 1000 * capacity_demand_scale;
  std::array<adaptive_capacity_slot, 2> slots{
      {{10, 0, 20, 20, high, 2}, {10, 0, 20, 20, high, 2}}};

  std::array<adaptive_capacity_input, 2> inputs{
      {{{10, 1}, {}, 1, {1000, 0, 0, 1000}, true},
       {{20, 1}, {}, 1, {1000, 0, 0, 1000}, true}}};

  std::array<capacity_request, 2> requests{};

  std::array<capacity_target_entry, 2> workers{}, groups{};

  std::array<std::size_t, 2> floors{}, shares{};
  adaptive_capacity_scratch const scratch{requests, workers, groups, floors,
                                          shares};

  capacity_policy policy{true, 22, 2, 2};
  check(propose_adaptive_capacities(slots, inputs, policy, 0, false, scratch));
  check(slots[0].capacity == 11 && slots[1].capacity == 11);
  slots = {{{20, 0, 20, 20, high, 2}, {0, 0, 20, 20, high, 2}}};
  policy.budget = 20;

  for (std::uint64_t epoch = 0; epoch < 20; ++epoch)
    check(propose_adaptive_capacities(slots, inputs, policy, epoch, false,
                                      scratch));

  check(slots[0].capacity == 10 && slots[1].capacity == 10);
  slots[0] = {10, 0, 20, 10, 600 * capacity_demand_scale, 2};
  inputs[0].sample = {0, 1000, 1000, 400};
  check(propose_adaptive_capacities(slots, inputs, policy, 0, false, scratch));
  check(slots[0].demand == 475 * capacity_demand_scale);
  check(slots[0].requested == 10 && slots[0].capacity == 10);
  auto const demand = slots[0].demand;
  auto const residence = slots[0].residence;

  inputs[0].sample_valid = false;
  check(propose_adaptive_capacities(slots, inputs, policy, 0, false, scratch));
  check(slots[0].demand == demand && slots[0].residence == residence);
  check(propose_adaptive_capacities(slots, inputs, policy, 0, true, scratch));
  check(slots[0].capacity == 0 && slots[0].residence == 0);
  check(slots[0].demand == demand);
  slots[0].minimum = 6;
  slots[1].minimum = 6;
  policy.budget = 5;
  policy.step = 0;

  check(propose_adaptive_capacities(slots, inputs, policy, 0, false, scratch));
  check(slots[0].capacity == 3 && slots[1].capacity == 2);
}

int main() {
  check_fair_targets();

  check_adaptive_epoch();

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

#include "saturated_controller.hpp"

#include <cstdlib>

namespace {
using controller = saturated::permit_controller;

void check(bool condition) {
  if (!condition)
    std::abort();
}

auto finish_window(controller &policy, controller::time start, unsigned phase,
                   std::uint64_t units, controller::time latency,
                   bool backlog = true) {
  for (unsigned sample = 0; sample != 100; ++sample) {
    for (bool vector : {false, true}) {
      auto retired = start + latency + sample;
      policy.record(vector, phase, start, retired, units);
    }
  }

  return policy.observe(start + controller::window, phase, backlog);
}
} // namespace

int main() {
  constexpr auto window = controller::window;

  controller policy(50);

  policy.begin(0);
  for (unsigned index = 0; index != 4; ++index)
    check(!finish_window(policy, index * window, 0, 100, 1'000'000));

  auto raise = finish_window(policy, 4 * window, 0, 100, 1'000'000);
  check(raise && raise->limit == 2 &&
        raise->why == controller::reason::explore);
  policy.applied(5 * window, *raise);
  check(!policy.observe(6 * window, 0, true));
  // Throughput rises, but both classes breach the latency guard.
  for (unsigned index = 6; index != 9; ++index)
    check(!finish_window(policy, index * window, 0, 120, 1'200'000));

  auto reduce = finish_window(policy, 9 * window, 0, 120, 1'200'000);
  check(reduce && reduce->limit == 1 &&
        reduce->why == controller::reason::guard_failed);

  policy.applied(10 * window, *reduce);
  for (unsigned index = 11; index != 19; ++index)
    check(!finish_window(policy, index * window, 0, 100, 1'000'000));

  controller phase_policy(50);

  phase_policy.begin(0);
  for (unsigned index = 0; index != 5; ++index)
    static_cast<void>(
        finish_window(phase_policy, index * window, 0, 100, 1'000'000));

  phase_policy.applied(5 * window, {2, controller::reason::explore});
  check(!phase_policy.observe(9 * window, 1, true));
  reduce = phase_policy.observe(10 * window, 1, true);
  check(reduce && reduce->limit == 1 &&
        reduce->why == controller::reason::phase_reset);
  phase_policy.applied(10 * window, *reduce);
  // A starved window cannot contribute to a new phase's baseline.
  check(!finish_window(phase_policy, 11 * window, 1, 200, 1'000'000, false));
  for (unsigned index = 12; index != 14; ++index)
    check(!finish_window(phase_policy, index * window, 1, 200, 1'000'000));

  raise = finish_window(phase_policy, 14 * window, 1, 200, 1'000'000);
  check(raise && raise->limit == 2 &&
        raise->why == controller::reason::explore);
}

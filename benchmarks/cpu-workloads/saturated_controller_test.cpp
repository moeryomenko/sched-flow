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
                   bool backlog = true, std::size_t count = 60,
                   controller::time overrun = 0) {
  for (std::size_t sample = 0; sample != count; ++sample) {
    for (bool vector : {false, true}) {
      auto retired = start + latency + static_cast<controller::time>(sample);
      policy.record(vector, phase, start, retired, units);
    }
  }

  return policy.observe(start + controller::window + overrun, phase, backlog);
}
void check_exposure(controller::time baseline_delay,
                    controller::time probe_delay, std::uint64_t probe_units,
                    bool expected_retained) {
  controller policy(50);

  constexpr auto window = controller::window;

  policy.begin(0);

  controller::time start = 0;

  std::optional<controller::request> request;
  for (unsigned index = 0; index != 5; ++index) {
    request = finish_window(policy, start, 0, 100, 1'000'000, true, 60,
                            baseline_delay);
    start += window + baseline_delay;
  }

  check(request && request->limit == 2);
  policy.applied(start, request.value());

  start += window;
  for (unsigned index = 0; index != 5; ++index) {
    request = finish_window(policy, start, 0, probe_units, 1'000'000, true, 60,
                            probe_delay);
    start += window + probe_delay;
  }

  const auto observation = policy.take_observation();
  check(observation && observation->guard &&
        observation->retained == expected_retained);
  check(expected_retained
            ? !request
            : request && request->limit == 1 &&
                  request->why == controller::reason::guard_failed);
}
void check_intermittent_starvation() {
  controller policy(50);

  constexpr auto window = controller::window;

  policy.begin(0);
  for (unsigned index = 0; index != 4; ++index)
    check(!finish_window(policy, index * window, 0, 100, 1'000'000));

  const auto raise = finish_window(policy, 4 * window, 0, 100, 1'000'000);
  check(raise && raise->limit == 2);

  policy.applied(5 * window, raise.value());
  for (unsigned index = 6; index != 14; ++index)
    check(!finish_window(policy, index * window, 0, 120, 1'000'000,
                         index % 3 != 2));

  const auto reduce =
      finish_window(policy, 14 * window, 0, 120, 1'000'000, false);
  check(reduce && reduce->limit == 1 &&
        reduce->why == controller::reason::insufficient);
}
} // namespace

int main() {
  constexpr auto window = controller::window;

  // A slow observer cannot make equal exposure look 10% faster.
  check_exposure(window / 10, 0, 100, false);
  // A slow observer cannot hide a 5% gain at the exact threshold.
  check_exposure(0, window / 10, 105, true);

  check_intermittent_starvation();

  controller policy(50);

  policy.begin(0);
  for (unsigned index = 0; index != 4; ++index)
    check(!finish_window(policy, index * window, 0, 100, 1'000'000));

  auto raise = finish_window(policy, 4 * window, 0, 100, 1'000'000);
  check(raise && raise->limit == 2 &&
        raise->why == controller::reason::explore);

  const auto baseline = policy.take_observation();
  check(baseline && baseline->usable && baseline->guard &&
        baseline->samples[0] == 60 && baseline->guard->samples[0] == 180 &&
        baseline->guard->start == 2 * window);
  policy.applied(5 * window, *raise);
  check(!policy.observe(6 * window, 0, true));
  // Throughput rises, but both classes breach the latency guard.
  for (unsigned index = 6; index != 10; ++index)
    check(!finish_window(policy, index * window, 0, 120, 1'200'000));

  auto reduce = finish_window(policy, 10 * window, 0, 120, 1'200'000);
  check(reduce && reduce->limit == 1 &&
        reduce->why == controller::reason::guard_failed);

  policy.applied(11 * window, *reduce);
  for (unsigned index = 12; index != 19; ++index)
    check(!finish_window(policy, index * window, 0, 100, 1'000'000));

  controller sparse(50);

  sparse.begin(0);
  for (unsigned index = 0; index != 8; ++index)
    check(!finish_window(sparse, index * window, 0, 100, 1'000'000, true, 25));

  auto observation = sparse.take_observation();
  check(observation && observation->eligible && !observation->usable &&
        observation->guard && observation->guard->samples[1] == 75);

  check(!finish_window(sparse, 8 * window, 0, 100, 1'000'000, false));
  check(!finish_window(sparse, 9 * window, 0, 100, 1'000'000));
  check(!finish_window(sparse, 10 * window, 0, 100, 1'000'000));
  observation = sparse.take_observation();
  check(observation && !observation->guard);

  check(!finish_window(sparse, 11 * window, 0, 100, 1'000'000, true, 60,
                       window / 10 + 1));
  observation = sparse.take_observation();
  check(observation && !observation->eligible && !observation->guard);

  controller bounded(0);
  bounded.begin(0);

  for (unsigned index = 0; index != 3; ++index) {
    for (std::size_t n = 0; n != controller::max_window_samples; ++n)
      check(bounded.record(false, 0, index * window, index * window + 1, 1)
                .has_value());

    check(!bounded.observe((index + 1) * window, 0, true));
  }

  observation = bounded.take_observation();

  check(observation && observation->usable && observation->guard &&
        observation->guard->samples[0] ==
            controller::cohort_windows * controller::max_window_samples);
  for (std::size_t n = 0; n <= controller::max_window_samples; ++n)
    check(bounded.record(false, 0, 3 * window, 3 * window + 1, 1).has_value() ==
          (n < controller::max_window_samples));

  check(!bounded.observe(4 * window, 0, true));
  observation = bounded.take_observation();
  check(observation && observation->overflow && !observation->eligible &&
        !observation->guard);

  controller quantile(0);
  quantile.begin(0);

  for (unsigned index = 0; index != 3; ++index) {
    for (unsigned n = 0; n != 60; ++n)
      static_cast<void>(quantile.record(
          false, 0, index * window,
          index * window + (index == 0 && n < 2 ? 200 : 100), 1));

    check(!quantile.observe((index + 1) * window, 0, true));

    observation = quantile.take_observation();
    if (index == 0)
      check(observation && observation->p99[0] == 200);
  }
  // With two slow samples among 180, the 179th order statistic is slow.
  check(observation && observation->guard && observation->guard->p99[0] == 200);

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

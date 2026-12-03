#include "runtime-fixture.hpp"

#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

namespace {
using provider_test::check;
using provider_test::check_error;
using provider_test::completion;
using provider_test::plan;
namespace sf = sched_flow;
namespace fl = sf::flow;

void registration() {
  using enum sf::provider_error;
  sf::provider_control control;
  check_error(control.acquire(), unregistered);
  check(control.try_close() == sf::provider_close::unregistered);
  check_error(control.register_task(nullptr), invalid_manifest);
  check_error(
      control.register_task(+[]() noexcept -> void const * { return nullptr; }),
      invalid_manifest);
  check_error(control.register_task(+[]() noexcept -> void const * {
    // Supply only readable header bytes, with no callback field.
    static constexpr std::array<std::uint32_t, 2> short_header{
        SCHED_FLOW_TASK_PROVIDER_ABI_V1, sizeof(short_header)};
    return short_header.data();
  }),
              invalid_manifest);
  check_error(control.register_task(+[]() noexcept -> void const * {
    static constexpr std::array<std::uint32_t, 2> wrong_version{
        2, sizeof(wrong_version)};
    return wrong_version.data();
  }),
              unsupported_abi);
  check_error(control.register_task(+[]() noexcept -> void const * {
    static constexpr sched_flow_task_provider_manifest_v1 missing{
        SCHED_FLOW_TASK_PROVIDER_ABI_V1, sizeof(missing), nullptr};
    return &missing;
  }),
              invalid_manifest);
  check(control
            .register_task(+[]() noexcept -> void const * {
              struct extended {
                sched_flow_task_provider_manifest_v1 base;
                std::uint32_t extra;
              };
              static constexpr extended manifest{
                  {SCHED_FLOW_TASK_PROVIDER_ABI_V1, sizeof(manifest),
                   +[](void *, std::uint32_t) noexcept -> std::uint32_t {
                     return 0;
                   }},
                  487};
              return &manifest;
            })
            .has_value());
  check_error(control.register_task(nullptr), already_registered);
  {
    auto first = control.acquire();
    auto second = control.acquire();
    check(first.has_value() && second.has_value());
    *first = std::move(*second);
    check(control.try_close() == sf::provider_close::busy);
  }
  check(control.try_close() == sf::provider_close::closed);
  check(control.try_close() == sf::provider_close::already_closed);
  check_error(control.acquire(), closed);
  check_error(control.register_task(&sched_flow_task_provider_query_v1),
              closed);
}

void linked(sf::runtime &runtime) {
  sf::provider_control control;
  check(control.register_task(&sched_flow_task_provider_query_v1).has_value());
  std::array<std::uint32_t, 2> state{};
  auto task = control.acquire(state.data());
  check(task.has_value());

  completion done{control};
  check_error(runtime.try_submit_provider_task(plan, *task, {}),
              fl::flow_error::invalid_description);
  check_error(runtime.try_submit_provider_task({}, *task, done.receiver()),
              fl::flow_error::invalid_binding);
  constexpr std::array control_node{fl::node{{fl::domain::control, 0, 0}, {}}};
  check_error(runtime.try_submit_provider_task({control_node, {}, {}, {}},
                                               *task, done.receiver()),
              fl::flow_error::invalid_binding);
  constexpr std::array unauthorized{fl::node{{fl::domain::cpu, 0, 1}, {}}};
  check_error(runtime.try_submit_provider_task({unauthorized, {}, {}, {}},
                                               *task, done.receiver()),
              fl::flow_error::unauthorized_route);
  {
    auto moved = std::move(*task);
    check_error(runtime.try_submit_provider_task(plan, *task, done.receiver()),
                fl::flow_error::invalid_binding);
    *task = std::move(moved);
  }
  check(done.deliveries == 0 && state[0] == 0);

  for (const bool queued : {false, true}) {
    sf::inplace_stop_source stop;
    completion cancelled{control};
    check(runtime
              .try_submit_provider_task(plan, *task, cancelled.receiver(),
                                        stop.get_token())
              .has_value());
    if (queued)
      check(runtime.drive(sf::runtime_lane::io, 1) ==
            sf::runtime_progress::progress);
    stop.request_stop();
    if (queued)
      check(runtime.drive(sf::runtime_lane::cpu, 4) ==
            sf::runtime_progress::progress);
    cancelled.drive(runtime);
    check(cancelled.outcome == fl::outcome::stopped && state[0] == 0);
  }

  for (const auto &[status, outcome] :
       {std::pair{SCHED_FLOW_TASK_PROVIDER_FAILED, fl::outcome::failed},
        std::pair{SCHED_FLOW_TASK_PROVIDER_STOPPED, fl::outcome::stopped},
        std::pair{UINT32_C(99), fl::outcome::failed}}) {
    state[1] = status;
    completion result{control};
    check(runtime.try_submit_provider_task(plan, *task, result.receiver())
              .has_value());
    result.drive(runtime);
    check(result.outcome == outcome);
  }
  check(state[0] == 3);
  state[1] = SCHED_FLOW_TASK_PROVIDER_SUCCESS;
  check(runtime.try_submit_provider_task(plan, *task, done.receiver())
            .has_value());
  check_error(runtime.try_submit_provider_task(plan, *task, done.receiver()),
              fl::flow_error::frontier_exhausted);
  done.drive(runtime);
  check(done.outcome == fl::outcome::success && state[0] == 4);
  runtime.request_shutdown(sf::shutdown_mode::drain);
  check_error(runtime.try_submit_provider_task(plan, *task, done.receiver()),
              fl::flow_error::roots_sealed);
  task = std::unexpected(sf::provider_error::closed);
  check(control.try_close() == sf::provider_close::closed);
}
} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  const std::string_view scenario = argv[1];
  if (scenario == "registration") {
    registration();
    return 0;
  }
  check(scenario == "linked");
  provider_test::with_runtime(linked);
}

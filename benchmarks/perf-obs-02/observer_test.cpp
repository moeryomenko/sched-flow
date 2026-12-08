#include "fabric.hpp"
#include "../../src/memory/diagnostic/perf.hpp"
#include "batch.hpp"

#include <array>

namespace cpu = sched_flow::cpu;
namespace obs = sched_flow::perf_obs02;

int main() {
  cpu::admission::configuration_policy policy{};

  policy.mode = cpu::admission::mode::observe;

  std::array cores{cpu::admission::core_state{1}};

  std::array<cpu::workers::slot, 1> queue{};

  std::array lanes{cpu::workers::lane{0, true}};
  cpu::workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 0}, 1, {},
                              {});

  struct state {
    unsigned settled{}, completed{};
  } state;
  cpu::workers::work item{
      .plan = {cpu::admission::service_class::normal, {1, 0, 0, 0}, {}},
      .view = cpu::workers::placement::vector,
      .context = &state,
      .execute = +[](void *) noexcept {},
      .complete =
          +[](void *context, cpu::workers::outcome outcome) noexcept {
            if (outcome == cpu::workers::outcome::value)
              ++static_cast<struct state *>(context)->completed;
          },
      .observer = {.context = &state,
                   .on_settled = +[](void *context) noexcept {
                     ++static_cast<struct state *>(context)->settled;
                   }}};

  if (!obs::enable())
    return 1;

  obs::phase_record phase;
  auto *previous = obs::set_phase(&phase);

  const auto status = fabric.publish(item);

  obs::set_phase(previous);

  if (status != cpu::workers::publication::accepted)
    return 2;

  if (!fabric.drive(0, {}).progressed)
    return 3;

  if (state.settled != 1)
    return 4;

  if (state.completed != 1)
    return 5;

  const auto retry_completion_is_ignored = [](cpu::dispatch_error retry) {
    obs::phase_record phase;

    perf_batch::phase_sample sample;

    sample.runtime_phase = &phase;

    perf_batch::completion completion;

    completion.sample = &sample;

    perf_batch::receiver receiver{&completion};

    auto *previous_phase = obs::set_phase(&phase);

    std::move(receiver).set_error(retry);

    const auto retry_timestamp = phase
                                     .timestamps[static_cast<std::size_t>(
                                         obs::phase_point::completion_publish)]
                                     .load(std::memory_order_relaxed);
    completion.calls.store(0, std::memory_order_relaxed);
    completion.state.store(perf_batch::result::pending,
                           std::memory_order_relaxed);

    obs::mark_current_first(obs::phase_point::submit);

    obs::mark_current_first(obs::phase_point::queue);

    obs::mark_current_first(obs::phase_point::kernel_start);

    perf_batch::receiver successful_receiver{&completion};
    std::move(successful_receiver).set_value();

    const auto final_timestamp = phase
                                     .timestamps[static_cast<std::size_t>(
                                         obs::phase_point::completion_publish)]
                                     .load(std::memory_order_relaxed);
    const auto kernel_timestamp = phase
                                      .timestamps[static_cast<std::size_t>(
                                          obs::phase_point::kernel_start)]
                                      .load(std::memory_order_relaxed);

    obs::set_phase(previous_phase);

    return retry_timestamp == 0 && final_timestamp >= kernel_timestamp;
  };
  const bool busy_retry_ok =
      retry_completion_is_ignored(cpu::dispatch_error::busy);
  const bool full_retry_ok =
      retry_completion_is_ignored(cpu::dispatch_error::queue_full);

  obs::disable();

  return busy_retry_ok && full_retry_ok ? 0 : 7;
}

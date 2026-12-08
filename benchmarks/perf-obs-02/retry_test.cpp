#include "batch.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <thread>
#include <utility>

namespace ex = sched_flow::execution;

struct retry_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(),
                                ex::set_error_t(ex::fixed_pool_error)>;
  int *attempt;

  template <class Receiver> struct operation {
    using operation_state_concept = ex::operation_state_t;
    int *attempt;
    Receiver receiver;
    void start() & noexcept {
      switch ((*attempt)++) {
      case 0:
        ex::set_error(std::move(receiver), ex::fixed_pool_error::busy);

        return;
      case 1:
        ex::set_error(std::move(receiver), ex::fixed_pool_error::queue_full);

        return;
      default:
        ex::set_value(std::move(receiver));
      }
    }
  };

  template <class Receiver> auto connect(Receiver &&receiver) const noexcept {
    return operation<std::remove_cvref_t<Receiver>>{
        attempt, std::forward<Receiver>(receiver)};
  }
};

struct failure_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t(),
                                ex::set_error_t(std::exception_ptr)>;
  bool stopped;
  template <class Receiver> struct operation {
    using operation_state_concept = ex::operation_state_t;
    bool stopped;
    Receiver receiver;
    void start() & noexcept {
      if (stopped)
        ex::set_stopped(std::move(receiver));
      else
        ex::set_error(std::move(receiver), std::exception_ptr{});
    }
  };
  template <class Receiver> auto connect(Receiver &&receiver) const noexcept {
    return operation<std::remove_cvref_t<Receiver>>{
        stopped, std::forward<Receiver>(receiver)};
  }
};

struct delayed_batch_context {
  enum class failure_kind { busy, full, stopped, error };
  failure_kind failure{};
  std::atomic<bool> release{};
  std::thread accepted_worker;
  std::array<unsigned, 2> callback_calls{};
};

struct delayed_batch_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t(),
                                ex::set_error_t(
                                    sched_flow::cpu::dispatch_error),
                                ex::set_error_t(std::exception_ptr)>;
  delayed_batch_context *context;
  std::uint32_t operation_index;

  template <class Receiver> struct operation {
    using operation_state_concept = ex::operation_state_t;
    delayed_batch_context *context;
    std::uint32_t operation_index;
    Receiver receiver;
    void start() & noexcept {
      if (operation_index == 0) {
        context->accepted_worker = std::thread(
            [state = context, target = std::move(receiver)]() mutable {
              while (!state->release.load(std::memory_order_acquire))
                std::this_thread::yield();

              std::this_thread::sleep_for(std::chrono::milliseconds{2});

              ++state->callback_calls[0];
              ex::set_value(std::move(target));
            });

        return;
      }

      context->release.store(true, std::memory_order_release);
      switch (context->failure) {
      case delayed_batch_context::failure_kind::busy:
        ex::set_error(std::move(receiver),
                      sched_flow::cpu::dispatch_error::busy);

        return;
      case delayed_batch_context::failure_kind::full:
        ex::set_error(std::move(receiver),
                      sched_flow::cpu::dispatch_error::queue_full);

        return;
      case delayed_batch_context::failure_kind::stopped:
        ex::set_stopped(std::move(receiver));

        return;
      case delayed_batch_context::failure_kind::error:
        ex::set_error(std::move(receiver), std::exception_ptr{});

        return;
      }
    }
  };

  template <class Receiver> auto connect(Receiver &&receiver) const noexcept {
    return operation<std::remove_cvref_t<Receiver>>{
        context, operation_index, std::forward<Receiver>(receiver)};
  }
};

int test_pending_batch_drains_before_failure_return() {
  using kind = delayed_batch_context::failure_kind;

  for (const auto failure :
       {kind::busy, kind::full, kind::stopped, kind::error}) {
    delayed_batch_context context;

    context.failure = failure;

    std::array<perf_batch::phase_sample, 2> samples{};

    std::array<perf_batch::completion, perf_batch::max_inflight> results{};

    std::array<perf_batch::retry_sample, 4> retries{};
    perf_batch::retry_trace trace{retries};

    perf_batch::counters stats;

    unsigned completed{};
    perf_batch::execute(
        2, 2, 2,
        [&](std::size_t, std::uint32_t operation_index) noexcept {
          return delayed_batch_sender{&context, operation_index};
        },
        [&](std::size_t, std::uint32_t operation_index) noexcept {
          if (operation_index == 0)
            ++completed;
        },
        stats, samples, results, trace, std::chrono::nanoseconds{0});

    context.accepted_worker.join();

    const auto expected = failure == kind::busy || failure == kind::full
                              ? perf_batch::failure::retry_timeout
                          : failure == kind::stopped
                              ? perf_batch::failure::stopped
                              : perf_batch::failure::error;
    if (stats.failure_code != expected || stats.completed != 1 ||
        completed != 1 || context.callback_calls[0] != 1 ||
        results[0].calls.load() != 1 || results[1].calls.load() != 1 ||
        results[0].state.load() != perf_batch::result::value ||
        (failure == kind::busy && stats.busy != 1) ||
        (failure == kind::full && stats.full != 1))
      return 1;
  }

  return 0;
}

int main() {
  if (test_pending_batch_drains_before_failure_return() != 0)
    return 8;

  int attempts{};

  std::array<perf_batch::phase_sample, 1> samples{};

  std::array<perf_batch::completion, perf_batch::max_inflight> results{};

  std::array<perf_batch::retry_sample, 4> retries{};

  perf_batch::counters stats;

  perf_batch::retry_trace trace{retries};

  unsigned completed{};

  perf_batch::execute(
      1, 1, 1,
      [&](std::size_t, std::uint32_t) noexcept {
        return retry_sender{&attempts};
      },
      [&](std::size_t, std::uint32_t) noexcept { ++completed; }, stats, samples,
      results, trace);
  if (stats.attempts != 3 || stats.busy != 1 || stats.full != 1 ||
      stats.completed != 1 || completed != 1 || trace.used != 2 ||
      trace.overflow)
    return 1;

  if (retries[0].reason != perf_batch::result::busy ||
      retries[1].reason != perf_batch::result::full)
    return 2;
  if (samples[0].first_attempt_ns != retries[0].submit_ns ||
      samples[0].first_attempt_ns > samples[0].submit_ns)
    return 5;
  for (std::size_t i = 0; i < trace.used; ++i)
    if (retries[i].submit_ns > retries[i].completion_ns ||
        retries[i].completion_ns > retries[i].start_return_ns)
      return 3;

  attempts = 0;
  completed = 0;

  perf_batch::counters overflow_stats;

  std::array<perf_batch::retry_sample, 1> short_storage{};
  perf_batch::retry_trace short_trace{short_storage};

  perf_batch::execute(
      1, 1, 1,
      [&](std::size_t, std::uint32_t) noexcept {
        return retry_sender{&attempts};
      },
      [&](std::size_t, std::uint32_t) noexcept { ++completed; }, overflow_stats,
      samples, results, short_trace);
  if (!short_trace.overflow || short_trace.used != 1 || completed != 1)
    return 4;

  attempts = 0;
  samples[0] = {};

  perf_batch::counters timeout_stats;

  perf_batch::retry_trace timeout_trace{retries};

  perf_batch::execute(
      1, 1, 1,
      [&](std::size_t, std::uint32_t) noexcept {
        return retry_sender{&attempts};
      },
      [](std::size_t, std::uint32_t) noexcept {}, timeout_stats, samples,
      results, timeout_trace, std::chrono::nanoseconds{0});
  if (timeout_stats.failure_code != perf_batch::failure::retry_timeout ||
      timeout_stats.completed != 0 || timeout_trace.used != 1 ||
      samples[0].outcome != perf_batch::result::busy ||
      samples[0].wait_return_ns != 0)
    return 6;
  for (bool stopped : {true, false}) {
    samples[0] = {};

    perf_batch::counters failure_stats;

    perf_batch::retry_trace failure_trace{retries};

    perf_batch::execute(
        1, 1, 1,
        [stopped](std::size_t, std::uint32_t) noexcept {
          return failure_sender{stopped};
        },
        [](std::size_t, std::uint32_t) noexcept {}, failure_stats, samples,
        results, failure_trace);

    const auto expected =
        stopped ? perf_batch::failure::stopped : perf_batch::failure::error;
    if (failure_stats.failure_code != expected ||
        failure_stats.completed != 0 || samples[0].wait_return_ns == 0)
      return 7;
  }

  return 0;
}

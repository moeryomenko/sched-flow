#pragma once

#include <atomic>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <sched.h>
#include <span>
#include <string_view>
#include <sys/syscall.h>
#include <thread>
#include <time.h>
#include <type_traits>
#include <unistd.h>
#include <vector>

#include <sched-flow/cpu.hpp>
#include <sched-flow/execution.hpp>

#include "aligned.hpp"

#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
#include "../../src/memory/diagnostic/perf.hpp"
#endif

namespace perf_batch {
namespace sf = sched_flow;
namespace ex = sf::execution;
namespace memory = sf::memory;
using clock_type = std::chrono::steady_clock;

#if defined(PERF_OBS_02_TEST_NOTIFY_HOOK)
void before_notify_for_test() noexcept;
#endif

constexpr std::size_t max_inflight = 16;

struct buffers {
  affine_buffer_resource resource;
  std::array<std::pmr::vector<float>, 2> data{
      std::pmr::vector<float>{&resource}, std::pmr::vector<float>{&resource}};
  std::uint32_t turns{};
};

enum class result : int { pending, value, busy, full, stopped, error };

struct phase_sample {
  std::uint64_t first_attempt_ns{}, submit_ns{}, start_return_ns{},
      completion_ns{}, wait_return_ns{};
  std::int64_t completion_tid{};
  int completion_cpu{-1};
  std::uint64_t completion_thread_cpu_ns{};
  bool completion_thread_cpu_valid{};
  bool attempted{};
  result outcome{result::pending};
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
  sf::perf_obs02::phase_record *runtime_phase{};
#endif
};

struct retry_sample {
  std::uint32_t operation{};
  std::uint32_t attempt{};
  result reason{};
  std::uint64_t submit_ns{}, completion_ns{}, start_return_ns{};
};

struct retry_trace {
  std::span<retry_sample> storage;
  std::size_t used{};
  bool overflow{};
};

inline auto monotonic_ns() noexcept -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          clock_type::now().time_since_epoch())
          .count());
}

inline auto thread_cpu_ns(std::uint64_t &result) noexcept -> bool {
  timespec value{};
  if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0)
    return false;
  result = std::uint64_t{static_cast<std::uint64_t>(value.tv_sec)} *
               1'000'000'000ULL +
           static_cast<std::uint64_t>(value.tv_nsec);

  return true;
}

struct completion {
  std::atomic<result> state{result::pending};
  std::atomic<unsigned> calls{};
  phase_sample *sample{};
};

struct receiver {
  using receiver_concept = ex::receiver_t;
  completion *completion_state;

  auto get_env() const noexcept -> ex::empty_env { return {}; }
  void finish(result value) const noexcept {
    // Completion may destroy this receiver. Only touch the separately owned
    // record after publishing the terminal state; it outlives runtime join.
    auto *record = completion_state;
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
    if (value != result::busy && value != result::full)
      sf::perf_obs02::mark_current_first(
          sf::perf_obs02::phase_point::completion_publish);
#endif
    if (record->sample != nullptr) {
      auto &sample = *record->sample;

      sample.completion_ns = monotonic_ns();
      sample.completion_tid = ::syscall(SYS_gettid);
      sample.completion_cpu = ::sched_getcpu();
      sample.completion_thread_cpu_valid =
          thread_cpu_ns(sample.completion_thread_cpu_ns);
    }
    record->calls.fetch_add(1, std::memory_order_relaxed);
    record->state.store(value, std::memory_order_release);
#if defined(PERF_OBS_02_TEST_NOTIFY_HOOK)
    before_notify_for_test();
#endif
    record->state.notify_one();
  }
  void set_value() && noexcept { finish(result::value); }
  void set_stopped() && noexcept { finish(result::stopped); }
  template <typename E> void set_error(E error) && noexcept {
    if constexpr (std::same_as<E, sf::cpu::dispatch_error> ||
                  std::same_as<E, ex::fixed_pool_error>) {
      if (error == E::busy)
        return finish(result::busy);
      if (error == E::queue_full)
        return finish(result::full);
    }

    finish(result::error);
  }
};

template <typename F> struct initializer {
  F construct;
  operator std::invoke_result_t<F>() && noexcept {
    return std::move(construct)();
  }
};

struct counters {
  std::uint64_t attempts{}, busy{}, full{}, completed{};
  std::size_t max_unreaped{};
  enum class failure {
    none,
    retry_timeout,
    stopped,
    error,
    duplicate
  } failure_code{};
};
using failure = counters::failure;

inline auto failure_name(failure value) noexcept -> std::string_view {
  switch (value) {
  case failure::none:
    return {};
  case failure::retry_timeout:
    return "retry_timeout";
  case failure::stopped:
    return "stopped";
  case failure::error:
    return "error";
  case failure::duplicate:
    return "duplicate_completion";
  }

  return "error";
}

template <typename SenderFactory, typename Completed>
void execute(std::uint32_t count, std::size_t lanes, std::size_t pool_size,
             SenderFactory sender, Completed completed, counters &stats,
             std::span<phase_sample> samples,
             std::array<completion, max_inflight> &results,
             retry_trace &retries,
             std::chrono::nanoseconds retry_limit = std::chrono::seconds{1}) {
  if (pool_size < lanes || pool_size > max_inflight)
    throw std::invalid_argument("buffer pool must cover in-flight operations");

  using sender_type =
      std::invoke_result_t<SenderFactory &, std::size_t, std::uint32_t>;

  using operation = ex::connect_result_t<sender_type, receiver>;

  std::array<std::optional<operation>, max_inflight> operations;

  for (std::uint32_t base = 0; base < count;) {
    const auto active = std::min<std::size_t>(lanes, count - base);

    std::size_t started{};

    bool failed = false;

    for (std::size_t lane = 0; lane < active; ++lane) {
      auto deadline = clock_type::time_point{};

      std::uint32_t attempt{};
      for (;;) {
        ++attempt;

        auto &record = results[lane];

        record.state.store(result::pending, std::memory_order_relaxed);
        record.calls.store(0, std::memory_order_relaxed);
        record.sample = samples.empty() ? nullptr : &samples[base + lane];

        if (record.sample != nullptr)
          record.sample->attempted = true;
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
        auto *previous_phase = sf::perf_obs02::set_phase(
            record.sample == nullptr ? nullptr : record.sample->runtime_phase);
#endif
        operations[lane].emplace(initializer{[&]() noexcept {
          return ex::connect(
              sender(lane, base + static_cast<std::uint32_t>(lane)),
              receiver{&record});
        }});
        ++stats.attempts;
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
        sf::perf_obs02::record(sf::perf_obs02::event::submission_attempts);
#endif
        if (record.sample != nullptr) {
          record.sample->submit_ns = monotonic_ns();

          if (record.sample->first_attempt_ns == 0)
            record.sample->first_attempt_ns = record.sample->submit_ns;
        }
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
        sf::perf_obs02::mark_current_first(sf::perf_obs02::phase_point::submit);
#endif
        ex::start(*operations[lane]);
        if (record.sample != nullptr)
          record.sample->start_return_ns = monotonic_ns();
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
        sf::perf_obs02::set_phase(previous_phase);
#endif
        const auto state = record.state.load(std::memory_order_acquire);
        if (state != result::busy && state != result::full) {
          ++started;
          stats.max_unreaped = std::max(stats.max_unreaped, started);

          break;
        }

        if (record.calls.load(std::memory_order_relaxed) != 1) {
          failed = true;
          stats.failure_code = failure::duplicate;
        }

        if (record.sample != nullptr) {
          record.sample->outcome = state;
          if (retries.used < retries.storage.size()) {
            retries.storage[retries.used++] = {
                base + static_cast<std::uint32_t>(lane),
                attempt,
                state,
                record.sample->submit_ns,
                record.sample->completion_ns,
                record.sample->start_return_ns};
          } else {
            retries.overflow = true;
          }
        }

        operations[lane].reset();
        if (state == result::busy)
          ++stats.busy;
        else
          ++stats.full;

        const auto now = clock_type::now();
        if (deadline == clock_type::time_point{})
          deadline = now + retry_limit;
        if (failed || now >= deadline) {
          if (!failed)
            stats.failure_code = failure::retry_timeout;

          failed = true;

          break;
        }

        std::this_thread::yield();
      }

      if (failed)
        break;
    }
    // Every started operation must retire before state or buffers are freed,
    // including when a later submission could not be accepted.
    for (std::size_t lane = 0; lane < started; ++lane) {
      auto &record = results[lane];

      auto state = record.state.load(std::memory_order_acquire);
      while (state == result::pending) {
        record.state.wait(result::pending, std::memory_order_acquire);
        state = record.state.load(std::memory_order_acquire);
      }

      if (record.sample != nullptr)
        record.sample->wait_return_ns = monotonic_ns();
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
      sf::perf_obs02::mark_first(
          record.sample == nullptr ? nullptr : record.sample->runtime_phase,
          sf::perf_obs02::phase_point::wait_return);
#endif
      if (record.sample != nullptr)
        record.sample->outcome = state;

      if (record.calls.load(std::memory_order_relaxed) != 1) {
        if (!failed)
          stats.failure_code = failure::duplicate;

        failed = true;
      } else if (state != result::value) {
        if (!failed)
          stats.failure_code =
              state == result::stopped ? failure::stopped : failure::error;

        failed = true;
      } else {
        ++stats.completed;
        completed(lane, base + static_cast<std::uint32_t>(lane));
      }

      operations[lane].reset();
    }

    if (failed)
      return;

    base += static_cast<std::uint32_t>(active);
  }
}

// All unit identities, descriptors and leases are provisioned before timing.
struct ves_storage {
  memory::root_account root;
  std::array<std::unique_ptr<memory::unit_slot>, max_inflight * 2> slots;
  std::array<memory::reservation, max_inflight * 2> reservations;
  std::array<memory::buffer_lease, max_inflight * 2> leases;
  std::array<std::array<sf::cpu::kernel_bindings, 2>, max_inflight> bindings;

  ves_storage(std::array<buffers, max_inflight> &work, std::size_t pool_size,
              std::size_t elements) {
    const auto length = elements * sizeof(float);
    if (!root.configure(2 * length * pool_size, sizeof(float), pool_size * 2))
      throw std::runtime_error("batch buffer account setup failed");

    std::array<memory::reserve_request, max_inflight * 2> requests{};

    for (std::size_t lane = 0; lane < pool_size; ++lane) {
      for (std::size_t side = 0; side < 2; ++side) {
        const auto index = lane * 2 + side;
        slots[index] = std::make_unique<memory::unit_slot>(root);
        requests[index] = {
            slots[index].get(),
            std::as_writable_bytes(std::span{work[lane].data[side]}), length,
            alignof(float)};
      }
    }
    if (!root.try_reserve(std::span{requests}.first(pool_size * 2),
                          std::span{reservations}.first(pool_size * 2)))
      throw std::runtime_error("batch buffer reservation failed");
    for (std::size_t lane = 0; lane < pool_size; ++lane) {
      const auto i = lane * 2;
      leases[i] = reservations[i].materialize();
      leases[i + 1] = reservations[i + 1].materialize();
      bindings[lane][0] = {
          memory::const_buffer_lease::slice(leases[i], 0, length).value(),
          leases[i + 1]};
      bindings[lane][1] = {
          memory::const_buffer_lease::slice(leases[i + 1], 0, length).value(),
          leases[i]};
    }
  }
};
} // namespace perf_batch

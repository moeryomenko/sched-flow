#include "perf.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace sched_flow::perf_obs02 {
namespace {
struct slot {
  std::atomic<std::int64_t> tid{};
  std::atomic<std::uint64_t> sampled_thread_cpu_ns{};
  std::atomic<std::uint64_t> thread_cpu_samples{};
  std::atomic<bool> thread_cpu_valid{true};
  std::array<std::atomic<std::uint64_t>, event_count> counts{};
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::int64_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
std::array<slot, max_threads> slots;
std::atomic<std::size_t> next{};
std::atomic<bool> enabled{};
std::atomic<bool> used{};
std::atomic<bool> overflowed{};
std::atomic<bool> segment_configured{};
std::atomic<std::size_t> affine_segment{max_affine_segment_elements};
thread_local std::size_t index = max_threads + 1;
thread_local phase_record *phase{};
thread_local std::uint64_t previous_thread_cpu_ns{};
thread_local std::uint64_t sampled_thread_cpu_ns{};
thread_local std::uint64_t thread_cpu_samples{};
thread_local bool thread_cpu_seen{};
thread_local bool thread_cpu_valid{true};

auto now() noexcept -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

auto ensure_slot() noexcept -> bool {
  if (index != max_threads + 1)
    return index < max_threads;

  index = next.fetch_add(1, std::memory_order_relaxed);
  if (index >= max_threads) {
    overflowed.store(true, std::memory_order_relaxed);

    index = max_threads;

    return false;
  }
  slots[index].tid.store(::syscall(SYS_gettid), std::memory_order_relaxed);
  return true;
}

void sample_thread_cpu() noexcept {
  if (index >= max_threads)
    return;

  timespec value{};
  if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0) {
    thread_cpu_valid = false;

    slots[index].thread_cpu_valid.store(false, std::memory_order_relaxed);

    return;
  }
  const auto current =
      static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000ULL +
      static_cast<std::uint64_t>(value.tv_nsec);
  if (thread_cpu_seen) {
    if (current >= previous_thread_cpu_ns)
      sampled_thread_cpu_ns += current - previous_thread_cpu_ns;
    else
      thread_cpu_valid = false;
  }

  previous_thread_cpu_ns = current;
  thread_cpu_seen = true;
  ++thread_cpu_samples;

  slots[index].sampled_thread_cpu_ns.store(sampled_thread_cpu_ns,
                                           std::memory_order_relaxed);

  slots[index].thread_cpu_samples.store(thread_cpu_samples,
                                        std::memory_order_relaxed);
  if (!thread_cpu_valid)
    slots[index].thread_cpu_valid.store(false, std::memory_order_relaxed);
}
} // namespace

auto current_phase() noexcept -> phase_record * { return phase; }
auto set_phase(phase_record *next_phase) noexcept -> phase_record * {
  auto *previous = phase;
  phase = next_phase;

  return previous;
}

void mark_first(phase_record *target, phase_point point) noexcept {
  if (target == nullptr || !enabled.load(std::memory_order_acquire))
    return;

  static_cast<void>(ensure_slot());

  auto &value = target->timestamps[static_cast<std::size_t>(point)];

  if (value.load(std::memory_order_relaxed) == 0) {
    auto empty = std::uint64_t{};
    value.compare_exchange_strong(empty, now(), std::memory_order_relaxed);
  }

  sample_thread_cpu();
}

void mark_last(phase_record *target, phase_point point) noexcept {
  if (target == nullptr || !enabled.load(std::memory_order_acquire))
    return;

  auto &value = target->timestamps[static_cast<std::size_t>(point)];

  const auto timestamp = now();

  auto previous = value.load(std::memory_order_relaxed);
  while (previous < timestamp &&
         !value.compare_exchange_weak(previous, timestamp,
                                      std::memory_order_relaxed)) {
  }

  static_cast<void>(ensure_slot());

  sample_thread_cpu();
}

void mark_current_first(phase_point point) noexcept {
  mark_first(phase, point);
}
void mark_current_last(phase_point point) noexcept { mark_last(phase, point); }

auto kernel_begin() noexcept -> bool {
  if (phase == nullptr || !enabled.load(std::memory_order_acquire))
    return false;

  static_cast<void>(ensure_slot());

  auto &value =
      phase->timestamps[static_cast<std::size_t>(phase_point::kernel_start)];

  auto empty = std::uint64_t{};
  const auto started =
      value.compare_exchange_strong(empty, now(), std::memory_order_relaxed);

  sample_thread_cpu();

  return started;
}

void kernel_end(bool started) noexcept {
  if (started) {
    mark_current_first(phase_point::kernel_end);
  } else if (phase != nullptr && enabled.load(std::memory_order_acquire)) {
    sample_thread_cpu();
  }
}

auto configure_affine_segment(std::size_t elements) noexcept -> bool {
  if (elements == 0 || elements > max_affine_segment_elements ||
      segment_configured.exchange(true, std::memory_order_relaxed))
    return false;

  affine_segment.store(elements, std::memory_order_release);

  return true;
}

auto affine_segment_elements() noexcept -> std::size_t {
  return affine_segment.load(std::memory_order_acquire);
}

auto enable() noexcept -> bool {
  if (used.exchange(true, std::memory_order_relaxed))
    return false;

  enabled.store(true, std::memory_order_release);

  return true;
}

void disable() noexcept { enabled.store(false, std::memory_order_release); }

void record(event which) noexcept {
  if (!enabled.load(std::memory_order_acquire))
    return;

  static_cast<void>(ensure_slot());

  if (index < max_threads)
    slots[index].counts[static_cast<std::size_t>(which)].fetch_add(
        1, std::memory_order_relaxed);

  sample_thread_cpu();
}

auto collect() noexcept -> snapshot {
  snapshot result;

  result.size = std::min(next.load(std::memory_order_relaxed), max_threads);

  result.overflow = overflowed.load(std::memory_order_relaxed);
  for (std::size_t thread = 0; thread < result.size; ++thread) {
    result.threads[thread].tid =
        slots[thread].tid.load(std::memory_order_relaxed);
    result.threads[thread].sampled_thread_cpu_ns =
        slots[thread].sampled_thread_cpu_ns.load(std::memory_order_relaxed);
    result.threads[thread].thread_cpu_samples =
        slots[thread].thread_cpu_samples.load(std::memory_order_relaxed);

    result.threads[thread].thread_cpu_valid =
        slots[thread].thread_cpu_valid.load(std::memory_order_relaxed) &&
        result.threads[thread].thread_cpu_samples >= 2;
    for (std::size_t e = 0; e < event_count; ++e)
      result.threads[thread].counts[e] =
          slots[thread].counts[e].load(std::memory_order_relaxed);
  }

  return result;
}
} // namespace sched_flow::perf_obs02

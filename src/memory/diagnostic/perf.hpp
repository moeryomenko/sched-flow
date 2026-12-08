#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sched_flow::perf_obs02 {

enum class event : std::size_t {
  submission_attempts,
  queue_attempts,
  queue_busy,
  queue_full,
  queue_accepted,
  segment_admissions,
  segment_settlements,
  dispatches,
  segments,
  lease_acquisitions,
  lease_releases,
  park_returns,
  fabric_notify_one_calls,
  completions,
  errors,
  count
};

inline constexpr std::size_t max_threads = 128;
inline constexpr std::size_t max_affine_segment_elements = 4096;
inline constexpr std::size_t event_count =
    static_cast<std::size_t>(event::count);

struct thread_counts {
  std::int64_t tid{};
  std::uint64_t sampled_thread_cpu_ns{};
  std::uint64_t thread_cpu_samples{};
  bool thread_cpu_valid{};
  std::array<std::uint64_t, event_count> counts{};
};

struct snapshot {
  std::array<thread_counts, max_threads> threads{};
  std::size_t size{};
  bool overflow{};
};

enum class phase_point : std::size_t {
  submit,
  queue,
  eligible,
  dispatched,
  started,
  ended,
  settled,
  lease_acquire,
  lease_release,
  kernel_start,
  kernel_end,
  completion_publish,
  wait_return,
  count
};
inline constexpr std::size_t phase_count =
    static_cast<std::size_t>(phase_point::count);
struct phase_record {
  std::array<std::atomic<std::uint64_t>, phase_count> timestamps{};
};

// The record is caller-owned and must outlive the joined runtime. Context is
// thread-local and scoped around submission, execution and receiver delivery.
[[nodiscard]] auto current_phase() noexcept -> phase_record *;
auto set_phase(phase_record *) noexcept -> phase_record *;
void mark_first(phase_record *, phase_point) noexcept;
void mark_last(phase_record *, phase_point) noexcept;
void mark_current_first(phase_point) noexcept;
void mark_current_last(phase_point) noexcept;
[[nodiscard]] auto kernel_begin() noexcept -> bool;
void kernel_end(bool started) noexcept;

// Diagnostic-only process scope: enable once before work and collect after
// every runtime thread has joined. No memory allocation occurs in record().
[[nodiscard]] auto enable() noexcept -> bool;
// Set once before runtime startup; a shorter segment keeps the original
// 4096-element maximum admission charge. Larger segments are unsupported.
[[nodiscard]] auto configure_affine_segment(std::size_t elements) noexcept
    -> bool;
[[nodiscard]] auto affine_segment_elements() noexcept -> std::size_t;
void disable() noexcept;
void record(event which) noexcept;
[[nodiscard]] auto collect() noexcept -> snapshot;
} // namespace sched_flow::perf_obs02

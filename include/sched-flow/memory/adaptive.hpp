#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <sched-flow/memory/worker.hpp>
#include <span>

namespace sched_flow::memory {

enum class adaptive_statistics { disabled, sampled, detailed };

struct adaptive_cache_options {
  std::size_t workers{};
  std::size_t budget{16 * 1024 * 1024};
  std::size_t minimum{32 * 1024};
  std::size_t maximum{512 * 1024};
  std::size_t step{16 * 1024};
  std::uint32_t minimum_residence{3};
  std::chrono::milliseconds interval{100};
  scheduler_resource_options shared;
  adaptive_statistics statistics{adaptive_statistics::sampled};
};

struct adaptive_cache_metrics {
  std::uint64_t allocations{}, deallocations{}, cache_hits{}, remote_frees{},
      refills{}, overflows{}, reclaimed_slabs{}, failures{};
  std::size_t requested_live{}, usable_live{}, mapped{}, free{}, metadata{},
      padding{}, retained{}, abandoned_slabs{}, purged{};
  std::chrono::nanoseconds maintenance{};
};

struct adaptive_cache_usage {
  std::size_t committed{};
  std::size_t cached_or_reserved{};
  std::size_t debt{};
  std::size_t remote_pending{};
  std::size_t remote_withheld{};
  std::chrono::steady_clock::duration backlog_age{};
  adaptive_cache_metrics metrics;
};

// Experimental opt-in scheduler resources. Construction can throw when
// configuration is invalid, backing is unavailable, or allocation fails.
// Resource handles retain their backing after this controller is destroyed.
class adaptive_cache {
public:
  explicit adaptive_cache(adaptive_cache_options options);
  ~adaptive_cache();
  adaptive_cache(adaptive_cache const &) = delete;
  adaptive_cache &operator=(adaptive_cache const &) = delete;

  // The span is borrowed from this controller. Copy the handles to retain
  // them beyond its lifetime. Resource bindings retain their normal rules.
  std::span<const std::shared_ptr<worker_resource>> workers() const noexcept;
  std::shared_ptr<scheduler_resource> shared_resource() const noexcept;

  // Publish a budgeting/pressure event and run bounded owner maintenance.
  // This method may block. Do not call under scheduler queue or permit locks.
  void update(std::size_t budget, bool pressure) noexcept;
  // Set stable effective physical-core IDs, one per worker. Unknown IDs use
  // singleton groups. A wrong-sized input is rejected without changing state.
  bool set_worker_cores(std::span<const std::optional<std::uint64_t>>) noexcept;
  // Reports conservative credit occupancy separately from remote returns.
  adaptive_cache_usage usage() const noexcept;

private:
  struct state;
  std::shared_ptr<state> state_;
};
} // namespace sched_flow::memory

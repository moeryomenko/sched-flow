#pragma once

#include "adaptive_counters.hpp"
#include "adaptive_credit.hpp"
#include <chrono>
#include <sched-flow/memory/adaptive.hpp>

namespace sched_flow::memory {
class scheduler_resource;
class worker_resource;

namespace detail {
struct adaptive_remote_snapshot {
  std::size_t pending_bytes{};
  std::size_t withheld_bytes{};
  std::chrono::steady_clock::duration backlog_age{};
};
// Internal provisioning entry points. Enable before exposing the resource
// to workers or consumers; installed fixed-domain constructors stay intact.
struct adaptive_resource_access {
  static std::optional<credit_owner_id>
  enable(worker_resource &, std::shared_ptr<adaptive_credit_domain>,
         std::size_t slot,
         adaptive_statistics = adaptive_statistics::disabled) noexcept;
  static std::optional<credit_owner_id>
  enable(scheduler_resource &, std::shared_ptr<adaptive_credit_domain>,
         std::size_t slot,
         adaptive_statistics = adaptive_statistics::disabled) noexcept;

  static std::size_t maintain(scheduler_resource &, std::size_t blocks,
                              std::size_t slabs) noexcept;
  static std::size_t maintain(worker_resource &, std::size_t blocks,
                              std::size_t slabs) noexcept;
  static adaptive_remote_snapshot pending(worker_resource const &) noexcept;
  static std::optional<adaptive_counters>
  counters(worker_resource const &) noexcept;
  static std::optional<adaptive_counters>
  counters(scheduler_resource const &) noexcept;
  static void service(worker_resource const &) noexcept;
  static bool enabled(worker_resource const &) noexcept;
  static adaptive_cache_metrics metrics(worker_resource const &) noexcept;
  static adaptive_cache_metrics metrics(scheduler_resource const &) noexcept;
  static void observe_core(worker_resource const &,
                           std::optional<std::uint64_t>) noexcept;
};
} // namespace detail
} // namespace sched_flow::memory

#pragma once

#include <sched-flow/runtime.hpp>

#include <expected>
#include <optional>
#include <span>

namespace sched_flow::cpu::workers {
struct slot;
}

namespace sched_flow::runtime_detail {

namespace workers = cpu::workers;

// Source-private fixture for short development trials. The caller budgets
// four runtime-owned agents and supplies the backing returned by requirements.
// The effective CPU set and sibling topology must stay stable until join.
struct development_smt_config {
  int sibling_cpu;
  unsigned permits;
  // Optional caller-owned, empty slots. Keep them alive until owner destruction.
  std::span<workers::slot> slots{};
  int auxiliary_cpu{-1};
};

struct development_smt_usage {
  int primary_cpu;
  int sibling_cpu;
  unsigned permit_limit;
  unsigned active_permits;
  int auxiliary_cpu;
};

[[nodiscard]] auto development_smt_requirements(runtime_config const &,
                                                development_smt_config) noexcept
    -> std::expected<runtime_layout, initialization_error>;
[[nodiscard]] auto make_development_smt_runtime(runtime_config const &,
                                                development_smt_config) noexcept
    -> std::expected<runtime_owner, initialization_error>;
// Single coordinator. The applied callback runs under the fabric lock and must
// be bounded, allocation-free and non-reentrant.
[[nodiscard]] bool
set_development_smt_limit(runtime_owner const &, unsigned, void *,
                          void (*)(void *, unsigned) noexcept) noexcept;

// The coordinator must keep owner alive during this snapshot. Both CPU lanes
// charge the only physical-core account, so aggregate active is core active.
[[nodiscard]] auto observe_development_smt(runtime_owner const &) noexcept
    -> std::optional<development_smt_usage>;

} // namespace sched_flow::runtime_detail

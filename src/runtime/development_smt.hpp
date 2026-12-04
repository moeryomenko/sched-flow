#pragma once

#include <sched-flow/runtime.hpp>

#include <expected>
#include <optional>

namespace sched_flow::runtime_detail {

// Source-private fixture for short development trials. The caller budgets
// four runtime-owned agents and supplies the backing returned by requirements.
// The effective CPU set and sibling topology must stay stable until join.
struct development_smt_config {
  int sibling_cpu;
  unsigned permits;
};

struct development_smt_usage {
  int primary_cpu;
  int sibling_cpu;
  unsigned permit_limit;
  unsigned active_permits;
};

[[nodiscard]] auto development_smt_requirements(runtime_config const &,
                                                development_smt_config) noexcept
    -> std::expected<runtime_layout, initialization_error>;
[[nodiscard]] auto make_development_smt_runtime(runtime_config const &,
                                                development_smt_config) noexcept
    -> std::expected<runtime_owner, initialization_error>;
// The coordinator must keep owner alive during this snapshot. Both CPU lanes
// charge the only physical-core account, so aggregate active is core active.
[[nodiscard]] auto observe_development_smt(runtime_owner const &) noexcept
    -> std::optional<development_smt_usage>;

} // namespace sched_flow::runtime_detail

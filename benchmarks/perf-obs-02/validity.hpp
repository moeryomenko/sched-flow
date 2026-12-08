#pragma once

#include <string_view>

namespace perf_validity {
inline auto reason(bool placement, bool retry_trace, bool counter_trace,
                   bool runtime_phases, bool depth) noexcept
    -> std::string_view {
  if (!placement)
    return "placement_not_verified";

  if (!retry_trace)
    return "retry_trace_overflow";

  if (!counter_trace)
    return "counter_trace_overflow";

  if (!runtime_phases)
    return "runtime_phase_incomplete";

  if (!depth)
    return "requested_overlap_not_proven";

  return {};
}
} // namespace perf_validity

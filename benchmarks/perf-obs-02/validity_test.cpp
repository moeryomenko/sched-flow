#include "validity.hpp"

int main() {
  if (!perf_validity::reason(true, true, true, true, true).empty())
    return 1;

  if (perf_validity::reason(true, true, false, true, true) !=
      "counter_trace_overflow")
    return 2;

  if (perf_validity::reason(true, false, true, true, true) !=
      "retry_trace_overflow")
    return 3;

  if (perf_validity::reason(true, true, true, false, true) !=
      "runtime_phase_incomplete")
    return 4;

  if (perf_validity::reason(true, true, true, true, false) !=
      "requested_overlap_not_proven")
    return 5;

  return 0;
}

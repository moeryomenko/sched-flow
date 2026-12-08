#pragma once

#include <cstdint>
#include <ostream>

namespace perf_batch {
inline void write_actual_work(std::ostream &out, bool verified,
                              std::uint64_t completed_operations,
                              std::uint64_t segments_per_operation,
                              std::uint64_t elements_per_operation) {
  out << "\"actual_segments\":";

  if (verified)
    out << completed_operations * segments_per_operation;
  else
    out << "null";

  out << ",\"actual_logical_bytes\":";

  if (verified)
    out << completed_operations * elements_per_operation * 8;
  else
    out << "null";

  out << ",\"actual_segments_basis\":\"verified_completions_"
         "x_configured_geometry\"";
}
} // namespace perf_batch

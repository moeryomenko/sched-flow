#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace perf_overlap {
struct interval {
  std::uint64_t accepted_by_ns;
  std::uint64_t completed_ns;
};

inline auto requested_depth_proven(std::size_t count, std::size_t requested,
                                   std::size_t observed) noexcept -> bool {
  return requested == 1 || (count >= requested && observed >= requested);
}

// An interval starts after start() returned and ends at the completion
// callback. Intervals that completed before start() returned prove no overlap.
inline auto lower_bound(std::span<const interval> intervals) -> std::size_t {
  std::vector<std::pair<std::uint64_t, int>> events;

  events.reserve(intervals.size() * 2);
  for (const auto &item : intervals) {
    if (item.accepted_by_ns >= item.completed_ns)
      continue;

    events.emplace_back(item.accepted_by_ns, 1);
    events.emplace_back(item.completed_ns, -1);
  }

  std::sort(events.begin(), events.end()); // End precedes start at equal time.
  std::size_t active{}, maximum{};

  for (const auto &[time, delta] : events) {
    (void)time;

    if (delta < 0)
      --active;
    else
      maximum = std::max(maximum, ++active);
  }

  return maximum;
}
} // namespace perf_overlap

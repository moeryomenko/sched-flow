#pragma once

#include "batch.hpp"

#include <sched-flow/memory.hpp>

namespace sched_flow::io::uring {

// Keep only the unsent part of the partial entry and the untouched leases.
// The provider calls this on its private frozen inputs, never a new ring
// publication. Delivery must still wait for native retirement.
inline unsigned
retain_send_suffix(std::span<memory::const_buffer_lease const> inputs,
                   unsigned confirmed,
                   std::span<memory::const_buffer_lease> suffix) noexcept {
  unsigned count = 0;

  for (auto const &input : inputs) {
    const auto size = input.bytes().size();
    if (confirmed >= size) {
      confirmed -= static_cast<unsigned>(size);
      continue;
    }

    if (count == suffix.size())
      control_failure("invalid send bundle suffix capacity");

    const auto bytes = input.slice(confirmed, size - confirmed);
    if (!bytes)
      control_failure("invalid send bundle suffix slice");

    suffix[count++] = *bytes;
    confirmed = 0;
  }

  if (confirmed)
    control_failure("invalid send bundle prefix");

  return count;
}

} // namespace sched_flow::io::uring

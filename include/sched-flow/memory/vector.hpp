#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <sched-flow/memory.hpp>

namespace sched_flow::memory {

// A reusable single-buffer view of an already prepared arena. The arena,
// domain and root must outlive this view and all returned leases. Calls may
// run concurrently under the arena contract. No setup or page preparation is
// performed here. The arena supplies ownership and controls reuse.
class vector_resource {
public:
  vector_resource(arena &backing, std::uint64_t generation) noexcept
      : backing_(&backing), generation_(generation) {}

  // Returns an entire writable lease when it meets the requested minimum
  // capacity and power-of-two alignment. A live lease blocks reuse. This call
  // does not allocate or prepare pages; contention and arena errors propagate.
  [[nodiscard]] auto try_acquire(std::size_t bytes,
                                 std::size_t alignment) noexcept
      -> std::expected<buffer_lease, memory_error>;

private:
  arena *backing_;
  std::uint64_t generation_;
};
} // namespace sched_flow::memory

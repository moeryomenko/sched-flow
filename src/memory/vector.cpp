#include <sched-flow/memory/vector.hpp>

#include <bit>

namespace sched_flow::memory {
auto vector_resource::try_acquire(std::size_t bytes,
                                  std::size_t alignment) noexcept
    -> std::expected<buffer_lease, memory_error> {
  if (bytes == 0 || !std::has_single_bit(alignment))
    return std::unexpected(memory_error::invalid_request);

  auto pending = backing_->try_reserve(generation_);
  if (!pending)
    return std::unexpected(pending.error());

  auto result = pending->materialize();
  if (bytes > result.bytes().size() || alignment > result.alignment())
    return std::unexpected(memory_error::invalid_request);

  return result;
}
} // namespace sched_flow::memory

#include <bit>
#include <cassert>
#include <exception>
#include <limits>
#include <memory>
#include <sched-flow/memory/region.hpp>
#include <utility>

namespace sched_flow::memory {
void *scratch_resource::try_allocate(std::size_t bytes, std::size_t alignment,
                                     allocation_properties) noexcept {
  if (!std::has_single_bit(alignment) ||
      live_ == std::numeric_limits<std::size_t>::max())
    return nullptr;

  if (bytes == 0)
    bytes = 1;

  if (offset_ >= backing_.size())
    return nullptr;

  void *pointer = backing_.data() + offset_;

  const auto address = reinterpret_cast<std::uintptr_t>(pointer);
  if (address > std::numeric_limits<std::uintptr_t>::max() - (alignment - 1))
    return nullptr;

  std::size_t remaining = backing_.size() - offset_;
  if (!std::align(alignment, bytes, pointer, remaining))
    return nullptr;

  offset_ = backing_.size() - remaining + bytes;
  ++live_;

  return pointer;
}
void scratch_resource::deallocate(void *pointer, std::size_t,
                                  std::size_t) noexcept {
  if (pointer) {
    assert(live_ != 0);
    --live_;
  }
}
bool scratch_resource::is_equal(const memory_resource &other) const noexcept {
  return this == &other;
}
bool scratch_resource::rewind(checkpoint point) noexcept {
  if (point.owner_ != this || point.generation_ != generation_ ||
      point.offset_ > offset_ || live_ != 0 || !dependencies_complete() ||
      generation_ == std::numeric_limits<std::uint64_t>::max())
    return false;

  offset_ = point.offset_;
  ++generation_;

  return true;
}
bool scratch_resource::reset() noexcept {
  if (live_ != 0 || !dependencies_complete() ||
      generation_ == std::numeric_limits<std::uint64_t>::max())
    return false;

  offset_ = 0;
  ++generation_;

  return true;
}
flow_resource::dependency flow_resource::retain() noexcept {
  // An overflow would invalidate lifetime accounting; it is a contract error.
  if (dependencies_.load(std::memory_order_relaxed) ==
      std::numeric_limits<std::size_t>::max())
    std::terminate();

  dependencies_.fetch_add(1, std::memory_order_relaxed);

  return dependency(*this);
}
flow_resource::dependency::dependency(dependency &&other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}
flow_resource::dependency &
flow_resource::dependency::operator=(dependency &&other) noexcept {
  if (this != &other) {
    reset();

    owner_ = std::exchange(other.owner_, nullptr);
  }

  return *this;
}
flow_resource::dependency::~dependency() { reset(); }
void flow_resource::dependency::reset() noexcept {
  if (owner_) {
    owner_->dependencies_.fetch_sub(1, std::memory_order_release);
    owner_ = nullptr;
  }
}
} // namespace sched_flow::memory

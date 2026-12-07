#include <sched-flow/memory/resource.hpp>

#include <bit>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>
#include <span>
#include <typeinfo>
#include <vector>
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
#include "worker_heap.hpp"
#endif

namespace sched_flow::memory {
namespace detail {
[[noreturn]] void throw_bad_allocation() { throw std::bad_alloc(); }
} // namespace detail

void *memory_resource::allocate(std::size_t bytes, std::size_t alignment,
                                allocation_properties properties) {
  if (void *result = try_allocate(bytes, alignment, properties))
    return result;

  detail::throw_bad_allocation();
}
void *system_resource::try_allocate(std::size_t bytes, std::size_t alignment,
                                    allocation_properties) noexcept {
  if (!std::has_single_bit(alignment))
    return nullptr;

  if (bytes == 0)
    bytes = 1;
  if (alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__)
    return ::operator new(bytes, std::nothrow);
  return ::operator new(bytes, std::align_val_t(alignment), std::nothrow);
}
void system_resource::deallocate(void *pointer, std::size_t,
                                 std::size_t alignment) noexcept {
  if (alignment <= __STDCPP_DEFAULT_NEW_ALIGNMENT__)
    ::operator delete(pointer);
  else
    ::operator delete(pointer, std::align_val_t(alignment));
}
bool system_resource::is_equal(const memory_resource &other) const noexcept {
  return dynamic_cast<const system_resource *>(&other) != nullptr;
}
memory_resource &default_resource() noexcept {
  static system_resource instance;
  return instance;
}
struct scheduler_resource::state {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  linux_vm::reservation reservation;
  std::vector<detail::slab_directory::entry> entries;
  std::unique_ptr<detail::worker_slab[]> slabs;
  std::unique_ptr<detail::slab_directory> directory;
  std::unique_ptr<detail::worker_heap_control> control;
  std::unique_ptr<detail::worker_heap> heap;
#endif
  std::mutex mutex;
  system_resource system;

  explicit state(std::size_t bytes) {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
    constexpr auto segment = detail::slab_directory::segment_size;
    if (bytes < segment ||
        bytes > std::numeric_limits<std::size_t>::max() - segment)
      return;
    bytes -= bytes % segment;
    auto region = linux_vm::reservation::reserve(bytes, 65536);
    if (!region)
      return;
    reservation = std::move(*region);
    auto count = bytes / segment;
    entries.resize(count);
    slabs = std::make_unique<detail::worker_slab[]>(count);
    directory = std::make_unique<detail::slab_directory>(
        reservation.range().data(), entries);
    control = std::make_unique<detail::worker_heap_control>(
        reservation, *directory, std::span{slabs.get(), count});
    heap = std::make_unique<detail::worker_heap>(*control, this);
#else
    (void)bytes;
#endif
  }
};
scheduler_resource::scheduler_resource(std::size_t bytes)
    : state_(std::make_unique<state>(bytes)) {}
scheduler_resource::~scheduler_resource() = default;
bool scheduler_resource::fixed_available() const noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  return state_->heap != nullptr;
#else
  return false;
#endif
}
std::shared_ptr<scheduler_resource> make_scheduler_resource(std::size_t bytes) {
  return std::make_shared<scheduler_resource>(bytes);
}
void *
scheduler_resource::try_allocate(std::size_t bytes, std::size_t alignment,
                                 allocation_properties properties) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  {
    std::lock_guard lock(state_->mutex);
    if (state_->heap)
      if (auto *p = state_->heap->allocate(bytes, alignment))
        return p;
  }
#endif
  return state_->system.try_allocate(bytes, alignment, properties);
}
void scheduler_resource::deallocate(void *p, std::size_t bytes,
                                    std::size_t alignment) noexcept {
  if (!p)
    return;
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  {
    std::lock_guard lock(state_->mutex);
    auto range = state_->reservation.range();
    auto base = reinterpret_cast<std::uintptr_t>(range.data());
    auto address = reinterpret_cast<std::uintptr_t>(p);
    if (state_->heap && address >= base && address - base < range.size()) {
      state_->heap->deallocate(p);
      return;
    }
  }
#endif
  state_->system.deallocate(p, bytes, alignment);
}
bool scheduler_resource::is_equal(const memory_resource &other) const noexcept {
  return this == &other;
}
void *pmr_resource::do_allocate(std::size_t bytes, std::size_t alignment) {
  return resource_->allocate(bytes, alignment);
}
void pmr_resource::do_deallocate(void *pointer, std::size_t bytes,
                                 std::size_t alignment) {
  resource_->deallocate(pointer, bytes, alignment);
}
bool pmr_resource::do_is_equal(
    const std::pmr::memory_resource &other) const noexcept {
  auto *adapter = dynamic_cast<const pmr_resource *>(&other);
  return adapter && resource_->is_equal(*adapter->resource_);
}
} // namespace sched_flow::memory

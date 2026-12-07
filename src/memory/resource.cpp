#include <sched-flow/memory/resource.hpp>

#include <bit>
#include <new>
#include <typeinfo>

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

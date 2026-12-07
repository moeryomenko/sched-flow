#pragma once

#include <sched-flow/memory/resource.hpp>

#include <memory>
#include <type_traits>
#include <utility>

namespace sched_flow::memory {

// A non-owning typed adapter; storage reuse is controlled by the resource.
template <class T> class object_pool {
public:
  explicit object_pool(memory_resource &resource) noexcept
      : resource_(&resource) {}

  template <class... Args>
  [[nodiscard]] T *try_create(Args &&...args) noexcept(
      std::is_nothrow_constructible_v<T, Args...>) {
    void *storage = resource_->try_allocate(sizeof(T), alignof(T));
    if (!storage)
      return nullptr;

    struct storage_guard {
      memory_resource *resource;
      void *pointer;
      ~storage_guard() {
        if (pointer)
          resource->deallocate(pointer, sizeof(T), alignof(T));
      }
    } guard{resource_, storage};
    T *object = std::construct_at(static_cast<T *>(storage),
                                  std::forward<Args>(args)...);
    guard.pointer = nullptr;

    return object;
  }

  void destroy(T *object) noexcept {
    if (object) {
      std::destroy_at(object);
      resource_->deallocate(object, sizeof(T), alignof(T));
    }
  }

private:
  memory_resource *resource_;
};

} // namespace sched_flow::memory

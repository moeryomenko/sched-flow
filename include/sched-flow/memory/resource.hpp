#pragma once

#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <type_traits>
#include <utility>

namespace sched_flow::memory {

enum class lifetime { task, batch, operation, flow, persistent, unspecified };
enum class domain { general, task, vector, io, shared };
enum class latency_class { normal, sensitive, background };
struct allocation_properties {
  lifetime expected_lifetime = lifetime::unspecified;
  domain memory_domain = domain::general;
  latency_class latency = latency_class::normal;
  bool cross_worker = true;
};

// Resources and their backing state must outlive all allocations and adapters.
class memory_resource {
public:
  virtual ~memory_resource() = default;
  virtual void *allocate(std::size_t bytes, std::size_t alignment,
                         allocation_properties properties = {});
  virtual void *
  try_allocate(std::size_t bytes, std::size_t alignment,
               allocation_properties properties = {}) noexcept = 0;
  virtual void deallocate(void *pointer, std::size_t bytes,
                          std::size_t alignment) noexcept = 0;
  virtual bool is_equal(const memory_resource &other) const noexcept = 0;
};

class system_resource final : public memory_resource {
public:
  void *try_allocate(std::size_t bytes, std::size_t alignment,
                     allocation_properties properties = {}) noexcept override;
  void deallocate(void *pointer, std::size_t bytes,
                  std::size_t alignment) noexcept override;
  bool is_equal(const memory_resource &other) const noexcept override;
};

class cache_budget_domain;

// Extent capacity is optional and rounded down to a 2 MiB multiple.
struct scheduler_resource_options {
  std::size_t slab_bytes = 1048576;
  std::size_t extent_bytes = 0;
};

// Counts are pages; failed advice leaves ownership intact.
struct pressure_progress {
  std::size_t inspected{}, advised{};
  bool supported{}, deferred{}, failed{};
};

enum class allocation_origin { null, slab, extent, system };

// Shared fixed-capacity small-block resource with system fallback. Operations
// are thread-safe and may block. The handle must outlive all allocations; use
// retained_allocator when allocations can outlive their original owner.
namespace detail {
struct adaptive_resource_access;
}

class scheduler_resource final : public memory_resource {
public:
  explicit scheduler_resource(std::size_t slab_bytes = 1048576);
  explicit scheduler_resource(scheduler_resource_options options);
  // Exclusively claims a domain slot until resource destruction. Throws
  // std::invalid_argument for a missing or occupied slot.
  scheduler_resource(scheduler_resource_options options,
                     cache_budget_domain const &domain, std::size_t slot);
  ~scheduler_resource() override;
  // Inspect at most page_budget pages without waiting for the extent lock.
  // May enter the kernel; never call under a scheduler queue or permit lock.
  pressure_progress relieve_pressure(std::size_t page_budget) noexcept;
  bool fixed_available() const noexcept;
  // Pointer must be null or a live allocation from this resource. The caller
  // must prevent concurrent deallocation. Does not allocate, block, or throw.
  [[nodiscard]] allocation_origin origin(const void *pointer) const noexcept;
  scheduler_resource(const scheduler_resource &) = delete;
  scheduler_resource &operator=(const scheduler_resource &) = delete;
  void *try_allocate(std::size_t bytes, std::size_t alignment,
                     allocation_properties properties = {}) noexcept override;
  void deallocate(void *pointer, std::size_t bytes,
                  std::size_t alignment) noexcept override;
  bool is_equal(const memory_resource &other) const noexcept override;

private:
  friend struct detail::adaptive_resource_access;
  struct state;
  std::unique_ptr<state> state_;
};

// May throw std::bad_alloc when constructing the resource. Unsupported or
// unavailable slab reservations use the system allocator.
std::shared_ptr<scheduler_resource>
make_scheduler_resource(std::size_t slab_bytes = 1048576);
std::shared_ptr<scheduler_resource>
make_scheduler_resource(scheduler_resource_options options);

memory_resource &default_resource() noexcept;
namespace detail {
[[noreturn]] void throw_bad_allocation();
}

template <class T> class allocator {
public:
  using value_type = T;
  using propagate_on_container_copy_assignment = std::false_type;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap = std::true_type;
  using is_always_equal = std::false_type;

  allocator() noexcept : resource_(&default_resource()) {}
  explicit allocator(memory_resource &resource) noexcept
      : resource_(&resource) {}
  template <class U>
  allocator(const allocator<U> &other) noexcept
      : resource_(&other.resource()) {}
  [[nodiscard]] T *allocate(std::size_t count) {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
      detail::throw_bad_allocation();

    return static_cast<T *>(resource_->allocate(count * sizeof(T), alignof(T)));
  }
  void deallocate(T *pointer, std::size_t count) noexcept {
    resource_->deallocate(pointer, count * sizeof(T), alignof(T));
  }
  memory_resource &resource() const noexcept { return *resource_; }
  template <class U> bool operator==(const allocator<U> &other) const noexcept {
    return resource_->is_equal(other.resource());
  }

private:
  memory_resource *resource_;
};

// Copies retain the resource through the final allocator deallocation.
// A null handle selects the process-lifetime default resource. Resource
// synchronization and backing-state lifetime are the resource's responsibility.
template <class T> class retained_allocator {
public:
  using value_type = T;
  using propagate_on_container_copy_assignment = std::false_type;
  using propagate_on_container_move_assignment = std::true_type;
  using propagate_on_container_swap = std::true_type;
  using is_always_equal = std::false_type;

  retained_allocator() noexcept = default;
  explicit retained_allocator(
      std::shared_ptr<memory_resource> resource) noexcept
      : resource_(std::move(resource)) {}
  template <class U>
  retained_allocator(const retained_allocator<U> &other) noexcept
      : resource_(other.handle()) {}
  [[nodiscard]] T *allocate(std::size_t count) {
    return allocator<T>{resource()}.allocate(count);
  }
  void deallocate(T *pointer, std::size_t count) noexcept {
    allocator<T>{resource()}.deallocate(pointer, count);
  }
  memory_resource &resource() const noexcept {
    return resource_ ? *resource_ : default_resource();
  }
  std::shared_ptr<memory_resource> handle() const noexcept { return resource_; }
  template <class U>
  bool operator==(const retained_allocator<U> &other) const noexcept {
    return resource().is_equal(other.resource());
  }

private:
  std::shared_ptr<memory_resource> resource_;
};

class pmr_resource final : public std::pmr::memory_resource {
public:
  explicit pmr_resource(sched_flow::memory::memory_resource &resource) noexcept
      : resource_(&resource) {}
  sched_flow::memory::memory_resource &resource() const noexcept {
    return *resource_;
  }

private:
  void *do_allocate(std::size_t bytes, std::size_t alignment) override;
  void do_deallocate(void *pointer, std::size_t bytes,
                     std::size_t alignment) override;
  bool
  do_is_equal(const std::pmr::memory_resource &other) const noexcept override;
  sched_flow::memory::memory_resource *resource_;
};

} // namespace sched_flow::memory

#include "adaptive_resource.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <sched-flow/memory/cache_budget.hpp>
#include <sched-flow/memory/resource.hpp>

#include <bit>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>
#include <span>
#include <stdexcept>
#include <typeinfo>
#include <vector>
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
#include "linux/extent.hpp"
#include "worker_heap.hpp"
#endif

namespace sched_flow::memory {
namespace detail {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
constexpr bool range_contains(std::uintptr_t base, std::size_t size,
                              std::uintptr_t address) noexcept {
  return size != 0 && address >= base && address - base < size;
}
static_assert(!range_contains(100, 0, 100));
static_assert(!range_contains(100, 10, 99));
static_assert(range_contains(100, 10, 100));
static_assert(range_contains(100, 10, 109));
static_assert(!range_contains(100, 10, 110));
#endif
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
  // The slot remains claimed until all slab backing has been destroyed.
  cache_budget_domain::lease budget;
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  linux_vm::reservation reservation;
  linux_vm::extent_manager extent;
  std::span<std::byte> extent_range;
  std::vector<detail::slab_directory::entry> entries;
  std::unique_ptr<detail::worker_slab[]> slabs;
  std::unique_ptr<detail::slab_directory> directory;
  std::unique_ptr<detail::worker_heap_control> control;
  std::unique_ptr<detail::worker_heap> heap;
  std::array<std::mutex, detail::slab_class_count> classes;
  std::atomic<bool> striped{};
#endif
  std::mutex mutex;
  system_resource system;
  adaptive_statistics statistics{adaptive_statistics::disabled};
  adaptive_cache_metrics external_metrics;

  void record_external_allocation(void *p, std::size_t bytes,
                                  bool extent_backed) noexcept {
    if (statistics == adaptive_statistics::disabled)
      return;

    std::lock_guard lock(mutex);

    if (p) {
      ++external_metrics.allocations;

      if (!extent_backed) {
        external_metrics.requested_live += bytes;
        external_metrics.usable_live += std::max(bytes, std::size_t{1});
      }
    } else {
      ++external_metrics.failures;
    }
  }

  void record_external_free(std::size_t bytes, bool extent_backed) noexcept {
    if (statistics == adaptive_statistics::disabled)
      return;

    std::lock_guard lock(mutex);

    ++external_metrics.deallocations;

    if (!extent_backed) {
      external_metrics.requested_live -= bytes;
      external_metrics.usable_live -= std::max(bytes, std::size_t{1});
    }
  }

  explicit state(scheduler_resource_options options,
                 cache_budget_domain::lease grant = {})
      : budget(std::move(grant)) {
    auto bytes = options.slab_bytes;
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
    constexpr std::size_t extent_alignment = std::size_t{2} * 1024 * 1024;

    auto const extent_bytes =
        options.extent_bytes - options.extent_bytes % extent_alignment;
    if (extent_bytes && extent.initialize(extent_bytes, extent_alignment))
      extent_range = extent.range();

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
        reservation, *directory, std::span{slabs.get(), count},
        budget ? budget.capacity() : std::numeric_limits<std::size_t>::max());
    heap = std::make_unique<detail::worker_heap>(*control, this);
#else
    (void)bytes;
#endif
  }
};
scheduler_resource::scheduler_resource(std::size_t bytes)
    : state_(std::make_unique<state>(scheduler_resource_options{bytes, 0})) {}
scheduler_resource::scheduler_resource(scheduler_resource_options options)
    : state_(std::make_unique<state>(options)) {}
scheduler_resource::scheduler_resource(scheduler_resource_options options,
                                       cache_budget_domain const &domain,
                                       std::size_t slot) {
  auto grant = domain.try_acquire(slot);
  if (!grant)
    throw std::invalid_argument("scheduler resource cache slot is unavailable");

  state_ = std::make_unique<state>(options, std::move(grant));
}
scheduler_resource::~scheduler_resource() = default;
std::optional<detail::credit_owner_id> detail::adaptive_resource_access::enable(
    scheduler_resource &resource,
    std::shared_ptr<adaptive_credit_domain> domain, std::size_t slot,
    adaptive_statistics statistics) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  auto &state = *resource.state_;

  if (domain && !state.budget && state.control &&
      !state.striped.load(std::memory_order_acquire) &&
      state.control->can_enable_adaptive()) {
    auto const owner = domain->attach(slot);
    if (owner) {
      state.statistics = statistics;
      state.control->enable_adaptive(std::move(domain), *owner, statistics);
    }

    return owner;
  }
#else
  (void)resource;
  (void)domain;
  (void)slot;
  (void)statistics;
#endif
  return {};
}

std::size_t
detail::adaptive_resource_access::maintain(scheduler_resource &resource,
                                           std::size_t blocks,
                                           std::size_t slabs) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  auto &state = *resource.state_;

  std::lock_guard lock(state.mutex);

  if (state.control && state.control->adaptive()) {
    auto const start = state.control->maintenance_start();
    state.heap->drain_credit(blocks);
    auto const reclaimed = state.heap->reclaim_backing(slabs);
    state.control->maintenance_end(start);

    return reclaimed;
  }
#else
  (void)resource;
  (void)blocks;
  (void)slabs;
#endif
  return 0;
}

std::optional<detail::adaptive_counters>
detail::adaptive_resource_access::counters(
    scheduler_resource const &resource) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  auto &state = *resource.state_;

  std::lock_guard lock(state.mutex);

  if (state.control && state.control->adaptive())
    return state.control->owner_counters();
#else
  (void)resource;
#endif
  return {};
}

adaptive_cache_metrics detail::adaptive_resource_access::metrics(
    scheduler_resource const &resource) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  auto &state = *resource.state_;

  if (state.statistics != adaptive_statistics::disabled) {
    adaptive_cache_metrics result;
    {
      std::lock_guard lock(state.mutex);
      result = state.control->owner_metrics();
      auto const &external = state.external_metrics;

      result.allocations += external.allocations;
      result.deallocations += external.deallocations;
      result.failures += external.failures;
      result.requested_live += external.requested_live;
      result.usable_live += external.usable_live;
      result.purged += external.purged;
    }

    auto const extent = state.extent.statistics();

    result.requested_live += extent.requested_live;
    result.usable_live += extent.usable_live;
    result.mapped += extent.mapped;
    result.free += extent.free;
    result.metadata += extent.metadata;
    result.padding += extent.padding;
    result.retained += extent.retained;

    return result;
  }
#else
  (void)resource;
#endif
  return {};
}

pressure_progress
scheduler_resource::relieve_pressure(std::size_t budget) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  if (!state_->extent_range.empty()) {
    auto const p = state_->extent.purge_incremental(budget);
    if (state_->statistics != adaptive_statistics::disabled) {
      std::lock_guard lock(state_->mutex);
      state_->external_metrics.purged += p.advised * state_->extent.page_size();
      state_->external_metrics.failures += p.failed;
    }

    return {p.inspected, p.advised, true, p.deferred, p.failed};
  }
#else
  (void)budget;
#endif
  return {};
}
bool scheduler_resource::fixed_available() const noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  return state_->heap != nullptr;
#else
  return false;
#endif
}
allocation_origin scheduler_resource::origin(const void *p) const noexcept {
  if (!p)
    return allocation_origin::null;
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  auto contains = [p](std::span<std::byte> range) noexcept {
    auto const base = reinterpret_cast<std::uintptr_t>(range.data());

    auto const address = reinterpret_cast<std::uintptr_t>(p);

    return detail::range_contains(base, range.size(), address);
  };
  if (contains(state_->extent_range))
    return allocation_origin::extent;
  if (contains(state_->reservation.range()))
    return allocation_origin::slab;
#endif
  return allocation_origin::system;
}
std::shared_ptr<scheduler_resource> make_scheduler_resource(std::size_t bytes) {
  return std::make_shared<scheduler_resource>(bytes);
}
std::shared_ptr<scheduler_resource>
make_scheduler_resource(scheduler_resource_options options) {
  return std::make_shared<scheduler_resource>(options);
}
void *
scheduler_resource::try_allocate(std::size_t bytes, std::size_t alignment,
                                 allocation_properties properties) noexcept {
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  if (bytes > 4096 && !state_->extent_range.empty())
    if (auto *p = state_->extent.allocate(bytes, alignment)) {
      state_->record_external_allocation(p, bytes, true);
      return p;
    }
  if (state_->heap) {
    if (!state_->striped.load(std::memory_order_acquire)) {
      std::unique_lock lock(state_->mutex, std::try_to_lock);
      if (!lock.owns_lock()) {
        lock.lock();

        if (!state_->control->adaptive())
          state_->striped.store(true, std::memory_order_release);
      }

      if (!state_->striped.load(std::memory_order_relaxed)) {
        if (auto *p = state_->heap->allocate(bytes, alignment))
          return p;
      }
    }
    if (state_->striped.load(std::memory_order_acquire)) {
      if (const auto cls = detail::slab_class_for(bytes, alignment)) {
        auto &control = *state_->control;
        auto &gate = state_->classes[cls->index];
        {
          std::lock_guard lock(gate);

          if (!control.poisoned_.load(std::memory_order_relaxed))
            if (auto *p = control.allocate_cached(*cls))
              return p;
        }

        // Refills still serialize over the same backing and byte grant.
        std::lock_guard lock(state_->mutex);

        std::lock_guard class_lock(gate);

        if (auto *p = state_->heap->allocate(bytes, alignment))
          return p;
      }
    }
  }
#endif
  auto *p = state_->system.try_allocate(bytes, alignment, properties);
  state_->record_external_allocation(p, bytes, false);

  return p;
}
void scheduler_resource::deallocate(void *p, std::size_t bytes,
                                    std::size_t alignment) noexcept {
  if (!p)
    return;
#ifdef SCHED_FLOW_MEMORY_LINUX_VM
  auto const allocation = origin(p);
  if (allocation == allocation_origin::extent) {
    state_->extent.deallocate(p);
    state_->record_external_free(bytes, true);

    return;
  }
  if (allocation == allocation_origin::slab) {
    if (!state_->striped.load(std::memory_order_acquire)) {
      std::lock_guard lock(state_->mutex);
      if (!state_->striped.load(std::memory_order_relaxed)) {
        auto *slab = static_cast<detail::worker_slab *>(
            state_->directory->lookup_locked(p));
        state_->control->deallocate_slab(slab, p, bytes);

        return;
      }
    }

    // Fixed slabs keep their published directory entries and class through
    // resource destruction. A live block protects its published entry.
    auto *slab =
        static_cast<detail::worker_slab *>(state_->directory->lookup_locked(p));
    std::lock_guard lock(state_->classes[slab->class_index]);
    state_->control->deallocate_slab(slab, p, bytes);

    return;
  }
#endif
  state_->system.deallocate(p, bytes, alignment);
  state_->record_external_free(bytes, false);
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

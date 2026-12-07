#include "adaptive_resource.hpp"
#include "worker_observation.hpp"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <sched-flow/memory/cache_budget.hpp>
#include <sched-flow/memory/worker.hpp>
#include <stdexcept>
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
#include "worker_heap.hpp"
#include <array>
#include <optional>
#endif

namespace sched_flow::memory {
thread_local worker_resource *bound_worker = nullptr;
worker_resource *current_worker_resource() noexcept { return bound_worker; }
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
struct worker_resource::implementation {
  static constexpr std::size_t window = 16 * 1024 * 1024;
  // The slot remains claimed until all slab backing has been destroyed.
  cache_budget_domain::lease budget;
  linux_vm::reservation reservation;
  std::array<detail::slab_directory::entry, window / 16384> entries{};
  std::array<detail::worker_slab, 256> slabs{};
  detail::slab_directory directory;
  detail::worker_heap_control control;
  std::optional<detail::worker_heap> heap;
  std::mutex binding_mutex;
  std::atomic<std::size_t> collected{};
  explicit implementation(linux_vm::reservation &&r) noexcept
      : reservation(std::move(r)),
        directory(reservation.range().data(), entries),
        control(reservation, directory, slabs) {}

  implementation(cache_budget_domain::lease grant,
                 linux_vm::reservation &&r) noexcept
      : budget(std::move(grant)), reservation(std::move(r)),
        directory(reservation.range().data(), entries),
        control(reservation, directory, slabs, budget.capacity()) {}
};
worker_resource::worker_resource() {
  auto reservation =
      linux_vm::reservation::reserve(implementation::window, 65536);
  if (reservation)
    impl_ = std::make_unique<implementation>(std::move(*reservation));
}
worker_resource::worker_resource(cache_budget_domain const &domain,
                                 std::size_t slot) {
  auto grant = domain.try_acquire(slot);
  if (!grant)
    throw std::invalid_argument("worker resource cache slot is unavailable");

  auto reservation =
      linux_vm::reservation::reserve(implementation::window, 65536);
  impl_ = std::make_unique<implementation>(
      std::move(grant),
      reservation ? std::move(*reservation) : linux_vm::reservation{});
}
worker_resource::~worker_resource() {
  if (!impl_)
    return;
  // The resource must be quiescent and unbound. Collect published frees;
  // fail fast if any live allocation remains.
  if (impl_->heap)
    std::abort();
  {
    detail::worker_heap successor(impl_->control, impl_.get());
    while (successor.collect_remote(1024, impl_->slabs.size(), false)) {
    }
  }
}
bool worker_resource::bind() noexcept {
  if (!impl_ || impl_->reservation.range().empty() || bound_worker)
    return false;

  std::lock_guard lock(impl_->binding_mutex);
  if (impl_->heap)
    return false;

  impl_->heap.emplace(impl_->control, impl_.get());
  if (!*impl_->heap) {
    impl_->heap.reset();
    return false;
  }

  bound_worker = this;

  return true;
}
void worker_resource::retire() noexcept {
  if (bound_worker != this)
    return;

  std::lock_guard lock(impl_->binding_mutex);
  if (!impl_->heap)
    return;
  if (impl_->control.adaptive()) {
    auto const start = impl_->control.maintenance_start();
    (void)impl_->heap->collect_remote(64, 4, false);
    impl_->heap->drain_credit(64);
    impl_->control.maintenance_end(start, true);
  }

  impl_->heap.reset();

  bound_worker = nullptr;
}
std::size_t worker_resource::collect(std::size_t blocks,
                                     std::size_t slabs) noexcept {
  if (bound_worker != this)
    return 0;

  auto const start = impl_->control.maintenance_start();

  auto const count = impl_->heap->collect_remote(blocks, slabs);
  if (impl_->control.adaptive()) {
    impl_->heap->drain_credit(blocks);
    (void)impl_->heap->reclaim_backing(slabs);
    impl_->control.maintenance_end(start);
  }
  if (count)
    impl_->collected.fetch_add(count, std::memory_order_relaxed);

  return count;
}
void *worker_resource::try_allocate(std::size_t bytes, std::size_t alignment,
                                    allocation_properties) noexcept {
  if (bound_worker != this)
    return nullptr;

  auto const size =
      impl_->control.adaptive() ? bytes : std::max(bytes, std::size_t{1});

  return impl_->heap->allocate(size, alignment);
}
void worker_resource::deallocate(void *pointer, std::size_t bytes,
                                 std::size_t) noexcept {
  if (!pointer)
    return;
  if (bound_worker == this)
    impl_->heap->deallocate(pointer, bytes);
  else {
    detail::worker_heap::deallocate_remote(impl_->directory, pointer, bytes);
    if (impl_->control.adaptive()) {
      std::lock_guard lock(impl_->binding_mutex);
      if (!impl_->heap) {
        auto const start = impl_->control.maintenance_start();
        detail::worker_heap successor(impl_->control, impl_.get());
        (void)successor.collect_remote(64, impl_->slabs.size(), false);
        successor.drain_credit(64);

        impl_->control.maintenance_end(start, true);
      }
    }
  }
}
std::size_t detail::worker_observation::collected(
    worker_resource const &resource) noexcept {
  return resource.impl_
             ? resource.impl_->collected.load(std::memory_order_relaxed)
             : 0;
}
#else
std::size_t
detail::worker_observation::collected(worker_resource const &) noexcept {
  return 0;
}
struct worker_resource::implementation {
  cache_budget_domain::lease budget;
};
worker_resource::worker_resource() = default;
worker_resource::worker_resource(cache_budget_domain const &domain,
                                 std::size_t slot) {
  auto grant = domain.try_acquire(slot);
  if (!grant)
    throw std::invalid_argument("worker resource cache slot is unavailable");
  impl_ = std::make_unique<implementation>(implementation{std::move(grant)});
}
worker_resource::~worker_resource() = default;
bool worker_resource::bind() noexcept { return false; }
void worker_resource::retire() noexcept {}
std::size_t worker_resource::collect(std::size_t, std::size_t) noexcept {
  return 0;
}
void *worker_resource::try_allocate(std::size_t, std::size_t,
                                    allocation_properties) noexcept {
  return nullptr;
}
void worker_resource::deallocate(void *, std::size_t, std::size_t) noexcept {}
#endif
std::optional<detail::credit_owner_id> detail::adaptive_resource_access::enable(
    worker_resource &resource, std::shared_ptr<adaptive_credit_domain> domain,
    std::size_t slot, adaptive_statistics statistics) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (domain && resource.impl_ && !resource.impl_->heap &&
      !resource.impl_->reservation.range().empty() &&
      resource.impl_->control.can_enable_adaptive()) {
    auto const owner = domain->attach(slot);
    if (owner)
      resource.impl_->control.enable_adaptive(std::move(domain), *owner,
                                              statistics);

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

std::size_t detail::adaptive_resource_access::maintain(
    worker_resource &resource, std::size_t blocks, std::size_t slabs) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (bound_worker == &resource)
    return resource.collect(blocks, slabs);

  if (resource.impl_ && resource.impl_->control.adaptive()) {
    auto &impl = *resource.impl_;

    std::lock_guard lock(impl.binding_mutex);

    if (!impl.heap) {
      auto const start = impl.control.maintenance_start();
      detail::worker_heap successor(impl.control, &impl);
      auto const count = successor.collect_remote(blocks, slabs, false);
      successor.drain_credit(blocks);
      (void)successor.reclaim_backing(slabs);

      impl.control.maintenance_end(start, true);

      return count;
    }
  }
#else
  (void)resource;
  (void)blocks;
  (void)slabs;
#endif
  return 0;
}

detail::adaptive_remote_snapshot detail::adaptive_resource_access::pending(
    worker_resource const &resource) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (resource.impl_ && resource.impl_->control.adaptive())
    return resource.impl_->control.pending();
#else
  (void)resource;
#endif
  return {};
}

std::optional<detail::adaptive_counters>
detail::adaptive_resource_access::counters(
    worker_resource const &resource) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (resource.impl_ && resource.impl_->control.adaptive())
    return resource.impl_->control.counter_sample();
#else
  (void)resource;
#endif
  return {};
}

void detail::adaptive_resource_access::service(
    worker_resource const &resource) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (resource.impl_)
    resource.impl_->control.service();
#else
  (void)resource;
#endif
}

bool detail::adaptive_resource_access::enabled(
    worker_resource const &resource) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  return resource.impl_ && resource.impl_->control.adaptive();
#else
  (void)resource;
  return false;
#endif
}

adaptive_cache_metrics detail::adaptive_resource_access::metrics(
    worker_resource const &resource) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (resource.impl_ && resource.impl_->control.adaptive())
    return resource.impl_->control.metrics_sample();
#else
  (void)resource;
#endif
  return {};
}

void detail::adaptive_resource_access::observe_core(
    worker_resource const &resource,
    std::optional<std::uint64_t> core) noexcept {
#if defined(SCHED_FLOW_MEMORY_LINUX_VM)
  if (resource.impl_)
    resource.impl_->control.observe_core(core);
#else
  (void)resource;
  (void)core;
#endif
}

bool worker_resource::is_equal(memory_resource const &other) const noexcept {
  return this == &other;
}
} // namespace sched_flow::memory

#include <sched-flow/memory.hpp>
#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/cache_budget.hpp>
#include <sched-flow/memory/execution.hpp>
#include <sched-flow/memory/object_pool.hpp>
#include <sched-flow/memory/region.hpp>
#include <sched-flow/memory/resource.hpp>
#include <sched-flow/memory/vector.hpp>
#include <sched-flow/memory/worker.hpp>

#include <array>

#if defined(TEST_WITHOUT_EXCEPTIONS)
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error The memory consumer must be compiled without exceptions
#endif
#elif !defined(__cpp_exceptions) && !defined(_CPPUNWIND)
#error The memory consumer must be compiled with exceptions
#endif

int main() {
  namespace mem = sched_flow::memory;

#if defined(__linux__) && !defined(TEST_WITHOUT_EXCEPTIONS)
  mem::adaptive_cache_options adaptive_options;

  adaptive_options.budget = 64;
  adaptive_options.minimum = 64;
  adaptive_options.maximum = 128;

  mem::adaptive_cache adaptive{adaptive_options};
  auto adaptive_shared = adaptive.shared_resource();

  auto *adaptive_block = adaptive_shared->try_allocate(32, 16);
  if (!adaptive_block || adaptive.usage().committed != 64)
    return 24;

  adaptive_shared->deallocate(adaptive_block, 32, 16);

  adaptive.update(0, true);
  if (adaptive.usage().committed != 0)
    return 25;
#endif

  auto property =
      mem::with_memory_resource(sched_flow::execution::empty_env{}, {});
  if (mem::get_memory_resource(property) ||
      &sched_flow::get_allocator(property).resource() !=
          &mem::default_resource())
    return 23;

  mem::worker_resource worker;
  if (worker.bind()) {
    auto *p = worker.try_allocate(32, 16);
    if (!p)
      return 21;

    worker.deallocate(p, 32, 16);
    worker.retire();
  }

  constexpr std::array budget_slots{mem::cache_budget_slot{},
                                    mem::cache_budget_slot{}};
  mem::cache_budget_domain budget(0, budget_slots);

  mem::worker_resource bounded_worker(budget, 0);
  if (bounded_worker.bind()) {
    if (bounded_worker.try_allocate(32, 16))
      return 26;

    bounded_worker.retire();
  }

  mem::scheduler_resource bounded_shared({}, budget, 1);

  auto *bounded_allocation = bounded_shared.try_allocate(32, 16);
  if (!bounded_allocation || bounded_shared.origin(bounded_allocation) !=
                                 mem::allocation_origin::system)
    return 27;

  bounded_shared.deallocate(bounded_allocation, 32, 16);

  auto opted =
      mem::make_scheduler_resource({1048576, std::size_t{2} * 1024 * 1024});

  auto *large = opted->try_allocate(8192, 64);
  if (!large)
    return 24;
  if (opted->origin(nullptr) != mem::allocation_origin::null ||
      opted->origin(large) == mem::allocation_origin::null)
    return 25;

  (void)opted->relieve_pressure(1);
  opted->deallocate(large, 8192, 64);

  auto fixed = mem::make_scheduler_resource();
  auto shared =
      std::allocate_shared<int>(mem::retained_allocator<int>(fixed), 42);
  fixed.reset();

  if (*shared != 42)
    return 23;

  shared.reset();

  mem::system_resource resource;
  mem::object_pool<int> pool(resource);

  auto *pooled = pool.try_create(42);
  if (!pooled || *pooled != 42)
    return 21;

  pool.destroy(pooled);

  auto *allocation = resource.try_allocate(0, 64);
  if (!allocation)
    return 13;

  resource.deallocate(allocation, 0, 64);

  mem::allocator<int> adapter(resource);
  if (&adapter.resource() != &resource)
    return 14;

  mem::retained_allocator<int> retained_allocator;

  mem::retained_allocator<std::byte> rebound(retained_allocator);
  if (&rebound.resource() != &mem::default_resource())
    return 21;

  auto *retained_memory = retained_allocator.allocate(1);

  *retained_memory = 42;
  if (*retained_memory != 42)
    return 22;

  retained_allocator.deallocate(retained_memory, 1);

  alignas(64) std::array<std::byte, 128> region_backing{};

  mem::scratch_resource scratch(region_backing);
  auto checkpoint = scratch.mark();

  auto *scratch_allocation = scratch.try_allocate(16, 16);
  if (!scratch_allocation || scratch.rewind(checkpoint))
    return 15;

  scratch.deallocate(scratch_allocation, 16, 16);
  if (!scratch.rewind(checkpoint))
    return 16;

  mem::flow_resource flow(region_backing);
  auto dependency = flow.retain();

  auto *flow_allocation = flow.try_allocate(8, 8);
  if (!flow_allocation || flow.reset())
    return 17;

  flow.deallocate(flow_allocation, 8, 8);
  if (flow.reset())
    return 18;

  dependency.reset();

  if (!flow.reset())
    return 19;

  mem::root_account root;
  if (!root.configure(64, 16, 1)) {
    return 1;
  }

  mem::unit_slot slot(root);

  alignas(32) std::array<std::byte, 64> backing{};

  if (mem::rounded_capacity({.bytes = 1, .alignment = 32, .quantum = 16}) !=
      32) {
    return 2;
  }

  mem::reserve_request const request{&slot, backing, 12, 32};

  mem::reservation pending;
  if (!root.try_reserve(std::span{&request, 1}, std::span{&pending, 1})) {
    return 3;
  }

  auto lease = pending.materialize();

  auto part = lease.slice(4, 8, mem::access_mode::read_only);
  if (!part || part->bytes().data() != backing.data() + 4 ||
      part->identity() != lease.identity()) {
    return 4;
  }

  lease.reset();

  auto const live = root.try_usage();
  if (!live || live->retained != 64 || live->reserved != 0 || slot.idle()) {
    return 5;
  }

  part->reset();

  if (!slot.idle()) {
    return 6;
  }

  mem::reclamation_domain domain;

  mem::arena arena(root);

  mem::arena_descriptor const options{.bytes = 24, .alignment = 32};

  auto const layout = arena.requirements(options);
  if (!layout || layout->bytes != 32 || layout->alignment != 32 ||
      !domain.start({.capacity = 32, .max_arenas = 1})) {
    return 7;
  }

  auto const ready = domain.prepare(arena, options, backing);
  if (!ready || domain.used() != 32) {
    return 8;
  }

  mem::vector_resource vectors(arena, ready->generation);

  auto vector = vectors.try_acquire(24, 32);
  if (!vector || vector->bytes().data() != backing.data())
    return 20;

  vector->reset();

  auto result = arena.try_reserve(ready->generation);
  if (!result || !arena.detach_returns() || domain.reclaim() != 0) {
    return 9;
  }

  auto retained = result->materialize();
  if (retained.root() != &root || retained.bytes().size() != options.bytes) {
    return 10;
  }

  retained.reset();

  if (domain.reclaim() != 1 || arena.state() != mem::arena_state::released ||
      !domain.finish() || !root.try_set_cap(0)) {
    return 11;
  }
  if (mem::reclamation_domain::service_supported() &&
      (!domain.start(
           {.max_arenas = 1,
            .policy = mem::reclamation_policy::independent_service}) ||
       !domain.finish())) {
    return 12;
  }

  return 0;
}

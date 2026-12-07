#include "../../src/memory/adaptive_resource.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <sched-flow/memory/cache_budget.hpp>
#include <sched-flow/memory/resource.hpp>
#include <sched-flow/memory/worker.hpp>
#include <stdexcept>
#include <thread>
void check(bool value) {
  if (!value)
    std::abort();
}
namespace {

#if defined(__linux__)
void check_adaptive_resources() {
  namespace memory = sched_flow::memory;

  namespace detail = memory::detail;

  auto domain = std::make_shared<detail::adaptive_credit_domain>(2, 128);

  memory::worker_resource worker;

  memory::scheduler_resource shared{65536};

  auto const worker_id =
      detail::adaptive_resource_access::enable(worker, domain, 0).value();
  auto const shared_id =
      detail::adaptive_resource_access::enable(shared, domain, 1).value();
  check(domain->grow(worker_id, 64) && domain->grow(shared_id, 64));

  check(worker.bind());
  auto *remote = worker.try_allocate(32, 16);
  auto *live = static_cast<char *>(worker.try_allocate(32, 16));

  auto *external = shared.try_allocate(32, 16);
  check(remote && live && external);
  live[0] = 51;

  check(shared.origin(external) == memory::allocation_origin::slab);

  check(domain->snapshot(worker_id)->cached == 64);
  check(domain->snapshot(shared_id)->cached == 64);
  domain->set_budget(0);
  check(domain->request_shrink(worker_id, 0).has_value());
  check(domain->request_shrink(shared_id, 0).has_value());

  std::thread producer([&] { worker.deallocate(remote, 32, 16); });
  producer.join();

  check(detail::adaptive_resource_access::pending(worker).pending_bytes == 32);
  check(worker.collect(1, 256) == 1);
  check(detail::adaptive_resource_access::pending(worker).pending_bytes == 0);
  check(detail::adaptive_resource_access::pending(worker).withheld_bytes == 32);

  check(domain->snapshot(worker_id)->committed == 0 && live[0] == 51);
  check(domain->debt() == 64);

  shared.deallocate(external, 32, 16);
  check(detail::adaptive_resource_access::maintain(shared, 8, 8) == 16384);

  check(domain->debt() == 0);

  worker.retire();
  std::thread successor([&] { worker.deallocate(live, 32, 16); });
  successor.join();

  check(domain->snapshot(worker_id)->cached == 0);

  check(detail::adaptive_resource_access::maintain(worker, 8, 256) == 0);
  check(detail::adaptive_resource_access::pending(worker).withheld_bytes == 0);
  check(worker.bind());
  auto *uncached = worker.try_allocate(32, 16);
  check(uncached && domain->snapshot(worker_id)->cached == 0);
  worker.deallocate(uncached, 32, 16);
  worker.retire();

  // Remote publication and collection overlap while admission is frozen.
  constexpr std::size_t per_thread = 64;

  std::array<void *, 2 * per_thread> blocks{};

  check(worker.bind());
  for (auto &block : blocks) {
    block = worker.try_allocate(32, 16);

    check(block);
  }

  std::barrier start{3};
  auto return_range = [&](std::size_t first) {
    start.arrive_and_wait();

    for (auto i = first; i < first + per_thread; ++i)
      worker.deallocate(blocks[i], 32, 16);
  };
  std::thread a(return_range, 0);
  std::thread b(return_range, per_thread);

  start.arrive_and_wait();

  std::size_t returned = worker.collect(16, 256);

  a.join();

  b.join();

  while (auto const count = worker.collect(16, 256))
    returned += count;

  check(returned == blocks.size());

  check(detail::adaptive_resource_access::pending(worker).pending_bytes == 0);
  check(detail::adaptive_resource_access::pending(worker).withheld_bytes == 0);

  check(domain->snapshot(worker_id)->cached == 0);

  worker.retire();
}
#endif

void check_domain_lifetime() {
  namespace memory = sched_flow::memory;

  std::unique_ptr<memory::scheduler_resource> resource;
  {
    constexpr std::array slots{memory::cache_budget_slot{}};
    memory::cache_budget_domain domain{0, slots};

    bool rejected = false;
    try {
      memory::worker_resource missing{domain, 1};
    } catch (std::invalid_argument const &) {
      rejected = true;
    }

    check(rejected);

    resource = std::make_unique<memory::scheduler_resource>(
        memory::scheduler_resource_options{}, domain, 0);
  }

  auto *p = resource->try_allocate(32, 16);
  check(p && resource->origin(p) == memory::allocation_origin::system);
  resource->deallocate(p, 32, 16);
}

void check_exclusive_claim() {
  namespace memory = sched_flow::memory;

  constexpr std::array slots{memory::cache_budget_slot{}};
  memory::cache_budget_domain domain{0, slots};

  std::barrier both_attempted{2};

  std::atomic<unsigned> winners{};
  auto compete = [&] {
    try {
      memory::scheduler_resource resource{{}, domain, 0};

      winners.fetch_add(1, std::memory_order_relaxed);

      both_attempted.arrive_and_wait();
    } catch (std::invalid_argument const &) {
      both_attempted.arrive_and_wait();
    }
  };
  std::thread first(compete);
  std::thread second(compete);

  first.join();

  second.join();

  check(winners.load(std::memory_order_relaxed) == 1);
}

void check_shared_budget() {
  namespace memory = sched_flow::memory;

  constexpr auto slab = std::size_t{16} * 1024;
  constexpr std::array slots{memory::cache_budget_slot{slab, slab, slab},
                             memory::cache_budget_slot{slab, slab, slab},
                             memory::cache_budget_slot{slab, slab, slab}};
  memory::cache_budget_domain domain{2 * slab, slots};
  memory::scheduler_resource denied{{}, domain, 2};
  auto *denied_allocation = denied.try_allocate(32, 16);
  check(denied_allocation &&
        denied.origin(denied_allocation) == memory::allocation_origin::system);
  denied.deallocate(denied_allocation, 32, 16);

  memory::scheduler_resource shared{{}, domain, 1};
  {
    memory::worker_resource worker{domain, 0};

    std::barrier both_ready{2};
    std::thread owner([&] {
#if defined(__linux__)
      check(worker.bind());
#endif
      both_ready.arrive_and_wait();
#if defined(__linux__)
      auto *p = static_cast<unsigned char *>(worker.try_allocate(32, 16));
      check(p);
      *p = 42;

      check(!worker.try_allocate(256, 16));
      worker.retire();

      check(*p == 42);
      worker.deallocate(p, 32, 16);
      check(worker.bind());
      check(worker.collect(1, 256) == 1);
      check(worker.try_allocate(32, 16) == p);
      worker.deallocate(p, 32, 16);
      worker.retire();
#else
      check(!worker.bind());
#endif
    });
    both_ready.arrive_and_wait();

    auto *p = static_cast<unsigned char *>(shared.try_allocate(32, 16));
    check(p);
    *p = 42;

    auto *fallback = shared.try_allocate(256, 16);
    check(fallback);
#if defined(__linux__)
    check(shared.origin(p) == memory::allocation_origin::slab);
#endif
    check(shared.origin(fallback) == memory::allocation_origin::system);
    (void)shared.relieve_pressure(1);

    check(*p == 42);

    shared.deallocate(fallback, 256, 16);
    shared.deallocate(p, 32, 16);

    owner.join();

    bool rejected = false;
    try {
      memory::scheduler_resource duplicate{{}, domain, 0};
    } catch (std::invalid_argument const &) {
      rejected = true;
    }

    check(rejected);
  }

  memory::scheduler_resource replacement{{}, domain, 0};
  auto *restored = replacement.try_allocate(32, 16);
  check(restored);
#if defined(__linux__)
  check(replacement.origin(restored) == memory::allocation_origin::slab);
#endif
  replacement.deallocate(restored, 32, 16);
}

} // namespace

int main() {
#if defined(__linux__)
  check_adaptive_resources();
#endif
  check_domain_lifetime();

  check_exclusive_claim();

  check_shared_budget();

  check(sched_flow::memory::current_worker_resource() == nullptr);

  sched_flow::memory::worker_resource resource;
#if defined(__linux__)
  check(resource.bind());
  check(sched_flow::memory::current_worker_resource() == &resource);
  check(!resource.bind());
  std::thread outsider([&] {
    check(!resource.try_allocate(32, 16));
    check(resource.collect(1, 1) == 0);
    resource.retire();
    check(!resource.bind());
  });
  outsider.join();

  auto *p = resource.try_allocate(32, 16);
  check(p);

  auto *guard = static_cast<char *>(resource.try_allocate(32, 16));
  check(guard);
  guard[0] = 73;

  std::thread producer([&] { resource.deallocate(p, 32, 16); });
  producer.join();

  // The pending remote free remains in the slab while extent reclaim runs.
  constexpr auto block_size = std::size_t{128} * 1024;
  auto extents =
      sched_flow::memory::make_scheduler_resource({0, 16 * block_size});
  auto *released = extents->try_allocate(block_size, 4096);
  check(released);
  static_cast<char *>(released)[0] = 41;
  extents->deallocate(released, block_size, 4096);
  auto const progress = extents->relieve_pressure(512);

  check(progress.supported && progress.advised > 0 && !progress.failed &&
        !progress.deferred && guard[0] == 73);

  check(resource.collect(0, 1) == 0);
  check(resource.collect(1, 256) == 1);
  check(resource.try_allocate(32, 16) == p);
  resource.deallocate(guard, 32, 16);
  resource.retire();

  check(sched_flow::memory::current_worker_resource() == nullptr);

  std::thread successor([&] {
    resource.deallocate(p, 32, 16);
    check(resource.bind());
    check(resource.collect(1, 256) == 1);
    auto *q = resource.try_allocate(32, 16);
    check(q == p);
    resource.deallocate(q, 32, 16);
    resource.retire();
  });
  successor.join();
#else
  check(!resource.bind());
  check(!resource.try_allocate(32, 16));
#endif
}

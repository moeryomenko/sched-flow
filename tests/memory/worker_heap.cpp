#include "../../src/memory/worker_heap.hpp"
#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <sched.h>
#include <semaphore>
#include <thread>
#include <vector>
namespace m = sched_flow::memory::detail;
namespace vm = sched_flow::memory::linux_vm;
void check(bool v) {
  if (!v)
    std::abort();
}
void check_adaptive_reclaim() {
  auto region = vm::reservation::reserve(65536, 65536);
  check(region.has_value());

  std::array<m::slab_directory::entry, 4> directory_entries{};

  std::array<m::worker_slab, 4> records{};

  m::slab_directory directory(region->range().data(), directory_entries);

  auto domain = std::make_shared<m::adaptive_credit_domain>(1, 0);

  m::worker_heap_control control(*region, directory, records);

  auto const owner = domain->attach(0).value();
  control.enable_adaptive(domain, owner);
  m::worker_heap heap(control, &control);
  auto *original = heap.allocate(32, 16);
  check(original);
  m::worker_heap::deallocate_remote(directory, original);

  check(heap.collect_remote(1, 4) == 1);

  check(control.pending().withheld_bytes == 32);

  auto *uncached = heap.allocate(32, 16);
  check(uncached && uncached != original);

  domain->set_budget(32);
  check(domain->grow(owner, 32));

  check(heap.allocate(32, 16) == original);

  check(control.pending().withheld_bytes == 0);

  domain->set_budget(0);
  check(domain->request_shrink(owner, 0).has_value());

  heap.drain_credit(4);
  heap.deallocate(uncached);
  heap.deallocate(original);

  std::barrier handoff{2};
  std::thread observer([&] {
    auto guard = directory.lookup(original);
    check(static_cast<bool>(guard.get()));

    handoff.arrive_and_wait();
    handoff.arrive_and_wait();
  });
  handoff.arrive_and_wait();

  check(heap.reclaim_backing(4) == 0);

  handoff.arrive_and_wait();

  observer.join();

  check(heap.reclaim_backing(4) == 16384);

  check(!directory.lookup(original).get());

  auto *reused = heap.allocate(32, 16);
  check(reused == original);
  heap.deallocate(reused);
}
void check_partial_remote_credit_and_retirement() {
  auto region = vm::reservation::reserve(65536, 65536);
  check(region.has_value());

  std::array<m::slab_directory::entry, 4> directory_entries{};

  std::array<m::worker_slab, 1> records{};

  m::slab_directory directory(region->range().data(), directory_entries);

  auto domain = std::make_shared<m::adaptive_credit_domain>(1, 0);

  m::worker_heap_control control(*region, directory, records);

  auto const owner = domain->attach(0).value();
  control.enable_adaptive(domain, owner);
  m::worker_heap heap(control, &control);

  std::array<void *, 4> blocks{};
  for (auto &block : blocks) {
    block = heap.allocate(32, 16);

    check(block);
  }
  for (auto block : blocks)
    m::worker_heap::deallocate_remote(directory, block);

  domain->set_budget(64);
  check(domain->grow(owner, 64));

  check(heap.collect_remote(4, 1) == 4);

  auto const pending = control.pending();

  check(pending.pending_bytes == 0 && pending.withheld_bytes == 64);

  check(control.owner_counters().frees == 4);
  check(control.owner_counters().overflows == 2);

  check(domain->snapshot(owner)->cached == 64);

  // The admitted prefix uses valid credits. A second collection takes only
  // one recycled block and leaves the suffix outstanding across retirement.
  check(heap.allocate(32, 16) == blocks[1]);
  check(heap.allocate(32, 16) == blocks[0]);
  m::worker_heap::deallocate_remote(directory, blocks[0]);
  m::worker_heap::deallocate_remote(directory, blocks[1]);

  check(heap.collect_remote(1, 1) == 1);

  check(control.pending().pending_bytes == 32);

  heap.retire();

  check(!control.try_reclaim());

  int next_owner = 0;
  m::worker_heap successor(control, &next_owner);
  check(static_cast<bool>(successor));
  check(successor.collect_remote(2, 1, false) == 1);
  check(successor.collect_remote(2, 1, false) == 0);

  check(control.pending().pending_bytes == 0);
  check(control.pending().withheld_bytes == 96);
  check(control.owner_counters().frees == 6);
  check(control.owner_counters().overflows == 3);

  domain->set_budget(0);
  check(domain->request_shrink(owner, 0).has_value());

  successor.drain_credit(4);
  check(successor.reclaim_backing(1) == 16384);

  check(control.pending().withheld_bytes == 0);
}

int main() {
  check_adaptive_reclaim();

  check_partial_remote_credit_and_retirement();

  constexpr std::size_t window_size = std::size_t{16} * 1024 * 1024;
  auto reservation = vm::reservation::reserve(window_size, 65536);
  check(reservation.has_value());

  std::array<m::slab_directory::entry, window_size / 16384> entries{};

  std::array<m::worker_slab, 256> slabs{};

  m::slab_directory directory(reservation->range().data(), entries);

  int owner = 0, conflict = 0;
  check(directory.insert(reservation->range().data(), 16384, &conflict));
  {
    m::worker_heap_control control(*reservation, directory, slabs);
    m::worker_heap heap(control, &owner);
    check(!heap.allocate(16, 16));

    check(directory.erase(reservation->range().data(), 16384, &conflict));

    check(!heap.allocate(0, 1));
    check(!heap.allocate(4097, 1));
    check(!heap.allocate(1, 3));

    std::vector<void *> blocks;

    for (std::size_t n = 1; n <= 4096; ++n) {
      auto p = heap.allocate(n, 16);
      check(p && reinterpret_cast<std::uintptr_t>(p) % 16 == 0);
      blocks.push_back(p);
    }

    for (auto p : blocks)
      heap.deallocate(p);

    auto p = heap.allocate(32, 16);
    check(p);
    {
      auto ref = directory.lookup(p);
      auto *s = static_cast<m::worker_slab *>(ref.get());
      check(s && s->owner == &owner && s->outstanding == 1);
    }

    auto *contents = static_cast<unsigned char *>(p);
    for (std::size_t i = 0; i < 32; ++i)
      contents[i] = static_cast<unsigned char>(i);

    cpu_set_t oldset;
    CPU_ZERO(&oldset);
    if (sched_getaffinity(0, sizeof(oldset), &oldset) == 0) {
      std::array<int, 2> cpus{-1, -1};
      for (int i = 0; i < CPU_SETSIZE && cpus[1] < 0; ++i) {
        if (CPU_ISSET(i, &oldset)) {
          if (cpus[0] < 0)
            cpus[0] = i;
          else
            cpus[1] = i;
        }
      }
      if (cpus[1] >= 0) {
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(cpus[0], &one);
        check(sched_setaffinity(0, sizeof(one), &one) == 0);

        check(sched_getcpu() == cpus[0]);
        CPU_ZERO(&one);
        CPU_SET(cpus[1], &one);
        check(sched_setaffinity(0, sizeof(one), &one) == 0);

        check(sched_getcpu() == cpus[1]);
      }
      for (std::size_t i = 0; i < 32; ++i)
        check(contents[i] == static_cast<unsigned char>(i));
      {
        auto ref = directory.lookup(p);
        auto *s = static_cast<m::worker_slab *>(ref.get());
        check(s && s->owner == &owner && s->outstanding == 1);
      }

      heap.deallocate(p);
      p = heap.allocate(32, 16);
      check(p);

      check(sched_setaffinity(0, sizeof(oldset), &oldset) == 0);
    }
    heap.deallocate(p);
  }
  for (auto const &slot : entries)
    check(!slot.metadata);
  // A grant admits only complete slabs. Free slots remain charged through
  // retirement and adoption, including when a live block is still present.
  for (std::size_t grant : {std::size_t{0}, std::size_t{16383}}) {
    std::array<m::worker_slab, 2> records{};
    m::worker_heap_control control(*reservation, directory, records, grant);
    m::worker_heap heap(control, &owner);
    check(!heap.allocate(16, 16));

    check(!directory.lookup(reservation->range().data()).get());
  }
  {
    std::array<m::worker_slab, 3> records{};
    m::worker_heap_control control(*reservation, directory, records, 32767);

    void *live = nullptr;
    {
      m::worker_heap heap(control, &owner);
      live = heap.allocate(16, 16);
      check(live);

      check(!heap.allocate(256, 16)); // another 16 KiB slab exceeds grant
      heap.retire();
    }

    m::worker_heap::deallocate_remote(directory, live);

    int successor_id = 0;
    {
      m::worker_heap heap(control, &successor_id);
      check(heap.collect_remote(1, 3) == 1);
      check(!heap.allocate(256, 16));
      auto *reused = heap.allocate(16, 16);
      check(reused);
      heap.deallocate(reused);
    }
  }
  {
    std::array<m::worker_slab, 3> records{};
    m::worker_heap_control control(*reservation, directory, records, 32768);
    m::worker_heap heap(control, &owner);
    auto *first = heap.allocate(16, 16);
    auto *second = heap.allocate(256, 16);
    check(first && second);

    check(!heap.allocate(512, 16)); // 32 KiB slab does not fit
    heap.deallocate(first);
    heap.deallocate(second);
  }
  {
    std::array<m::worker_slab, 1> one_slab{};
    m::worker_heap_control control(*reservation, directory, one_slab);
    m::worker_heap heap(control, &owner);

    std::vector<void *> full;

    while (auto p = heap.allocate(4096, 4096)) {
      check(reinterpret_cast<std::uintptr_t>(p) % 4096 == 0);
      full.push_back(p);
    }

    check(full.size() == 16);

    check(!heap.allocate(4096, 4096));
    heap.deallocate(full.back());
    full.pop_back();

    auto p = heap.allocate(4096, 4096);
    check(p);

    heap.deallocate(p);
    for (auto block : full)
      heap.deallocate(block);
  }
  {
    std::array<m::worker_slab, 70> records{};
    m::worker_heap_control control(*reservation, directory, records);
    m::worker_heap heap(control, &owner);

    std::array<void *, 65 * 16 + 1> blocks{};
    for (auto &block : blocks) {
      block = heap.allocate(4096, 16);

      check(block != nullptr);
    }

    std::binary_semaphore posted{0}, republish{0};
    std::thread producer([&] {
      m::worker_heap::deallocate_remote(directory, blocks.back());

      posted.release();

      republish.acquire();

      m::worker_heap::deallocate_remote(directory, blocks.back());
    });
    posted.acquire();

    check(heap.collect_remote(1, 1) == 1);
    check(heap.collect_remote(1, 1) == 0);
    check(heap.allocate(4096, 16) == blocks.back());

    republish.release();

    producer.join();

    check(heap.collect_remote(1, 1) == 1);

    check(heap.collect_remote(1, 1) == 0);
    for (auto *block : std::span{blocks}.first(blocks.size() - 1))
      heap.deallocate(block);
  }
  {
    std::array<m::worker_slab, 1> remote_slabs{};
    m::worker_heap_control control(*reservation, directory, remote_slabs);
    m::worker_heap heap(control, &owner);

    std::array<void *, 512> blocks{};
    for (auto &block : blocks) {
      block = heap.allocate(32, 16);

      check(block);
    }

    m::worker_heap::deallocate_remote(directory, blocks[0]);
    m::worker_heap::deallocate_remote(directory, blocks[1]);

    check(heap.collect_remote(1, 1) == 1);
    check(heap.allocate(32, 16) == blocks[0]);
    check(heap.collect_remote(1, 1) == 1);
    check(heap.allocate(32, 16) == blocks[1]);

    std::atomic<bool> start{false};

    std::atomic<unsigned> done{0};

    std::array<std::thread, 4> producers;
    for (std::size_t t = 0; t < producers.size(); ++t) {
      producers[t] = std::thread([&, t] {
        while (!start.load(std::memory_order_acquire))
          std::this_thread::yield();

        for (std::size_t i = t; i < blocks.size(); i += producers.size())
          m::worker_heap::deallocate_remote(directory, blocks[i]);

        done.fetch_add(1, std::memory_order_release);
      });
    }

    check(heap.collect_remote(64, 4) == 0); // publication deliberately delayed
    check(!heap.allocate(32, 16));

    start.store(true, std::memory_order_release);

    std::size_t collected = 0;
    while (done.load(std::memory_order_acquire) != producers.size())
      collected += heap.collect_remote(7, 2);
    for (auto &producer : producers)
      producer.join();

    while (collected < blocks.size()) {
      auto const count = heap.collect_remote(7, 2);
      check(count <= 7);
      collected += count;
    }

    check(collected == blocks.size());
    for (auto &block : blocks) {
      block = heap.allocate(32, 16);

      check(block);
    }
    for (auto block : blocks)
      heap.deallocate(block);
  }
  {
    std::array<m::worker_slab, 1> records{};
    m::worker_heap_control control(*reservation, directory, records);

    void *block = nullptr;
    {
      m::worker_heap old(control, &owner);
      block = old.allocate(32, 16);
      check(block);

      old.retire();
      check(!old.allocate(32, 16));

      check(!control.try_reclaim()); // live block protects the endpoint
    }

    m::worker_heap::deallocate_remote(directory, block);

    check(!control.try_reclaim()); // pending block is still outstanding
    int next = 0;
    {
      std::atomic<int> ready{0}, winners{0};

      std::atomic<bool> release{false};

      std::array<int, 2> identities{};

      std::array<std::thread, 2> candidates;
      for (std::size_t i = 0; i < candidates.size(); ++i)
        candidates[i] = std::thread([&, i] {
          m::worker_heap candidate(control, &identities[i]);
          if (candidate)
            winners.fetch_add(1);

          ready.fetch_add(1);

          while (!release.load())
            std::this_thread::yield();
        });

      while (ready.load() != 2)
        std::this_thread::yield();

      check(winners.load() == 1);

      release.store(true);

      for (auto &candidate : candidates)
        candidate.join();
    }
    {
      m::worker_heap successor(control, &next);
      check(static_cast<bool>(successor));

      m::worker_heap competitor(control, &owner);
      check(!competitor);

      check(successor.collect_remote(1, 1) == 1);
      check(successor.allocate(32, 16) == block);
      successor.deallocate(block);
      successor.retire();
    }
    {
      std::atomic<bool> held{false}, release{false};

      std::thread reader([&] {
        auto guard = directory.lookup(block);
        check(guard.get());

        held.store(true);

        while (!release.load())
          std::this_thread::yield();
      });
      while (!held.load())
        std::this_thread::yield();

      check(!control.try_reclaim());

      release.store(true);

      reader.join();
    }

    check(control.try_reclaim());
    m::worker_heap after_reclaim(control, &next);
    check(!after_reclaim);
  }
}

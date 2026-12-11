#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <sched-flow/memory/cache_budget.hpp>
#include <sched-flow/memory/resource.hpp>
#include <thread>
#include <utility>
#include <vector>

namespace mem = sched_flow::memory;
class failing final : public mem::memory_resource {
public:
  void *try_allocate(std::size_t, std::size_t,
                     mem::allocation_properties) noexcept override {
    return nullptr;
  }
  void deallocate(void *, std::size_t, std::size_t) noexcept override {}
  bool is_equal(const mem::memory_resource &other) const noexcept override {
    return this == &other;
  }
};
class observed_resource final : public mem::memory_resource {
public:
  explicit observed_resource(bool &destroyed) : destroyed_(destroyed) {}
  ~observed_resource() override { destroyed_ = true; }
  void *try_allocate(std::size_t n, std::size_t a,
                     mem::allocation_properties p) noexcept override {
    return system_.try_allocate(n, a, p);
  }
  void deallocate(void *p, std::size_t n, std::size_t a) noexcept override {
    system_.deallocate(p, n, a);
  }
  bool is_equal(const mem::memory_resource &other) const noexcept override {
    return this == &other;
  }

private:
  bool &destroyed_;
  mem::system_resource system_;
};

int test_concurrent_shared_slab_resource() {
  constexpr std::size_t thread_count = 4;

  constexpr std::size_t allocations_per_thread = 512;

  constexpr std::array<std::size_t, 9> sizes{16,  32,   64,   128, 256,
                                             512, 1024, 2048, 4096};

  struct allocation_record {
    std::byte *pointer{};
    std::size_t size{};
    std::byte witness{};
  };

  auto resource = mem::make_scheduler_resource(std::size_t{4} * 1024 * 1024);
  const bool slab_available = resource->fixed_available();

  std::array<std::vector<allocation_record>, thread_count> allocations;

  std::barrier phase{static_cast<std::ptrdiff_t>(thread_count)};

  std::atomic_bool valid{true};

  std::array<std::thread, thread_count> threads;
  for (std::size_t id = 0; id < thread_count; ++id) {
    threads[id] = std::thread([&, id] {
      auto &local = allocations[id];

      local.reserve(allocations_per_thread);
      for (std::size_t index = 0; index < allocations_per_thread; ++index) {
        auto const size = sizes[(index * 5 + id) % sizes.size()];
        auto *pointer =
            static_cast<std::byte *>(resource->try_allocate(size, 16));

        auto const witness = std::byte((index + id * 31) % 251);

        if (!pointer || reinterpret_cast<std::uintptr_t>(pointer) % 16 != 0) {
          valid.store(false, std::memory_order_relaxed);
        } else {
          pointer[0] = witness;
          pointer[size - 1] = witness ^ std::byte{0xa5};
        }

        local.push_back({pointer, size, witness});
      }

      phase.arrive_and_wait();

      auto const &remote = allocations[(id + 1) % thread_count];
      // Refill a new class while other threads return objects from old slabs.
      constexpr std::size_t refill_size = 1536;

      constexpr std::size_t refill_count = 64;

      std::array<std::byte *, refill_count> refills{};

      const auto refill_tag = [id](std::size_t index) {
        return std::byte((id * refill_count + index) % 251);
      };

      for (std::size_t index = 0; index < remote.size(); ++index) {
        if (index < refills.size()) {
          auto *pointer =
              static_cast<std::byte *>(resource->try_allocate(refill_size, 16));

          refills[index] = pointer;
          if (!pointer || (slab_available && resource->origin(pointer) !=
                                                 mem::allocation_origin::slab))
            valid.store(false, std::memory_order_relaxed);
          if (pointer)
            pointer[0] = refill_tag(index);
        }

        auto const &record = remote[index];

        if (!record.pointer)
          continue;

        if (record.pointer[0] != record.witness ||
            record.pointer[record.size - 1] !=
                (record.witness ^ std::byte{0xa5}))
          valid.store(false, std::memory_order_relaxed);

        resource->deallocate(record.pointer, record.size, 16);
      }

      for (std::size_t index = 0; index < refills.size(); ++index) {
        if (auto *pointer = refills[index]) {
          if (pointer[0] != refill_tag(index))
            valid.store(false, std::memory_order_relaxed);

          resource->deallocate(pointer, refill_size, 16);
        }
      }

      phase.arrive_and_wait();
    });
  }

  for (auto &thread : threads)
    thread.join();

  return valid.load(std::memory_order_relaxed) ? 0 : 41;
}

#ifdef SCHED_FLOW_TEST_LINUX_VM
int test_shared_slab_grant() {
  constexpr std::size_t slab = 16 * 1024;
  constexpr std::array grants{mem::cache_budget_slot{slab, slab, slab}};
  mem::cache_budget_domain budget{slab, grants};

  mem::scheduler_resource resource{{}, budget, 0};
  if (!resource.fixed_available())
    return 0;

  constexpr std::array<std::size_t, 2> sizes{16, 32};

  std::array<std::byte *, sizes.size()> blocks{};

  std::barrier start{static_cast<std::ptrdiff_t>(sizes.size())};

  std::array<std::thread, sizes.size()> producers;
  for (std::size_t i = 0; i != sizes.size(); ++i) {
    producers[i] = std::thread([&, i] {
      start.arrive_and_wait();

      blocks[i] = static_cast<std::byte *>(resource.try_allocate(sizes[i], 16));
      if (blocks[i])
        blocks[i][0] = std::byte{static_cast<unsigned char>(i)};
    });
  }

  for (auto &producer : producers)
    producer.join();

  unsigned slab_blocks{};

  bool valid = true;

  for (std::size_t i = 0; i != sizes.size(); ++i) {
    if (!blocks[i]) {
      valid = false;
      continue;
    }

    slab_blocks += resource.origin(blocks[i]) == mem::allocation_origin::slab;
    valid &= blocks[i][0] == std::byte{static_cast<unsigned char>(i)};
    resource.deallocate(blocks[i], sizes[i], 16);
  }

  return valid && slab_blocks == 1 ? 0 : 42;
}

int test_fragmented_extent_fallback() {
  constexpr auto block = std::size_t{256} * 1024;
  constexpr std::size_t capacity = 8 * block;
  auto resource = mem::make_scheduler_resource({0, capacity});
  // A disabled slab heap does not prevent allocation from the extent arena.
  if (resource->fixed_available() || !resource->relieve_pressure(0).supported)
    return 40;

  std::array<void *, 8> slots{};

  std::uintptr_t base = 0;

  for (std::size_t i = 0; i < slots.size(); ++i) {
    slots[i] = resource->try_allocate(block, block);

    auto const address = reinterpret_cast<std::uintptr_t>(slots[i]);
    if (i == 0)
      base = address;
    if (!slots[i] || address % block || address - base != i * block)
      return 41;
  }

  auto outside_arena = [base](void *p) {
    auto const address = reinterpret_cast<std::uintptr_t>(p);
    return p && address % block == 0 && address - base >= capacity;
  };

  auto *overflow = resource->try_allocate(block, block);
  if (!outside_arena(overflow))
    return 48;

  resource->deallocate(overflow, block, block);
  auto const full = resource->relieve_pressure(capacity);

  if (full.inspected == 0 || full.advised != 0 || full.failed || full.deferred)
    return 42;

  for (auto const i : {1U, 3U, 5U}) {
    resource->deallocate(slots[i], block, block);
    slots[i] = nullptr;
  }

  auto const fragmented = resource->relieve_pressure(capacity);

  if (fragmented.advised == 0 || fragmented.failed || fragmented.deferred)
    return 43;

  auto *fallback = resource->try_allocate(2 * block, block);
  if (!outside_arena(fallback))
    return 44;

  static_cast<char *>(fallback)[0] = 51;

  auto const during_fallback = resource->relieve_pressure(capacity);

  if (during_fallback.advised != fragmented.advised || during_fallback.failed ||
      during_fallback.deferred || static_cast<char *>(fallback)[0] != 51)
    return 45;

  resource->deallocate(fallback, 2 * block, block);
  resource->deallocate(slots[2], block, block);
  slots[2] = nullptr;

  auto *merged = resource->try_allocate(3 * block, block);
  if (reinterpret_cast<std::uintptr_t>(merged) != base + block)
    return 46;

  resource->deallocate(merged, 3 * block, block);

  for (auto *slot : slots)
    if (slot)
      resource->deallocate(slot, block, block);

  auto const empty = resource->relieve_pressure(capacity);

  if (empty.advised != full.inspected || empty.failed || empty.deferred)
    return 47;

  return 0;
}
#endif

int main() {
  if (auto const status = test_concurrent_shared_slab_resource())
    return status;
#ifdef SCHED_FLOW_TEST_LINUX_VM
  if (auto const status = test_shared_slab_grant())
    return status;

  if (auto const status = test_fragmented_extent_fallback())
    return status;
#endif
  auto extent =
      mem::make_scheduler_resource({65536, std::size_t{2} * 1024 * 1024});
  if (extent->origin(nullptr) != mem::allocation_origin::null)
    return 36;

  auto pressure = extent->relieve_pressure(1);
#ifdef SCHED_FLOW_TEST_LINUX_VM
  if (!pressure.supported || pressure.inspected != 1)
    return 30;
#endif
  auto *extent_live = extent->try_allocate(8192, 4096);
  if (!extent_live)
    return 31;

#ifdef SCHED_FLOW_TEST_LINUX_VM
  if (extent->origin(extent_live) != mem::allocation_origin::extent)
    return 37;
#else
  if (extent->origin(extent_live) != mem::allocation_origin::system)
    return 37;
#endif
  static_cast<char *>(extent_live)[0] = 42;
  pressure = extent->relieve_pressure(1024);

  if (static_cast<char *>(extent_live)[0] != 42 || pressure.failed)
    return 32;

  extent->deallocate(extent_live, 8192, 4096);

  auto *extent_reused = extent->try_allocate(8192, 4096);
  if (!extent_reused || (pressure.supported && extent_reused != extent_live))
    return 33;

  extent->deallocate(extent_reused, 8192, 4096);

  auto *overflow = extent->try_allocate(3 * 1024 * 1024, 64);
  if (!overflow)
    return 35;
  if (extent->origin(overflow) != mem::allocation_origin::system)
    return 38;

  extent->deallocate(overflow, 3 * 1024 * 1024, 64);

  auto fixed = mem::make_scheduler_resource(65536);
  if (fixed->relieve_pressure(1).supported)
    return 34;
#ifdef SCHED_FLOW_TEST_LINUX_VM
  if (!fixed->fixed_available())
    return 20;
#endif
  auto *first = fixed->try_allocate(32, 16);
  if (!first)
    return 14;

  auto expected = fixed->fixed_available() ? mem::allocation_origin::slab
                                           : mem::allocation_origin::system;
  if (fixed->origin(first) != expected)
    return 39;

  bool concurrent_ok = false;

  std::thread reader([&] {
    concurrent_ok = true;
    for (int i = 0; i != 1000; ++i)
      concurrent_ok &= fixed->origin(first) == expected;
  });
  for (int i = 0; i != 1000; ++i) {
    auto *other = fixed->try_allocate(32, 16);
    if (other)
      fixed->deallocate(other, 32, 16);
  }

  reader.join();

  if (!concurrent_ok)
    return 40;

  std::thread remote([&] { fixed->deallocate(first, 32, 16); });
  remote.join();

  auto *reused = fixed->try_allocate(32, 16);
  if (fixed->fixed_available() && reused != first)
    return 15;

  auto fallback = mem::make_scheduler_resource(0);
  if (fallback->fixed_available())
    return 19;

  fixed->deallocate(reused, 32, 16);

  auto *large = fixed->try_allocate(100000, 64);
  if (!large || reinterpret_cast<std::uintptr_t>(large) % 64)
    return 16;

  fixed->deallocate(large, 100000, 64);
  std::weak_ptr<mem::scheduler_resource> fixed_weak = fixed;
  auto fixed_value =
      std::allocate_shared<int>(mem::retained_allocator<int>(fixed), 73);
  fixed.reset();

  if (fixed_weak.expired() || *fixed_value != 73)
    return 17;

  fixed_value.reset();

  if (!fixed_weak.expired())
    return 18;

  bool destroyed = false;
  auto resource = std::make_shared<observed_resource>(destroyed);
  std::weak_ptr<observed_resource> weak = resource;
  auto value =
      std::allocate_shared<int>(mem::retained_allocator<int>(resource), 42);
  resource.reset();

  if (weak.expired() || *value != 42)
    return 12;

  value.reset();

  if (!destroyed || !weak.expired())
    return 13;

  mem::system_resource system, other;
  for (auto alignment : {std::size_t{1}, std::size_t{64}, std::size_t{4096}}) {
    auto *p = system.try_allocate(0, alignment);
    if (!p || reinterpret_cast<std::uintptr_t>(p) % alignment)
      return 1;

    system.deallocate(p, 0, alignment);
  }

  if (system.try_allocate(std::numeric_limits<std::size_t>::max(), 64))
    return 11;
  if (system.try_allocate(1, 0) || system.try_allocate(1, 3))
    return 2;
  if (!system.is_equal(other))
    return 3;

  failing failure;
  if (system.is_equal(failure) || failure.try_allocate(1, 1, {}) != nullptr)
    return 4;
  try {
    (void)failure.allocate(1, 1);
    return 5;
  } catch (const std::bad_alloc &) {
  }

  mem::allocator<int> a(system), b(other), c(failure);
  if (!(a == b) || a == c)
    return 6;
  try {
    (void)a.allocate(std::numeric_limits<std::size_t>::max());
    return 7;
  } catch (const std::bad_alloc &) {
  }

  std::vector<int, mem::allocator<int>> x(a), y(c);
  x.push_back(42);

  y = std::move(x);
  if (y[0] != 42 || !(y.get_allocator() == a))
    return 8;

  mem::pmr_resource pa(system), pb(other), pc(failure);
  if (!(pa == pb) || pa == pc)
    return 9;

  std::pmr::vector<int> v(&pa);

  v.push_back(11);
  if (v[0] != 11)
    return 10;
}

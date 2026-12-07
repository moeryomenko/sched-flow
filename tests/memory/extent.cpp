#include "../../src/memory/linux/extent.hpp"

#include <array>
#include <barrier>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <source_location>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

using sched_flow::memory::linux_vm::extent_manager;
void require(bool ok,
             std::source_location where = std::source_location::current()) {
  if (!ok) {
    std::fprintf(stderr, "%s:%u: extent check failed\n", where.file_name(),
                 where.line());
    std::abort();
  }
}
struct faults {
  bool metadata = false;
  bool protect = false;
  void *reservation = nullptr;
};
auto fail_metadata(void *context, std::span<std::byte> mapping) noexcept
    -> bool {
  auto &state = *static_cast<faults *>(context);

  state.reservation = mapping.data();

  return state.metadata;
}
auto fail_protect(void *context) noexcept -> bool {
  return static_cast<faults *>(context)->protect;
}
void *advised_address{};
std::size_t advised_bytes{};
auto record_advice(void *address, std::size_t bytes, int) -> int {
  advised_address = address;
  advised_bytes = bytes;

  return 0;
}
auto fail_advice(void *, std::size_t, int) -> int {
  errno = EIO;
  return -1;
}
auto same(sched_flow::memory::linux_vm::extent_statistics a,
          sched_flow::memory::linux_vm::extent_statistics b) -> bool {
  return a.mapped == b.mapped && a.requested_live == b.requested_live &&
         a.usable_live == b.usable_live && a.free == b.free &&
         a.metadata == b.metadata && a.padding == b.padding &&
         a.retained == b.retained;
}
void fragmentation_and_recovery(std::size_t page) {
  constexpr std::size_t slots = 8;
  constexpr std::array<std::size_t, 3> holes{1, 3, 5};
  auto const block_size = 2 * page;
  extent_manager manager;
  require(manager.initialize(slots * block_size, 4 * page));
  auto const initial = manager.statistics();
  auto *base = manager.range().data();
  std::array<std::byte *, slots> blocks{};
  auto write = [page, block_size](std::byte *ptr, std::size_t pattern) {
    volatile std::byte *access = ptr;
    for (std::size_t offset = 0; offset < block_size; offset += page)
      access[offset] = static_cast<std::byte>(pattern + offset / page);
  };
  auto verify = [page, block_size](std::byte const *ptr, std::size_t pattern) {
    std::byte const volatile *access = ptr;
    for (std::size_t offset = 0; offset < block_size; offset += page) {
      auto const expected = static_cast<std::byte>(pattern + offset / page);
      require(access[offset] == expected);
    }
  };
  for (std::size_t i = 0; i < slots; ++i) {
    blocks[i] =
        static_cast<std::byte *>(manager.allocate(block_size, block_size));
    require(blocks[i] == base + i * block_size);
    write(blocks[i], 2 * i + 1);
  }
  auto const full = manager.statistics();
  require(full.free == 0 && full.requested_live == slots * block_size &&
          full.usable_live == full.requested_live);
  auto const occupied = manager.purge_incremental(2 * slots, fail_advice);
  require(occupied.inspected == 2 * slots && occupied.advised == 0 &&
          !occupied.failed && !occupied.deferred);
  for (auto i : holes) {
    manager.deallocate(blocks[i]);
    blocks[i] = nullptr;
  }

  auto const fragmented = manager.statistics();
  require(fragmented.free == holes.size() * block_size);
  require(!manager.allocate(2 * block_size, block_size));
  require(!manager.allocate(block_size, 2 * block_size));
  require(same(fragmented, manager.statistics()));

  auto const purged = manager.purge_incremental(2 * slots);
  require(purged.inspected == 2 * slots && purged.advised == 2 * holes.size() &&
          !purged.failed && !purged.deferred);
  for (std::size_t i = 0; i < slots; ++i)
    if (blocks[i])
      verify(blocks[i], 2 * i + 1);
  require(same(fragmented, manager.statistics()));

  for (auto i : holes) {
    blocks[i] =
        static_cast<std::byte *>(manager.allocate(block_size, block_size));
    require(blocks[i] == base + i * block_size);
    write(blocks[i], 2 * i + 101);
    verify(blocks[i], 2 * i + 101);
  }
  require(same(full, manager.statistics()));
  for (std::size_t i = 0; i < slots; ++i)
    if (i != 1 && i != 3 && i != 5)
      verify(blocks[i], 2 * i + 1);

  for (auto const i : {1U, 2U, 3U}) {
    manager.deallocate(blocks[i]);
    blocks[i] = nullptr;
  }
  auto *merged = manager.allocate(3 * block_size, block_size);
  require(merged == base + block_size);
  require(same(full, manager.statistics()));
  manager.deallocate(merged);
  for (auto *block : blocks)
    if (block)
      manager.deallocate(block);
  require(same(initial, manager.statistics()));
}

struct advice_pause {
  std::byte *expected_address;
  std::size_t expected_bytes;
  std::barrier<> entered{2};
  std::barrier<> resume{2};
};

thread_local advice_pause *active_pause{};

auto pause_advice(void *address, std::size_t bytes, int mode) -> int {
  require(active_pause && address == active_pause->expected_address &&
          bytes == active_pause->expected_bytes && mode == MADV_DONTNEED);
  active_pause->entered.arrive_and_wait();
  active_pause->resume.arrive_and_wait();
  return madvise(address, bytes, mode);
}

void concurrent_recovery(std::size_t page) {
  extent_manager manager;
  require(manager.initialize(2 * page, page));
  auto *guard = static_cast<std::byte *>(manager.allocate(page, page));
  auto *hole = static_cast<std::byte *>(manager.allocate(page, page));
  require(guard == manager.range().data() && hole == guard + page);
  guard[0] = std::byte{19};
  hole[0] = std::byte{23};
  manager.deallocate(hole);

  advice_pause pause{hole, page};
  std::thread reclaim([&] {
    active_pause = &pause;
    auto const progress = manager.purge_incremental(2, pause_advice);
    require(progress.inspected == 2 && progress.advised == 1 &&
            !progress.failed && !progress.deferred);
  });
  pause.entered.arrive_and_wait();
  auto const busy = manager.purge_incremental(2, fail_advice);
  require(busy.deferred && busy.inspected == 0 && busy.advised == 0 &&
          !busy.failed);
  std::barrier allocation_ready{2};
  std::thread allocate([&] {
    allocation_ready.arrive_and_wait();
    auto *recovered = static_cast<std::byte *>(manager.allocate(page, page));
    require(recovered == hole);
    recovered[0] = std::byte{47};
    require(recovered[0] == std::byte{47} && guard[0] == std::byte{19});
    manager.deallocate(recovered);
  });
  allocation_ready.arrive_and_wait();
  pause.resume.arrive_and_wait();
  reclaim.join();
  allocate.join();
  require(guard[0] == std::byte{19});
  manager.deallocate(guard);
  auto const final = manager.statistics();
  require(final.requested_live == 0 && final.usable_live == 0 &&
          final.free == 2 * page);
}

int main() {
  auto const raw_page = sysconf(_SC_PAGESIZE);
  require(raw_page > 0);
  auto const page = static_cast<std::size_t>(raw_page);
  fragmentation_and_recovery(page);
  concurrent_recovery(page);
  faults state{true, false, nullptr};
  extent_manager manager({&state, fail_metadata, fail_protect});
  require(!manager.initialize(
      std::numeric_limits<std::size_t>::max() / 2 / page * page, page));
  require(same(manager.statistics(), {}));
  require(!manager.initialize(page * 8, page * 4));
  require(same(manager.statistics(), {}));

  unsigned char resident{};
  errno = 0;
  require(mincore(state.reservation, page, &resident) == -1 && errno == ENOMEM);
  state.metadata = false;

  require(!manager.initialize(0, page));
  require(manager.initialize(page * 8, page * 4));
  auto initial = manager.statistics();

  require(initial.free == page * 8 && initial.retained == initial.free);
  require(initial.mapped == page * 8 + initial.padding && initial.metadata > 0);
  require(!manager.allocate(0, page));
  require(!manager.allocate(1, 3));
  require(!manager.allocate(std::numeric_limits<std::size_t>::max(), page));

  state.protect = true;

  require(!manager.allocate(page + 1, page * 4));
  require(same(manager.statistics(), initial));

  state.protect = false;

  auto *a = manager.allocate(page + 1, page * 4);
  auto *b = manager.allocate(page * 2, page);
  require(a && b && reinterpret_cast<std::uintptr_t>(a) % (page * 4) == 0);

  auto live = manager.statistics();

  require(live.requested_live == page * 3 + 1 && live.usable_live == page * 4);
  require(live.free == page * 4 && !manager.release());
  auto zero = manager.purge_incremental(0, record_advice);

  require(zero.inspected == 0 && zero.advised == 0 && !zero.deferred &&
          !zero.failed && !advised_address);

  auto live_scan = manager.purge_incremental(4, record_advice);

  require(live_scan.inspected == 4 && live_scan.advised == 0 &&
          !live_scan.failed && !advised_address);

  auto free_scan = manager.purge_incremental(2, record_advice);

  require(free_scan.inspected == 2 && free_scan.advised == 2 &&
          advised_address == static_cast<std::byte *>(a) + 4 * page &&
          advised_bytes == 2 * page);

  auto failed = manager.purge_incremental(2, fail_advice);

  require(failed.inspected == 2 && failed.advised == 0 && failed.failed);

  require(same(manager.statistics(), live));
  auto *after_failure = manager.allocate(page * 4, page);
  require(after_failure == static_cast<std::byte *>(a) + 4 * page);
  manager.deallocate(after_failure);
  require(same(manager.statistics(), live));
  manager.deallocate(a);
  manager.deallocate(b);
  auto wrapped = manager.purge_incremental(8, record_advice);

  require(wrapped.inspected == 8 && wrapped.advised == 8 && !wrapped.failed &&
          advised_address == a && advised_bytes == 8 * page);

  require(same(manager.statistics(), initial));
  auto *c = manager.allocate(page * 4, page);
  require(c == a);
  manager.deallocate(c);
  auto before_purge = manager.statistics();
  require(!manager.purge(fail_advice));
  require(same(manager.statistics(), before_purge));
  require(manager.purge());
  require(manager.statistics().retained == page * 8);

  std::vector<std::thread> threads;

  threads.reserve(4);
  for (int i = 0; i < 4; ++i) {
    threads.emplace_back([&] {
      for (int j = 0; j < 100; ++j) {
        void *ptr = nullptr;
        while (!(ptr = manager.allocate(page, page)))
          std::this_thread::yield();

        *static_cast<std::byte *>(ptr) = std::byte{1};
        manager.deallocate(ptr);
      }
    });
  }

  for (auto &thread : threads)
    thread.join();

  require(manager.statistics().usable_live == 0);
  require(manager.release());
  require(manager.statistics().mapped == 0);
  require(manager.purge_incremental(1).deferred);
}

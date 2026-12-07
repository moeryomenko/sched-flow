#include "../../src/memory/linux/extent.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

using sched_flow::memory::linux_vm::extent_manager;
void require(bool ok) {
  if (!ok)
    std::abort();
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
  errno = EINVAL;
  return -1;
}
auto same(sched_flow::memory::linux_vm::extent_statistics a,
          sched_flow::memory::linux_vm::extent_statistics b) -> bool {
  return a.mapped == b.mapped && a.requested_live == b.requested_live &&
         a.usable_live == b.usable_live && a.free == b.free &&
         a.metadata == b.metadata && a.padding == b.padding &&
         a.retained == b.retained;
}
int main() {
  auto const page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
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

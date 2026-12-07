#include "../../src/memory/linux/virtual_memory.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

using sched_flow::memory::linux_vm::advice;
using sched_flow::memory::linux_vm::advice_result;
using sched_flow::memory::linux_vm::reservation;

void require(bool condition) {
  if (!condition)
    std::abort();
}

auto unsupported(void *, std::size_t, int) -> int {
  errno = EINVAL;
  return -1;
}

int main() {
  auto const page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  require(page != 0);
  require(!reservation::reserve(0, page));
  require(!reservation::reserve(page, 3));
  require(!reservation::reserve(
      std::numeric_limits<std::size_t>::max() - page + 1, page * 2));
  // The kernel must reject an impossibly large mapping without leaving an
  // owner.
  auto failed = reservation::reserve(
      std::numeric_limits<std::size_t>::max() / 2 / page * page, page);
  require(!failed);

  auto created = reservation::reserve(page * 2, page * 512);
  require(created.has_value());
  auto mapping = std::move(*created);
  auto bytes = mapping.range();
  require(reinterpret_cast<std::uintptr_t>(bytes.data()) % (page * 512) == 0);
  require(mapping.mapped_bytes() >= bytes.size());
  require(!mapping.protect(1, page, true));
  require(!mapping.protect(page * 2, page, true));
  require(
      !mapping.protect(page, std::numeric_limits<std::size_t>::max(), true));
  require(mapping.advise(1, page, advice::huge) == advice_result::failed);
  require(mapping.protect(0, page, true).has_value());
  require(mapping.protect(page, page, true).has_value());

  bytes.front() = std::byte{42};
  // Optional advice may be unavailable on the running kernel; either outcome
  // keeps the reservation usable.
  require(mapping.advise(advice::discard_immediate, unsupported) ==
          advice_result::unsupported);

  require(bytes.front() == std::byte{42});

  auto const hint = mapping.advise(advice::huge);
  require(hint == advice_result::applied || hint == advice_result::unsupported);

  require(bytes.front() == std::byte{42});

  require(mapping.advise(0, page, advice::discard_immediate) ==
          advice_result::applied);

  require(bytes.front() == std::byte{});

  require(mapping.protect(false).has_value());
  require(mapping.protect(true).has_value());
  auto moved = std::move(mapping);
  require(moved.range().data() == bytes.data());
  moved.release();
  require(moved.range().empty());
  require(!moved.protect(true));

  unsigned char resident{};
  require(mincore(bytes.data(), page, &resident) == -1);
}

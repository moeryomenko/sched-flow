#include <sched-flow/memory.hpp>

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
  return slot.idle() && root.try_set_cap(0) ? 0 : 6;
}

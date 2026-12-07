#include <cstdint>
#include <limits>
#include <new>
#include <sched-flow/memory/resource.hpp>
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
int main() {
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

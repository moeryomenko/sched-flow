#include <sched-flow/memory/object_pool.hpp>

#include <cstdint>
#include <cstdlib>
#include <stdexcept>

namespace mem = sched_flow::memory;

void check(bool condition) {
  if (!condition)
    std::abort();
}

struct bounded_resource : mem::memory_resource {
  alignas(128) std::byte storage[128]{};
  bool occupied = false;
  void *try_allocate(std::size_t size, std::size_t alignment,
                     mem::allocation_properties = {}) noexcept override {
    if (occupied || size > sizeof(storage) || alignment > 128)
      return nullptr;

    occupied = true;

    return storage;
  }
  void deallocate(void *pointer, std::size_t, std::size_t) noexcept override {
    check(pointer == storage && occupied);
    occupied = false;
  }
  bool is_equal(mem::memory_resource const &other) const noexcept override {
    return this == &other;
  }
};

struct alignas(128) item {
  bool *alive;
  explicit item(bool &state) noexcept : alive(&state) { state = true; }
  ~item() { *alive = false; }
};

struct throwing {
  throwing() { throw std::runtime_error("construction"); }
};

int main() {
  bounded_resource resource;
  mem::object_pool<item> pool(resource);

  bool alive = false;
  auto *value = pool.try_create(alive);
  check(value && alive && reinterpret_cast<std::uintptr_t>(value) % 128 == 0);
  check(pool.try_create(alive) == nullptr);
  pool.destroy(value);

  check(!alive && !resource.occupied);

  pool.destroy(nullptr);

  mem::object_pool<throwing> throwing_pool(resource);
  try {
    (void)throwing_pool.try_create();

    check(false);
  } catch (std::runtime_error const &) {
    check(!resource.occupied);
  }

  value = pool.try_create(alive);
  check(value && alive);
  pool.destroy(value);
}

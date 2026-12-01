#include <cstddef>
#include <cstdlib>
#include <new>

namespace erased_test {
bool fail_ordinary_allocation = false;
}

void *operator new(std::size_t size) {
  if (!erased_test::fail_ordinary_allocation) {
    if (void *memory = std::malloc(size == 0 ? 1 : size))
      return memory;
  }
#ifndef TEST_WITHOUT_EXCEPTIONS
  throw std::bad_alloc{};
#else
  std::abort();
#endif
}

void operator delete(void *memory) noexcept { std::free(memory); }
void operator delete(void *memory, std::size_t) noexcept { std::free(memory); }

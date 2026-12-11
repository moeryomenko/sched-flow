#include "../../src/memory/slab_directory.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <thread>

namespace m = sched_flow::memory::detail;
void check(bool value) {
  if (!value)
    std::abort();
}
int main() {
  for (std::size_t n = 1; n <= 4096; ++n) {
    auto c = m::slab_class_for(n, 1);

    check(c && c->index < m::slab_class_count && c->size >= n &&
          c->size - n < (n <= 128    ? 16
                         : n <= 256  ? 32
                         : n <= 512  ? 64
                         : n <= 1024 ? 128
                         : n <= 2048 ? 256
                                     : 512));
    if (!c)
      std::abort();

    check(c->slab_size == (c->size <= 256    ? 16384U
                           : c->size <= 1024 ? 32768U
                                             : 65536U));
  }

  check(!m::slab_class_for(0, 1));

  check(!m::slab_class_for(4097, 1));

  check(!m::slab_class_for(1, 3));

  check(!m::slab_class_for(1, 8192));

  check(!m::slab_class_for(std::numeric_limits<std::size_t>::max(), 16));

  constexpr std::array<std::size_t, m::slab_class_count> sizes{
      16,   32,   48,   64,   80,   96,   112,  128, 160, 192,
      224,  256,  320,  384,  448,  512,  640,  768, 896, 1024,
      1280, 1536, 1792, 2048, 2560, 3072, 3584, 4096};

  for (std::size_t a = 1; a <= 4096; a *= 2) {
    for (std::size_t n = 1; n <= 4096; ++n) {
      auto const expected = std::ranges::find_if(
          sizes, [=](auto size) { return size >= n && size % a == 0; });
      auto const c = m::slab_class_for(n, a);
      check(c && expected != sizes.end() && c->size == *expected &&
            c->index == static_cast<std::size_t>(expected - sizes.begin()));
    }
  }

  alignas(m::slab_directory::segment_size)
      std::array<std::byte, 4 * m::slab_directory::segment_size>
          data{};

  std::array<m::slab_directory::entry, 4> entries{};
  m::slab_directory directory(data.data(), entries);

  int first = 1, second = 2;
  check(directory.insert(data.data(), 2 * m::slab_directory::segment_size,
                         &first));
  check(!directory.insert(data.data() + m::slab_directory::segment_size,
                          m::slab_directory::segment_size, &second));
  check(!directory.insert(data.data() + 2 * m::slab_directory::segment_size,
                          m::slab_directory::segment_size, &first));
  check(!directory.insert(data.data() + 1, m::slab_directory::segment_size,
                          &second));
  check(!directory.insert(data.data(), 0, &second));
  {
    auto found =
        directory.lookup(data.data() + m::slab_directory::segment_size + 1);
    check(found.get() == &first);
  }

  check(!directory.erase(data.data(), 2 * m::slab_directory::segment_size,
                         &second));
  check(!directory.erase(data.data(), m::slab_directory::segment_size, &first));

  using result = m::slab_directory::erase_result;

  std::atomic<result> outcome = result::invalid;
  {
    auto protected_ref = directory.lookup(data.data());
    std::thread retire([&] {
      outcome = directory.try_erase(
          data.data(), 2 * m::slab_directory::segment_size, &first);
    });
    retire.join();

    check(outcome.load() == result::busy);

    check(protected_ref.get() == &first);
  }

  check(directory.erase(data.data(), 2 * m::slab_directory::segment_size,
                        &first));
  check(!directory.lookup(data.data()).get());
  check(directory.insert(data.data(), 2 * m::slab_directory::segment_size,
                         &second));
  {
    auto found = directory.lookup(data.data());
    check(found.get() == &second);
  }

  check(!directory.lookup(data.data() + data.size()).get());
  check(directory.erase(data.data(), 2 * m::slab_directory::segment_size,
                        &second));
}

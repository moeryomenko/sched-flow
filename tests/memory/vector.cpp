#include <sched-flow/memory/vector.hpp>
#include <array>
#include <cstdint>
#include <cstdlib>

namespace mem = sched_flow::memory;
void check(bool value) {
  if (!value)
    std::abort();
}
int main() {
  for (auto alignment : {std::size_t{32}, std::size_t{64}}) {
    alignas(64) std::array<std::byte, 128> bytes{};

    mem::root_account root;
    check(bool(root.configure(128, 16, 1)));
    mem::arena arena(root);

    mem::reclamation_domain domain;
    check(bool(domain.start({.capacity = 128, .max_arenas = 1})));
    auto ready =
        domain.prepare(arena,
                       {.bytes = 128,
                        .alignment = 64,
                        .huge_pages = mem::arena_huge_pages::prefer_transparent,
                        .strict = false},
                       bytes);
    check(bool(ready));
    check(ready->huge_pages.status == mem::arena_step_status::unsupported);
    mem::vector_resource vectors(arena, ready->generation);
    check(!vectors.try_acquire(0, alignment));
    check(!vectors.try_acquire(1, 3));
    check(!vectors.try_acquire(129, alignment));
    check(!vectors.try_acquire(1, 128));
    auto buffer = vectors.try_acquire(128, alignment);
    check(bool(buffer));
    auto address = reinterpret_cast<std::uintptr_t>(buffer->bytes().data());
    check(address % alignment == 0);
    check(!vectors.try_acquire(1, alignment));

    buffer->reset();

    auto reused = vectors.try_acquire(1, alignment);
    check(bool(reused));
    check(reinterpret_cast<std::uintptr_t>(reused->bytes().data()) == address);
    reused->reset();

    check(arena.detach_returns());

    check(domain.reclaim() == 1);
    check(bool(domain.finish()));
  }
}

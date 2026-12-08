#include "../../src/memory/diagnostic/perf.hpp"

#include <sched-flow/cpu.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/sync_wait.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <thread>

namespace sf = sched_flow;
namespace ex = sf::execution;
namespace mem = sf::memory;

int main() {
  if (!sf::perf_obs02::configure_affine_segment(9))
    return 1;

  ex::fixed_thread_pool pool{1, 4, ex::fixed_pool_placement::pinned_vector};
  auto scheduler = pool.get_vector_scheduler();

  auto handle = sf::cpu::register_kernel(
      scheduler, {.stores = sf::cpu::store_mode::streaming});
  if (!handle)
    return 77;

  constexpr std::size_t n = 8192;

  alignas(64) std::array<float, n> input{}, output{};
  input.fill(2.0F);

  mem::root_account root;
  if (!root.configure(sizeof(input) + sizeof(output), sizeof(float), 2))
    return 2;

  mem::unit_slot first(root), second(root);
  const std::array requests{
      mem::reserve_request{&first, std::as_writable_bytes(std::span{input}),
                           sizeof(input), 64},
      mem::reserve_request{&second, std::as_writable_bytes(std::span{output}),
                           sizeof(output), 64}};

  std::array<mem::reservation, 2> reservations;
  if (!root.try_reserve(requests, reservations))
    return 3;

  auto in = reservations[0].materialize();
  auto out = reservations[1].materialize();

  auto read = mem::const_buffer_lease::slice(in, 0, sizeof(input));
  if (!read)
    return 4;

  bool completed = false;
  for (unsigned attempt = 0; attempt < 1000 && !completed; ++attempt) {
    try {
      auto source = sf::cpu::dispatch(scheduler, *handle, {*read, out},
                                      {.scale = 1.0F, .bias = 1.0F});
      completed = sf::this_thread::sync_wait(std::move(source)).has_value();
    } catch (sf::cpu::dispatch_error error) {
      if (error != sf::cpu::dispatch_error::busy)
        return 5;

      std::this_thread::yield();
    }
  }

  pool.finish();
  pool.join();

  return completed && std::ranges::all_of(
                          output, [](float value) { return value == 3.0F; })
             ? 0
             : 6;
}

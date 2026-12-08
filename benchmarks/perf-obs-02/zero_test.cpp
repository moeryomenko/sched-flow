#include <sched-flow/cpu.hpp>
#include <sched-flow/hosted.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <span>

namespace sf = sched_flow;
namespace ex = sf::execution;
namespace mem = sf::memory;

struct observation {
  std::atomic<unsigned> calls{};
  std::atomic<int> result{};
};

struct receiver {
  using receiver_concept = ex::receiver_t;
  observation *out;
  auto get_env() const noexcept -> ex::empty_env { return {}; }
  void set_value() && noexcept { finish(1); }
  void set_stopped() && noexcept { finish(2); }
  void set_error(sf::cpu::dispatch_error error) && noexcept {
    finish(error == sf::cpu::dispatch_error::invalid_bindings ? 3 : 4);
  }
  void finish(int value) const noexcept {
    out->result.store(value, std::memory_order_relaxed);
    out->calls.fetch_add(1, std::memory_order_release);
  }
};

int main() {
  ex::fixed_thread_pool pool{1, 4, ex::fixed_pool_placement::pinned_vector};
  auto scheduler = pool.get_vector_scheduler();

  auto handle = sf::cpu::register_kernel(scheduler, {});
  if (!handle)
    return 77;

  alignas(64) std::array<float, 16> input{}, output{};
  input.fill(3.0F);

  output.fill(-7.0F);

  mem::root_account root;
  if (!root.configure(sizeof(input) + sizeof(output), sizeof(float), 2))
    return 1;

  mem::unit_slot first(root), second(root);
  const std::array requests{
      mem::reserve_request{&first, std::as_writable_bytes(std::span{input}),
                           sizeof(input), 64},
      mem::reserve_request{&second, std::as_writable_bytes(std::span{output}),
                           sizeof(output), 64}};

  std::array<mem::reservation, 2> reservations;
  if (!root.try_reserve(requests, reservations))
    return 2;

  auto in = reservations[0].materialize();
  auto out = reservations[1].materialize();

  auto empty_input = mem::const_buffer_lease::slice(in, 0, 0);

  auto empty_output = out.slice(0, 0, mem::access_mode::read_write);

  auto full_input = mem::const_buffer_lease::slice(in, 0, sizeof(input));

  auto full_output = out.slice(0, sizeof(output), mem::access_mode::read_write);
  if (!empty_input || !empty_output || !full_input || !full_output)
    return 3;

  observation observed;

  auto sender =
      sf::cpu::dispatch(scheduler, *handle, {*empty_input, *empty_output});
  auto operation = ex::connect(sender, receiver{&observed});
  ex::start(operation);

  const bool inline_error =
      observed.calls.load(std::memory_order_acquire) == 1 &&
      observed.result.load(std::memory_order_relaxed) == 3;

  pool.finish();
  pool.join();

  // Dispatch through a retained handle on a closed, still-live pool must
  // report stopped exactly once and leave the output untouched. This does
  // not test stale or recycled registry handles.
  observation post_shutdown;

  auto post_shutdown_sender =
      sf::cpu::dispatch(scheduler, *handle, {*full_input, *full_output});
  auto post_shutdown_operation =
      ex::connect(post_shutdown_sender, receiver{&post_shutdown});
  ex::start(post_shutdown_operation);

  const bool stopped_once =
      post_shutdown.calls.load(std::memory_order_acquire) == 1 &&
      post_shutdown.result.load(std::memory_order_relaxed) == 2;

  const bool output_untouched =
      std::ranges::all_of(output, [](float value) { return value == -7.0F; });

  return inline_error && observed.calls.load(std::memory_order_acquire) == 1 &&
                 stopped_once && output_untouched
             ? 0
             : 4;
}

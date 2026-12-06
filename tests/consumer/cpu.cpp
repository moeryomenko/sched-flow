#include <sched-flow/cpu.hpp>

namespace cpu = sched_flow::cpu;
namespace ex = sched_flow::execution;

struct receiver {
  using receiver_concept = ex::receiver_t;
  auto get_env() const noexcept { return ex::empty_env{}; }
  void set_value() && noexcept {}
  void set_stopped() && noexcept {}
  void set_error(cpu::dispatch_error) && noexcept {}
};

int main() {
  ex::fixed_thread_pool pool(1, 1);

  auto scheduler = pool.get_vector_scheduler();

  auto kernel = cpu::register_kernel(scheduler, {});
  if (kernel) {
    auto operation =
        ex::connect(cpu::dispatch(scheduler, *kernel, {}), receiver{});
    ex::start(operation);

    return 1;
  }

  return kernel.error() != cpu::kernel_error::unsupported;
}

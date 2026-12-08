#include "fabric.hpp"
#include "../../src/memory/diagnostic/perf.hpp"

#include <array>
#include <chrono>
#include <thread>

namespace cpu = sched_flow::cpu;
namespace obs = sched_flow::perf_obs02;
using namespace std::chrono_literals;

int main() {
  cpu::admission::configuration_policy policy{};

  std::array cores{cpu::admission::core_state{1}};

  std::array<cpu::workers::slot, 1> queue{};

  std::array lanes{cpu::workers::lane{0, true}};

  cpu::workers::fabric fabric(queue, cores, lanes, policy, {}, 1, {}, {});
  if (!fabric.valid() || !obs::enable())
    return 1;

  std::thread worker([&] { fabric.run(0); });

  auto const deadline = cpu::workers::fabric::clock::now() + 3s;
  while (!fabric.inspect_parking(0).parked) {
    if (cpu::workers::fabric::clock::now() >= deadline) {
      fabric.finish();

      worker.join();

      return 2;
    }

    std::this_thread::yield();
  }

  fabric.finish();

  worker.join();

  auto const recorded = obs::collect();

  if (recorded.overflow)
    return 3;

  std::uint64_t notifications{};
  for (std::size_t index = 0; index != recorded.size; ++index)
    notifications += recorded.threads[index].counts[static_cast<std::size_t>(
        obs::event::fabric_notify_one_calls)];

  return notifications == 1 ? 0 : 4;
}

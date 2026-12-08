#include "measurement.hpp"

#include <atomic>
#include <chrono>
#include <thread>

int main() {
  std::atomic<bool> published{}, release{}, finished{};

  perf_measure::window timing;
  timing.begin();

  std::thread worker([&] {
    published.store(true, std::memory_order_release);
    published.notify_one();

    while (!release.load(std::memory_order_acquire))
      release.wait(false, std::memory_order_acquire);

    finished.store(true, std::memory_order_release);
  });
  while (!published.load(std::memory_order_acquire))
    published.wait(false, std::memory_order_acquire);

  timing.finish_execution();

  if (finished.load(std::memory_order_acquire))
    return 1;

  std::this_thread::sleep_for(std::chrono::milliseconds{5});

  release.store(true, std::memory_order_release);
  release.notify_one();

  worker.join();

  timing.finish_drain();

  return finished.load(std::memory_order_acquire) &&
                 timing.drain_wall_ns > timing.execution_wall_ns &&
                 timing.drain_cpu_ns >= timing.execution_cpu_ns
             ? 0
             : 2;
}

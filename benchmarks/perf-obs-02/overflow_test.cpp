#include "../../src/memory/diagnostic/perf.hpp"

#include <thread>

namespace obs = sched_flow::perf_obs02;
int main() {
  if (!obs::enable())
    return 1;

  for (std::size_t i = 0; i <= obs::max_threads; ++i) {
    std::thread worker([] { obs::record(obs::event::queue_attempts); });
    worker.join();
  }

  obs::disable();

  const auto recorded = obs::collect();

  return recorded.overflow && recorded.size == obs::max_threads ? 0 : 2;
}

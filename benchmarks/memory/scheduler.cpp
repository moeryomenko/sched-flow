#include <sched-flow/ext/scope.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/memory/execution.hpp>
#include <sched-flow/sync_wait.hpp>

#include <charconv>
#include <chrono>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;
namespace mem = sched_flow::memory;

struct join_receiver {
  using receiver_concept = ex::receiver_t;
  bool *done;
  struct env {
    ex::inline_scheduler query(ex::get_scheduler_t) const noexcept {
      return {};
    }
  };
  env get_env() const noexcept { return {}; }
  void set_value() && noexcept { *done = true; }
  void set_error(ext::scope_join_error) && noexcept { std::terminate(); }
};

int main(int argc, char **argv) {
  if (argc != 4) {
    std::cerr << "usage: scheduler-bench system|fixed workers operations\n";
    return 2;
  }
  const std::string_view mode{argv[1]};
  unsigned workers = 0, operations = 0;
  auto parse = [](const char *s, unsigned &n) {
    const std::string_view text{s};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), n);
    return error == std::errc{} && end == text.data() + text.size();
  };
  if ((mode != "system" && mode != "fixed") || !parse(argv[2], workers) ||
      !parse(argv[3], operations) || workers < 1 || workers > 32 ||
      operations < 2 || operations > 100000) {
    std::cerr << "invalid mode, workers (1..32), or operations (2..100000)\n";
    return 2;
  }
  std::shared_ptr<mem::memory_resource> resource;
  if (mode == "system")
    resource = std::make_shared<mem::system_resource>();
  else {
    auto fixed = mem::make_scheduler_resource();
    if (!fixed->fixed_available()) {
      std::cerr << "fixed resource unavailable\n";
      return 1;
    }
    resource = std::move(fixed);
  }
  ex::fixed_thread_pool pool{workers, 1024};
  ext::simple_counting_scope scope;
  unsigned submitted = 0, busy = 0, queue_full = 0;
  const auto begin = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < operations; ++i) {
    bool accepted = false;
    for (unsigned attempt = 0; attempt < 1000 && !accepted; ++attempt) {
      try {
        if (i % 2 == 0) {
          auto sender =
              mem::schedule_with_resource(pool.get_scheduler(), resource);
          auto future = ext::spawn_future(scope.get_token(), std::move(sender),
                                          mem::resource_environment{resource});
          accepted = future.has_value() &&
                     sched_flow::this_thread::sync_wait(std::move(*future))
                         .has_value();
        } else {
          auto sender = mem::schedule_with_resource(pool.get_vector_scheduler(),
                                                    resource);
          auto future = ext::spawn_future(scope.get_token(), std::move(sender),
                                          mem::resource_environment{resource});
          accepted = future.has_value() &&
                     sched_flow::this_thread::sync_wait(std::move(*future))
                         .has_value();
        }
      } catch (ex::fixed_pool_error error) {
        if (error == ex::fixed_pool_error::busy)
          ++busy;
        else if (error == ex::fixed_pool_error::queue_full)
          ++queue_full;
        else
          throw;
        std::this_thread::yield();
      }
    }
    if (!accepted) {
      std::cerr << "spawn rejected after " << submitted << " operations\n";
      pool.finish();
      pool.join();
      return 1;
    }
    ++submitted;
  }
  const auto enqueued = std::chrono::steady_clock::now();
  pool.finish();
  pool.join();
  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver{&joined});
  ex::start(join);
  const auto end = std::chrono::steady_clock::now();
  const auto elapsed = [](auto a, auto b) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
  };
  const auto count = joined ? submitted : 0;
  std::cout << "adapter=sched-flow-memory-scheduler-v1 mode=" << mode
            << " workers=" << workers << " requested=" << operations
            << " ts_submitted=" << (submitted + 1) / 2
            << " ves_submitted=" << submitted / 2 << " completed=" << count
            << " attempted=" << submitted + busy + queue_full
            << " busy=" << busy << " queue_full=" << queue_full
            << " operations_ns=" << elapsed(begin, enqueued)
            << " total_ns=" << elapsed(begin, end) << '\n';
  return count == submitted ? 0 : 1;
}

#include <sched-flow/ext/scope.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/execution.hpp>
#include <sched-flow/sync_wait.hpp>

#include <atomic>
#include <charconv>
#include <chrono>
#include <deque>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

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

using clock_type = std::chrono::steady_clock;
struct offer_result {
  std::atomic<int> outcome{0};
  clock_type::time_point attempt{};
  clock_type::time_point completion{};
};
struct offer_receiver {
  using receiver_concept = ex::receiver_t;
  offer_result *result;
  join_receiver::env get_env() const noexcept { return {}; }
  void complete(int code) noexcept {
    result->completion = clock_type::now();
    result->outcome.store(code, std::memory_order_release);
  }
  void set_value() && noexcept { complete(1); }
  void set_stopped() && noexcept { complete(2); }
  void set_error(ex::fixed_pool_error error) && noexcept {
    complete(error == ex::fixed_pool_error::busy ? 3 : 4);
  }
  void set_error(const std::exception_ptr &) && noexcept { complete(5); }
};
template <class Future> struct offer_operation {
  using operation = ex::connect_result_t<Future, offer_receiver>;
  operation op;
  offer_operation(Future &&future, offer_result *result)
      : op(ex::connect(std::move(future), offer_receiver{result})) {}
};

struct scheduler_fixture {
  std::unique_ptr<mem::adaptive_cache> adaptive;
  std::shared_ptr<mem::memory_resource> resource;
  std::unique_ptr<ex::fixed_thread_pool> pool;
};

bool valid_mode(std::string_view mode) noexcept {
  return mode == "system" || mode == "fixed" || mode == "adaptive";
}

scheduler_fixture make_fixture(std::string_view mode, unsigned workers) {
  scheduler_fixture fixture;

  if (mode == "adaptive") {
    mem::adaptive_cache_options options;

    options.workers = workers;
    try {
      fixture.adaptive = std::make_unique<mem::adaptive_cache>(options);
    } catch (std::runtime_error const &error) {
      std::cerr << error.what() << '\n';
      return fixture;
    }

    fixture.resource = fixture.adaptive->shared_resource();
    fixture.pool = std::make_unique<ex::fixed_thread_pool>(
        workers, 1024, ex::fixed_pool_placement::portable,
        fixture.adaptive->workers());

    return fixture;
  }
  if (mode == "system") {
    fixture.resource = std::make_shared<mem::system_resource>();
  } else {
    auto fixed = mem::make_scheduler_resource();
    if (!fixed->fixed_available()) {
      std::cerr << "fixed resource unavailable\n";
      return fixture;
    }

    fixture.resource = std::move(fixed);
  }

  fixture.pool = std::make_unique<ex::fixed_thread_pool>(workers, 1024);

  return fixture;
}

void report_adaptive(scheduler_fixture const &fixture) {
  if (!fixture.adaptive)
    return;

  auto const usage = fixture.adaptive->usage();

  std::cerr << "{\"type\":\"adaptive_usage\",\"committed\":" << usage.committed
            << ",\"cached_or_reserved\":" << usage.cached_or_reserved
            << ",\"debt\":" << usage.debt
            << ",\"remote_pending\":" << usage.remote_pending
            << ",\"remote_withheld\":" << usage.remote_withheld
            << ",\"allocations\":" << usage.metrics.allocations
            << ",\"deallocations\":" << usage.metrics.deallocations
            << ",\"refills\":" << usage.metrics.refills << "}\n";
}

int open_loop(std::string_view mode, unsigned workers, unsigned count,
              unsigned period_us, unsigned timeout_ms, unsigned warmup_ms = 0,
              unsigned measurement_ms = 0) {
  auto fixture = make_fixture(mode, workers);

  if (!fixture.pool)
    return 1;

  auto &pool = *fixture.pool;
  auto const &resource = fixture.resource;

  ext::simple_counting_scope scope;
  auto token = scope.get_token();

  auto env = mem::resource_environment{resource};

  using ts_sender =
      decltype(mem::schedule_with_resource(pool.get_scheduler(), resource));

  using ves_sender = decltype(mem::schedule_with_resource(
      pool.get_vector_scheduler(), resource));

  using ts_future = typename decltype(ext::spawn_future(
      token, std::declval<ts_sender>(), env))::value_type;

  using ves_future = typename decltype(ext::spawn_future(
      token, std::declval<ves_sender>(), env))::value_type;

  std::vector<offer_result> results(count);

  std::deque<offer_operation<ts_future>> ts_ops;

  std::deque<offer_operation<ves_future>> ves_ops;

  const auto begin = clock_type::now();
  for (unsigned i = 0; i < count; ++i) {
    const auto scheduled = begin + std::chrono::microseconds{
                                       static_cast<long long>(i) * period_us};
    std::this_thread::sleep_until(scheduled);

    auto submit = [&](auto sender, auto &ops) {
      results[i].attempt = clock_type::now();
      auto future = ext::spawn_future(token, std::move(sender), env);
      if (!future) {
        results[i].completion = clock_type::now();
        results[i].outcome.store(5, std::memory_order_release);

        return;
      }

      ops.emplace_back(std::move(*future), &results[i]);
      ex::start(ops.back().op);
    };
    if (i % 2 == 0)
      submit(mem::schedule_with_resource(pool.get_scheduler(), resource),
             ts_ops);
    else
      submit(mem::schedule_with_resource(pool.get_vector_scheduler(), resource),
             ves_ops);
  }

  if (measurement_ms != 0)
    std::this_thread::sleep_until(
        begin + std::chrono::milliseconds{warmup_ms + measurement_ms});

  const auto deadline =
      clock_type::now() + std::chrono::milliseconds{timeout_ms};

  bool timed_out = false;

  for (;;) {
    bool complete = true;

    for (auto &result : results)
      if (!result.outcome.load(std::memory_order_acquire)) {
        complete = false;
        break;
      }

    if (complete)
      break;

    if (clock_type::now() >= deadline) {
      timed_out = true;
      break;
    }

    std::this_thread::yield();
  }

  pool.finish();
  pool.join();

  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver{&joined});
  ex::start(join);

  std::cout << "{\"type\":\"summary\",\"mode\":\"" << mode
            << "\",\"workers\":" << workers << ",\"offers\":" << count
            << ",\"period_us\":" << period_us
            << ",\"drain_timeout_ms\":" << timeout_ms
            << ",\"timed_out\":" << (timed_out ? "true" : "false");
  if (measurement_ms != 0)
    std::cout << ",\"warmup_ms\":" << warmup_ms
              << ",\"measurement_ms\":" << measurement_ms;

  std::cout << "}\n";

  bool valid = joined && !timed_out;

  for (unsigned i = 0; i < count; ++i) {
    auto code = results[i].outcome.load(std::memory_order_acquire);

    const char *names[] = {"pending", "value", "stopped",
                           "busy",    "full",  "error"};

    if (code == 0 || code == 5)
      valid = false;

    const auto attempt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             results[i].attempt - begin)
                             .count();
    const auto completion =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            results[i].completion - begin)
            .count();
    std::cout << "{\"type\":\"offer\",\"index\":" << i << ",\"scheduler\":\""
              << (i % 2 ? "ves" : "ts") << "\",\"scheduled_ns\":"
              << static_cast<long long>(i) * period_us * 1000
              << ",\"attempt_ns\":" << attempt
              << ",\"completion_ns\":" << completion << ",\"outcome\":\""
              << names[code] << "\"}\n";
  }

  if (valid) {
    ts_ops.clear();

    ves_ops.clear();
  }

  report_adaptive(fixture);

  return valid ? 0 : 1;
}

int main(int argc, char **argv) {
  if ((argc == 7 || argc == 9) && std::string_view{argv[1]} == "open-loop") {
    unsigned workers = 0, count = 0, period = 0, timeout = 0;

    unsigned warmup = 0, measurement = 0;

    auto parse = [](const char *s, unsigned &n) {
      std::string_view text{s};
      auto [end, error] =
          std::from_chars(text.data(), text.data() + text.size(), n);

      return error == std::errc{} && end == text.data() + text.size();
    };

    std::string_view mode{argv[2]};
    if (!valid_mode(mode) || !parse(argv[3], workers) ||
        !parse(argv[4], count) || !parse(argv[5], period) ||
        !parse(argv[6], timeout) || workers < 1 || workers > 32 || count < 2 ||
        count > 10000 || period < 1 || period > 100000 || timeout < 1 ||
        timeout > 10000 ||
        (argc == 7 &&
         static_cast<unsigned long long>(count - 1) * period > 10000000) ||
        (argc == 9 &&
         (!parse(argv[7], warmup) || !parse(argv[8], measurement) ||
          warmup > 10000 || measurement < 1 || measurement > 30000 ||
          (static_cast<unsigned long long>(warmup) + measurement) * 1000 >
              static_cast<unsigned long long>(count) * period ||
          (static_cast<unsigned long long>(count - 1) * period) >=
              (static_cast<unsigned long long>(warmup) + measurement) * 1000 ||
          static_cast<unsigned long long>(warmup) * 1000 >
              static_cast<unsigned long long>(count - 1) * period))) {
      std::cerr << "invalid open-loop configuration\n";
      return 2;
    }

    return open_loop(mode, workers, count, period, timeout, warmup,
                     measurement);
  }
  if (argc != 4) {
    std::cerr
        << "usage: scheduler-bench system|fixed|adaptive workers operations\n";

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
  if (!valid_mode(mode) || !parse(argv[2], workers) ||
      !parse(argv[3], operations) || workers < 1 || workers > 32 ||
      operations < 2 || operations > 100000) {
    std::cerr << "invalid mode, workers (1..32), or operations (2..100000)\n";
    return 2;
  }

  auto fixture = make_fixture(mode, workers);

  if (!fixture.pool)
    return 1;

  auto &pool = *fixture.pool;
  auto const &resource = fixture.resource;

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

  report_adaptive(fixture);

  return count == submitted ? 0 : 1;
}

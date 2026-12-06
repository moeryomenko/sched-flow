#include <sched-flow/hosted.hpp>

#include <atomic>
#include <cstdlib>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace {
namespace ex = sched_flow::execution;
using sched_flow::inplace_stop_source;
using sched_flow::inplace_stop_token;

void check(bool value) {
  if (!value)
    std::abort();
}

enum class signal { none, value, stopped, full, busy };

struct event {
  std::atomic<signal> result{signal::none};
  std::thread::id thread;
  std::binary_semaphore *entered{};
  std::binary_semaphore *permit{};
};

struct receiver {
  using receiver_concept = ex::receiver_t;
  event *sink;
  inplace_stop_token token{};

  struct env {
    inplace_stop_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };
  auto get_env() const noexcept { return env{token}; }
  void set_value() && noexcept { std::move(*this).signal_event(signal::value); }
  void set_stopped() && noexcept {
    std::move(*this).signal_event(signal::stopped);
  }
  void set_error(ex::fixed_pool_error error) && noexcept {
    std::move(*this).signal_event(error == ex::fixed_pool_error::queue_full
                                      ? signal::full
                                      : signal::busy);
  }

  void signal_event(signal result) && noexcept {
    sink->thread = std::this_thread::get_id();

    check(sink->result.exchange(result) == signal::none);
    if (sink->entered != nullptr)
      sink->entered->release();
    if (sink->permit != nullptr && result == signal::value)
      sink->permit->acquire();
  }
};

void shutdown() {
  ex::fixed_thread_pool pool(1, 1);
  auto ts = pool.get_scheduler();
  auto ves = pool.get_vector_scheduler();

  static_assert(ex::scheduler<decltype(ts)> && ex::scheduler<decltype(ves)>);

  static_assert(!std::is_same_v<decltype(ts), decltype(ves)>);

  auto schedule = ex::schedule(ves);
  check(ex::get_completion_scheduler<ex::set_value_t>(ex::get_env(schedule)) ==
        ves);

  std::binary_semaphore entered(0);

  std::binary_semaphore permit(0);

  event blocking;

  blocking.entered = &entered;
  blocking.permit = &permit;

  std::unique_ptr<decltype(ex::connect(ex::schedule(ts), receiver{&blocking}))>
      active;

  do {
    blocking.result.store(signal::none);

    using operation = decltype(active)::element_type;

    active.reset(
        new operation(ex::connect(ex::schedule(ts), receiver{&blocking})));
    ex::start(*active);

    if (blocking.result.load() != signal::busy)
      break;

    check(entered.try_acquire());

    std::this_thread::yield();
  } while (true);

  entered.acquire();

  check(blocking.result.load() == signal::value);
  check(blocking.thread != std::this_thread::get_id());

  inplace_stop_source stop;

  event queued;
  auto deferred = ex::connect(schedule, receiver{&queued, stop.get_token()});
  ex::start(deferred); // Only worker is inside the first receiver.
  check(queued.result.load() == signal::none);

  event full;
  auto overflow = ex::connect(ex::schedule(ts), receiver{&full});
  ex::start(overflow);

  check(full.result.load() == signal::full);

  check(stop.request_stop());

  pool.finish();
  pool.finish();

  event closed;
  auto rejected = ex::connect(ex::schedule(ts), receiver{&closed});
  ex::start(rejected);

  check(closed.result.load() == signal::stopped);
  check(closed.thread == std::this_thread::get_id());

  permit.release();

  pool.join();
  pool.join();

  check(queued.result.load() == signal::stopped);
  check(queued.thread == blocking.thread);
}

void value_affinity() {
  ex::fixed_thread_pool pool(1, 1);

  ex::fixed_thread_pool other(1, 1);

  auto scheduler = pool.get_vector_scheduler();
  check(scheduler != other.get_vector_scheduler());
  check(ex::get_forward_progress_guarantee(scheduler) ==
        ex::forward_progress_guarantee::weakly_parallel);

  for (;;) {
    std::binary_semaphore completed(0);

    event observation;

    observation.entered = &completed;

    auto op = ex::connect(ex::schedule(scheduler), receiver{&observation});
    ex::start(op);

    completed.acquire();

    if (observation.result.load() == signal::busy) {
      std::this_thread::yield();
      continue;
    }

    pool.join();

    check(observation.result.load() == signal::value);
    check(observation.thread != std::this_thread::get_id());

    return;
  }
}
} // namespace

int main() {
  try {
    ex::fixed_thread_pool invalid(0, 1);

    check(false);
  } catch (std::invalid_argument const &) {
  }

  shutdown();

  value_affinity();
}

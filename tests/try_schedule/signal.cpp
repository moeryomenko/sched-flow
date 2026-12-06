#include <sched-flow/try_schedule.hpp>

#include <atomic>
#include <concepts>
#include <csignal>
#include <cstdlib>
#include <utility>

namespace ex = sched_flow::execution;

namespace {

using receiver = ex::signal_schedule_receiver;
using result = ex::signal_schedule_result;
using sender = decltype(ex::try_schedule(std::declval<ex::signal_scheduler>()));
using operation = ex::connect_result_t<sender, receiver>;
using signatures =
    ex::completion_signatures<ex::set_value_t(),
                              ex::set_error_t(ex::would_block_t)>;

static_assert(ex::try_scheduler<ex::signal_scheduler>);
static_assert(ex::sender_to<sender, receiver>);
static_assert(std::same_as<ex::completion_signatures_of_t<sender>, signatures>);
static_assert(std::same_as<sched_flow::stop_token_of_t<ex::env_of_t<receiver>>,
                           sched_flow::never_stop_token>);
static_assert(
    std::same_as<decltype(ex::start(std::declval<operation &>())), void>);
static_assert(noexcept(ex::start(std::declval<operation &>())));
static_assert(!std::move_constructible<operation>);

struct lookalike_receiver {
  using receiver_concept = ex::receiver_t;
  void set_value() && noexcept {}
  void set_error(ex::would_block_t) && noexcept {}
};

struct stoppable_receiver : lookalike_receiver {
  struct environment {
    sched_flow::inplace_stop_token
    query(sched_flow::get_stop_token_t) const noexcept {
      return {};
    }
  };
  environment get_env() const noexcept { return {}; }
};

static_assert(ex::receiver_of<lookalike_receiver, signatures>);
static_assert(ex::receiver_of<stoppable_receiver, signatures>);
static_assert(!ex::sender_to<sender, lookalike_receiver>);
static_assert(!ex::sender_to<sender, stoppable_receiver>);
static_assert(!ex::try_scheduler<int>);

constinit std::atomic<operation *> pending{nullptr};
static_assert(decltype(pending)::is_always_lock_free);

extern "C" void sched_flow_test_signal_handler(int) noexcept {
  ex::start(*pending.load(std::memory_order_acquire));
}

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

class signal_handler {
public:
  signal_handler() {
    struct sigaction action{};
    action.sa_handler = sched_flow_test_signal_handler;
    check(sigemptyset(&action.sa_mask) == 0);
    check(sigaction(SIGUSR1, &action, &previous_) == 0);

    sigset_t signals;
    check(sigemptyset(&signals) == 0);
    check(sigaddset(&signals, SIGUSR1) == 0);
    check(sigprocmask(SIG_UNBLOCK, &signals, &previous_mask_) == 0);
  }

  signal_handler(const signal_handler &) = delete;
  signal_handler &operator=(const signal_handler &) = delete;

  ~signal_handler() {
    check(sigprocmask(SIG_SETMASK, &previous_mask_, nullptr) == 0);
    check(sigaction(SIGUSR1, &previous_, nullptr) == 0);
  }

private:
  struct sigaction previous_{};
  sigset_t previous_mask_;
};

void start_in_handler(operation &state) {
  pending.store(&state, std::memory_order_release);
  check(std::raise(SIGUSR1) == 0);
  pending.store(nullptr, std::memory_order_relaxed);
}

} // namespace

int main() {
  ex::signal_schedule_slot slot;

  ex::signal_schedule_slot other_slot;

  const auto scheduler = slot.get_scheduler();
  const auto try_sender = ex::try_schedule(scheduler);
  check(scheduler != other_slot.get_scheduler());
  check(ex::get_completion_scheduler<ex::set_value_t>(
            ex::get_env(try_sender)) == scheduler);

  std::atomic first{result::pending};

  std::atomic rejected{result::pending};

  std::atomic independent{result::pending};

  auto success = ex::connect(try_sender, receiver{first});
  auto full = ex::connect(try_sender, receiver{rejected});
  auto other = ex::connect(ex::try_schedule(other_slot.get_scheduler()),
                           receiver{independent});

  const signal_handler handler;

  start_in_handler(success);

  check(first.load(std::memory_order_acquire) == result::value);

  start_in_handler(full);

  check(rejected.load(std::memory_order_acquire) == result::would_block);

  start_in_handler(other);

  check(independent.load(std::memory_order_acquire) == result::value);

  std::atomic ordinary{result::pending};
  auto scheduled = ex::connect(ex::schedule(scheduler), receiver{ordinary});
  ex::start(scheduled);

  check(ordinary.load(std::memory_order_acquire) == result::value);

  std::atomic still_full{result::pending};
  auto next = ex::connect(try_sender, receiver{still_full});
  start_in_handler(next);

  check(still_full.load(std::memory_order_acquire) == result::would_block);

  slot.rearm();

  std::atomic retried{result::pending};
  auto retry = ex::connect(try_sender, receiver{retried});
  start_in_handler(retry);

  check(retried.load(std::memory_order_acquire) == result::value);
  check(rejected.load(std::memory_order_acquire) == result::would_block);
}

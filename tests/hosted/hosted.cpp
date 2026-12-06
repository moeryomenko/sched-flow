#include <sched-flow/hosted.hpp>

#include <array>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <latch>
#include <memory>
#include <new>
#include <thread>
#include <type_traits>
#include <utility>

namespace ex = sched_flow::execution;
using namespace std::chrono_literals;

namespace {

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

struct receiver {
  using receiver_concept = ex::receiver_t;

  struct environment {
    sched_flow::inplace_stop_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };

  int *result;
  sched_flow::inplace_stop_token token{};
  void *context = nullptr;
  void (*after)(void *) noexcept = nullptr;

  environment get_env() const noexcept { return {token}; }

  void complete(int value) noexcept {
    *result = value;

    if (after != nullptr) {
      after(context);
    }
  }

  void set_value() && noexcept { complete(1); }
  void set_stopped() && noexcept { complete(-1); }
  void set_error(ex::manual_timer_error error) && noexcept {
    check(error == ex::manual_timer_error::invalid_deadline);

    complete(-2);
  }
  void set_error(const std::exception_ptr &) && noexcept { complete(-3); }
};

struct capture_failure : std::exception {};

struct throwing_capture : receiver {
  throwing_capture() = default;
  throwing_capture(throwing_capture &&) noexcept = default;
  throwing_capture(const throwing_capture &other) : receiver(other) {
    throw capture_failure{};
  }
};

template <class Scheduler> void check_scheduler(Scheduler schedule_on) {
  static_assert(ex::scheduler<Scheduler>);

  static_assert(std::is_nothrow_copy_constructible_v<Scheduler>);

  static_assert(std::is_nothrow_swappable_v<Scheduler>);

  check(ex::get_completion_scheduler<ex::set_value_t>(
            ex::get_env(ex::schedule(schedule_on))) == schedule_on);
}

template <class Sender, int Expected, class Drive>
void check_self_destruction(Sender offer, Drive drive,
                            sched_flow::inplace_stop_token token = {}) {
  using operation = ex::connect_result_t<Sender, receiver>;

  static_assert(!std::is_move_constructible_v<operation>);

  alignas(operation) std::byte bytes[sizeof(operation)];

  int result = 0;
  operation *state = ::new (static_cast<void *>(bytes)) operation(ex::connect(
      offer, receiver{&result, token, static_cast<void *>(&state),
                      [](void *address) noexcept {
                        auto &operation_ptr =
                            *static_cast<operation **>(address);
                        std::destroy_at(std::exchange(operation_ptr, nullptr));
                      }}));
  ex::start(*state);
  drive();
  check(state == nullptr && result == Expected);
}

void inline_completes_in_start() {
  const ex::inline_scheduler scheduler;
  check_scheduler(scheduler);
  const auto offer = ex::schedule(scheduler);

  static_assert(std::same_as<ex::completion_signatures_of_t<decltype(offer)>,
                             ex::completion_signatures<ex::set_value_t()>>);

  static_assert(ex::sender_to<decltype(offer), throwing_capture>);

  static_assert(!ex::sender_to<decltype(offer), throwing_capture &>);

  static_assert(ex::sender_to<decltype(offer), receiver &>);

  check_self_destruction<decltype(offer), 1>(offer, [] {});
}

void manual_limits_and_clock() {
  ex::manual_execution_context context;

  ex::manual_execution_context other;

  const auto scheduler = context.get_scheduler();
  check_scheduler(scheduler);
  check(scheduler != other.get_scheduler());

  const auto epoch = context.now();

  int first = 0;

  int second = 0;

  int relative = 0;

  int absolute = 0;

  int past = 0;

  int nonpositive = 0;

  auto first_work = ex::connect(ex::schedule(scheduler), receiver{&first});
  auto second_work = ex::connect(ex::schedule(scheduler), receiver{&second});
  const auto relative_offer = scheduler.schedule_after(2ms);
  auto relative_work = ex::connect(relative_offer, receiver{&relative});
  auto absolute_work =
      ex::connect(scheduler.schedule_at(epoch + 2ms), receiver{&absolute});

  ex::start(first_work);
  ex::start(second_work);
  ex::start(absolute_work);

  check(context.run_some(0) == 0 && first == 0 && second == 0);
  check(context.run_some(1) == 1 && first == 1 && second == 0);
  check(context.run_one() && second == 1);
  context.run_until_idle();
  check(context.now() == epoch && absolute == 0);
  check(context.advance_by(1ms));

  ex::start(relative_work);

  check(context.advance_to(epoch + 2ms));

  check(absolute == 0 && relative == 0);
  check(context.run_some(5) == 1 && absolute == 1 && relative == 0);
  check(context.advance_by(1ms));

  auto past_work = ex::connect(scheduler.schedule_at(epoch), receiver{&past});
  auto nonpositive_work =
      ex::connect(scheduler.schedule_after(-1ms), receiver{&nonpositive});

  ex::start(past_work);
  ex::start(nonpositive_work);

  context.run_until_idle();

  check(relative == 1 && past == 1 && nonpositive == 1);

  check(!context.advance_by(-1ms) && !context.advance_to(epoch));
  check(context.now() == epoch + 3ms);
}

void manual_closes_and_reports_overflow() {
  ex::manual_execution_context context;
  const auto scheduler = context.get_scheduler();

  const auto excessive = std::chrono::hours::max();
  check(!context.advance_by(excessive));
  check_self_destruction<decltype(scheduler.schedule_after(excessive)), -2>(
      scheduler.schedule_after(excessive), [] {});

  const auto deadline = decltype(context)::time_point::max();
  check(context.advance_to(deadline));
  check(!context.advance_by(1ms));
  check(context.now() == deadline);

  check_self_destruction<decltype(scheduler.schedule_after(1ms)), -2>(
      scheduler.schedule_after(1ms), [] {});
  check_self_destruction<decltype(scheduler.schedule_at(deadline)), 1>(
      scheduler.schedule_at(deadline), [&] { check(context.run_one()); });

  sched_flow::inplace_stop_source source;

  int result = 0;
  auto pending = ex::connect(ex::schedule(scheduler),
                             receiver{&result, source.get_token()});
  ex::start(pending);

  context.finish();
  context.finish();

  check(source.request_stop() && result == 0);
  check(context.run_one() && result == -1);

  check_self_destruction<decltype(ex::schedule(scheduler)), -1>(
      ex::schedule(scheduler), [] {});

  check(!context.run_one());
}

void manual_limits_reentrant_work_and_drains_accepted_timers() {
  ex::manual_execution_context context;
  const auto scheduler = context.get_scheduler();
  const auto offer = ex::schedule(scheduler);

  int child_result = 0;

  int parent_result = 0;

  auto child = ex::connect(offer, receiver{&child_result});
  auto parent = ex::connect(
      offer, receiver{&parent_result, {}, &child, [](void *address) noexcept {
                        ex::start(*static_cast<decltype(child) *>(address));
                      }});
  ex::start(parent);

  check(context.run_some(1) == 1 && parent_result == 1 && child_result == 0);

  int first = 0;

  int second = 0;

  const auto timer = scheduler.schedule_after(1ms);
  auto first_work = ex::connect(timer, receiver{&first});
  auto second_work = ex::connect(timer, receiver{&second});

  ex::start(first_work);
  ex::start(second_work);

  context.finish();
  context.run_until_idle();

  check(child_result == 1 && first == 0 && second == 0);

  check(context.advance_by(1ms));
  check(context.run_one() && first == 1 && second == 0);
  check(context.run_one() && second == 1);
}

void loop_finishes_before_run_and_drains_reentrant_work() {
  ex::run_loop loop;

  ex::run_loop other;

  const auto scheduler = loop.get_scheduler();
  check_scheduler(scheduler);

  check_scheduler(loop.get_static_scheduler());

  check(scheduler != other.get_scheduler());
  const auto offer = ex::schedule(scheduler);

  static_assert(
      std::same_as<ex::completion_signatures_of_t<decltype(offer)>,
                   ex::completion_signatures<
                       ex::set_value_t(), ex::set_error_t(std::exception_ptr),
                       ex::set_stopped_t()>>);

  static_assert(
      std::same_as<
          ex::completion_signatures_of_t<decltype(ex::schedule(
              loop.get_static_scheduler()))>,
          ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t()>>);

  static_assert(ex::sender_to<decltype(offer), throwing_capture &>);

  static_assert(
      !noexcept(ex::connect(offer, std::declval<throwing_capture &>())));

  static_assert(
      !ex::sender_to<decltype(ex::schedule(loop.get_static_scheduler())),
                     throwing_capture &>);

  bool connect_failed = false;

  throwing_capture capture;
  try {
    [[maybe_unused]] auto unstarted = ex::connect(offer, capture);
  } catch (const capture_failure &) {
    connect_failed = true;
  }

  check(connect_failed);

  check(ex::get_completion_scheduler<ex::set_stopped_t>(ex::get_env(offer)) ==
        scheduler);

  int child_result = 0;

  int running_result = 0;

  int cancelled_result = 0;

  sched_flow::inplace_stop_source source;

  auto child = ex::connect(offer, receiver{&child_result});
  auto running = ex::connect(
      offer, receiver{&running_result, {}, &child, [](void *address) noexcept {
                        ex::start(*static_cast<decltype(child) *>(address));
                      }});
  auto cancelled =
      ex::connect(offer, receiver{&cancelled_result, source.get_token()});

  ex::start(running);
  ex::start(cancelled);

  check(source.request_stop());

  loop.finish();
  loop.finish();

  check(running_result == 0 && cancelled_result == 0 && child_result == 0);

  loop.run();

  check(running_result == 1 && cancelled_result == -1 && child_result == 1);
}

void loop_wakes_and_publishes_multiple_producers() {
  ex::run_loop loop;
  const auto offer = ex::schedule(loop.get_scheduler());

  std::latch dispatched{1};

  int wakeup = 0;
  auto handshake = ex::connect(
      offer, receiver{&wakeup, {}, &dispatched, [](void *address) noexcept {
                        static_cast<std::latch *>(address)->count_down();
                      }});

  std::thread driver([&] { loop.run(); });

  ex::start(handshake);

  dispatched.wait();

  check(wakeup == 1);

  struct receipt {
    int result = 0;
    int published = 0;
    std::thread::id driver_id;
  };

  constexpr std::size_t count = 64;

  std::array<receipt, count> first{};

  std::array<receipt, count> second{};

  const auto connect_batch = [&]<std::size_t... I>(auto &receipts,
                                                   std::index_sequence<I...>) {
    const auto on_complete = [](void *address) noexcept {
      const auto &work = *static_cast<receipt *>(address);

      check(work.published == 42);
      check(work.driver_id == std::this_thread::get_id());
    };

    return std::array{ex::connect(
        offer,
        receiver{&receipts[I].result, {}, &receipts[I], on_complete})...};
  };
  auto first_work = connect_batch(first, std::make_index_sequence<count>{});
  auto second_work = connect_batch(second, std::make_index_sequence<count>{});

  const auto driver_id = driver.get_id();

  std::latch producing{2};
  const auto submit = [&](auto &receipts, auto &work) {
    producing.arrive_and_wait();

    for (std::size_t index = 0; index != count; ++index) {
      receipts[index].published = 42;
      receipts[index].driver_id = driver_id;
      ex::start(work[index]);
    }
  };
  std::thread submitter([&] { submit(first, first_work); });
  submit(second, second_work);

  submitter.join();

  loop.finish();

  driver.join();

  for (std::size_t index = 0; index != count; ++index) {
    check(first[index].result == 1 && second[index].result == 1);
  }
}

void loop_stopped_receiver_can_destroy_state() {
  ex::run_loop loop;

  sched_flow::inplace_stop_source source;
  check(source.request_stop());

  const auto offer = ex::schedule(loop.get_scheduler());
  check_self_destruction<decltype(offer), -1>(
      offer,
      [&] {
        loop.finish();
        loop.run();
      },
      source.get_token());
}

} // namespace

int main() {
  inline_completes_in_start();

  manual_limits_and_clock();

  manual_closes_and_reports_overflow();

  manual_limits_reentrant_work_and_drains_accepted_timers();

  loop_finishes_before_run_and_drains_reentrant_work();

  loop_wakes_and_publishes_multiple_producers();

  loop_stopped_receiver_can_destroy_state();
  {
    ex::run_loop loop;
    const auto offer = ex::schedule(loop.get_static_scheduler());
    check_self_destruction<decltype(offer), 1>(offer, [&] {
      loop.finish();
      loop.run();
    });
  }
}

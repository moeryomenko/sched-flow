#include <sched-flow/hosted.hpp>

#include <chrono>
#include <concepts>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string_view>
#include <utility>

#if defined(TEST_WITHOUT_EXCEPTIONS) &&                                        \
    (defined(__cpp_exceptions) || defined(_CPPUNWIND))
#error "This installed hosted regression must compile without exceptions"
#endif

namespace ex = sched_flow::execution;
using namespace std::chrono_literals;

namespace {

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

enum class outcome : unsigned char {
  pending,
  value,
  stopped,
  invalid_deadline
};

struct observations {
  bool stop_requested = false;
  int stop_queries = 0;
  int live_tokens = 0;
  int live_environments = 0;
  outcome result = outcome::pending;
};

class stop_token {
public:
  template <class F>
  using callback_type = sched_flow::never_stop_token::callback_type<F>;

  explicit stop_token(observations &seen) noexcept : seen_(&seen) {
    ++seen_->live_tokens;
  }
  stop_token(const stop_token &other) noexcept : stop_token(*other.seen_) {}
  stop_token &operator=(stop_token other) noexcept {
    std::swap(seen_, other.seen_);
    return *this;
  }
  ~stop_token() { --seen_->live_tokens; }

  bool stop_requested() const & noexcept {
    check(seen_->live_environments == 1);
    ++seen_->stop_queries;

    return seen_->stop_requested;
  }
  bool stop_requested() && { std::abort(); }
  static bool stop_possible() noexcept { return true; }
  bool operator==(const stop_token &) const noexcept = default;

private:
  observations *seen_;
};

static_assert(sched_flow::stoppable_token<stop_token>);
static_assert(!noexcept(std::declval<stop_token>().stop_requested()));

struct receiver {
  using receiver_concept = ex::receiver_t;

  struct environment {
    explicit environment(observations &seen) noexcept : seen(seen) {
      ++seen.live_environments;
    }
    environment(const environment &) = delete;
    ~environment() { --seen.live_environments; }

    stop_token query(sched_flow::get_stop_token_t) const noexcept {
      return stop_token(seen);
    }

    observations &seen;
  };

  observations &seen;
  void *owner;
  void (*destroy)(void *) noexcept;

  environment get_env() const noexcept { return environment(seen); }

  void set_value() && noexcept { complete(outcome::value); }
  void set_stopped() && noexcept { complete(outcome::stopped); }
  void set_error(ex::manual_timer_error error) && noexcept {
    check(error == ex::manual_timer_error::invalid_deadline);

    complete(outcome::invalid_deadline);
  }
  void set_error(const std::exception_ptr &) && noexcept { std::abort(); }

private:
  void complete(outcome result) noexcept {
    check(seen.live_tokens == 0 && seen.live_environments == 0);
    check(seen.result == outcome::pending);
    seen.result = result;
    destroy(owner);
  }
};

void run(ex::sender auto sender, observations &seen, outcome expected,
         auto drive) {
  using operation = ex::connect_result_t<decltype(sender), receiver>;

  std::unique_ptr<operation> state;

  state.reset(new operation(ex::connect(
      sender,
      receiver{seen, &state, [](void *owner) noexcept {
                 static_cast<std::unique_ptr<operation> *>(owner)->reset();
               }})));
  ex::start(*state);
  drive();
  check(!state && seen.result == expected);
}

void query_stop_through_a_const_lvalue() {
  ex::manual_execution_context manual;
  const auto scheduler = manual.get_scheduler();
  const auto drive_manual = [&] { check(manual.run_one()); };

  observations ready{.stop_requested = true};
  run(ex::schedule(scheduler), ready, outcome::stopped, drive_manual);

  observations timer;
  run(scheduler.schedule_after(1ms), timer, outcome::value, [&] {
    check(manual.advance_by(1ms));

    drive_manual();
  });

  check(ready.stop_queries == 1 && timer.stop_queries == 1);

  ex::run_loop hosted_loop;

  observations hosted{.stop_requested = true};
  run(ex::schedule(hosted_loop.get_scheduler()), hosted, outcome::stopped, [&] {
    hosted_loop.finish();
    hosted_loop.run();
  });

  ex::run_loop static_loop;

  observations caller_backed;
  run(ex::schedule(static_loop.get_static_scheduler()), caller_backed,
      outcome::value, [&] {
        static_loop.finish();
        static_loop.run();
      });

  check(hosted.stop_queries == 1 && caller_backed.stop_queries == 1);
}

void invalid_deadlines_take_precedence_after_finish() {
  ex::manual_execution_context manual;
  const auto scheduler = manual.get_scheduler();

  using clock = ex::manual_execution_context;

  const auto excessive = scheduler.schedule_after(std::chrono::hours::max());

  static_assert(
      std::same_as<
          ex::completion_signatures_of_t<decltype(excessive)>,
          ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t(),
                                    ex::set_error_t(ex::manual_timer_error)>>);

  check(manual.advance_to(clock::time_point::max()));
  manual.finish();

  observations conversion_overflow;
  run(excessive, conversion_overflow, outcome::invalid_deadline, [] {});

  observations addition_overflow;
  run(scheduler.schedule_after(clock::duration{1}), addition_overflow,
      outcome::invalid_deadline, [] {});

  observations representable;
  run(scheduler.schedule_after(clock::duration::zero()), representable,
      outcome::stopped, [] {});

  check(conversion_overflow.stop_queries == 0 &&
        addition_overflow.stop_queries == 0 && representable.stop_queries == 0);

  check(!manual.run_one());
}

} // namespace

int main(int argc, char **argv) {
  check(argc == 2);

  const std::string_view test(argv[1]);
  if (test == "stop") {
    query_stop_through_a_const_lvalue();
  } else {
    check(test == "deadline");

    invalid_deadlines_take_precedence_after_finish();
  }
}

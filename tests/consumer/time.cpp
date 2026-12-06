#include <sched-flow/ext/cleanup.hpp>
#include <sched-flow/ext/scope.hpp>
#include <sched-flow/ext/time.hpp>
#include <sched-flow/static-connect.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <utility>

#if defined(TEST_WITHOUT_EXCEPTIONS) &&                                        \
    (defined(__cpp_exceptions) || defined(_CPPUNWIND))
#error "The installed STATIC TIME test must compile without exceptions"
#endif

namespace ex = sched_flow::execution;
using namespace std::chrono_literals;

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

namespace time = sched_flow::ext;

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

enum class outcome : std::uint8_t {
  pending,
  value,
  error,
  stopped,
  expired,
  unavailable
};

struct observations {
  outcome result = outcome::pending;
  std::size_t index = 0;
  int payload = 0;
  ex::static_operation *facade = nullptr;
};

struct receiver {
  using receiver_concept = ex::receiver_t;

  struct environment {
    sched_flow::inplace_stop_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };

  observations *seen;
  sched_flow::inplace_stop_token token{};

  auto get_env() const noexcept { return environment{token}; }
  void set_value() && noexcept { record(outcome::value); }
  void set_value(int value) && noexcept {
    seen->payload = value;
    record(outcome::value);
  }
  template <std::size_t I>
  void set_value(time::indexed_result<I, std::tuple<int>> &&value) && noexcept {
    seen->index = I;
    seen->payload = std::get<0>(value.payload);
    record(outcome::value);
  }
  template <std::size_t I>
  void set_value(time::indexed_result<I, std::tuple<>> &&) && noexcept {
    seen->index = I;
    record(outcome::value);
  }
  template <std::size_t I>
  void set_error(time::indexed_result<I, int> &&error) && noexcept {
    seen->index = I;
    seen->payload = error.payload;
    record(outcome::error);
  }
  template <std::size_t I>
  void set_error(
      time::indexed_result<I, ex::manual_timer_error> &&error) && noexcept {
    std::move(*this).set_error(error.payload);
  }
  void set_error(ex::manual_timer_error error) && noexcept {
    check(error == ex::manual_timer_error::invalid_deadline);

    record(outcome::error);
  }
  void set_error(int error) && noexcept {
    seen->payload = error;
    record(outcome::error);
  }
  void set_error(const std::exception_ptr &error) && noexcept {
    check(static_cast<bool>(error));

    record(outcome::error);
  }
  template <std::size_t I>
  void
  set_error(time::indexed_result<I, std::exception_ptr> &&error) && noexcept {
    seen->index = I;
    std::move(*this).set_error(std::move(error.payload));
  }
  void set_error(time::timeout_error error) && noexcept {
    record(error == time::timeout_error::expired ? outcome::expired
                                                 : outcome::unavailable);
  }
  void set_stopped() && noexcept { record(outcome::stopped); }

private:
  void record(outcome result) noexcept {
    check(seen->result == outcome::pending);

    seen->result = result;
    if (seen->facade != nullptr) {
      seen->facade->reset();
    }
  }
};

template <bool Static = true, class Sender>
void run(Sender &&sender, receiver result, auto drive) {
  if constexpr (!Static) {
    auto operation = ex::connect(std::forward<Sender>(sender), result);
    ex::start(operation);
    drive();
  } else {
    constexpr auto needs =
        *ex::static_connection_requirements<Sender, receiver &>();
    alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
    ex::static_operation_storage storage(bytes);
    auto operation = ex::try_prepare_static_connection(
        storage, std::forward<Sender>(sender), result);
    check(operation.has_value());
    result.seen->facade = &*operation;
    ex::start(*operation);
    drive();
    operation->reset();
    result.seen->facade = nullptr;

    check(storage.idle());
  }
}

void timers() {
  ex::manual_execution_context clock;
  const auto scheduler = clock.get_scheduler();

  observations relative;

  auto timer = time::schedule_after(scheduler, 3ms);

  check(clock.advance_by(2ms));
  run(timer, {&relative}, [&] {
    check(clock.advance_by(2ms) && !clock.run_one());
    check(clock.advance_by(1ms) && clock.run_one());
  });

  check(relative.result == outcome::value);

  observations past;
  run(time::schedule_at(scheduler, time::monotonic_clock::time_point{}),
      {&past}, [&] { check(clock.run_one()); });

  check(past.result == outcome::value);

  observations conversion_overflow;
  run(time::schedule_after(scheduler, std::chrono::hours::max()),
      {&conversion_overflow}, [] {});

  check(conversion_overflow.result == outcome::error);

  check(clock.advance_to(time::monotonic_clock::time_point::max()));

  observations addition_overflow;
  run(time::schedule_after(scheduler, 1ms), {&addition_overflow}, [] {});

  check(addition_overflow.result == outcome::error);
}

void races() {
  observations value;

  bool late_started = false;

  bool late_saw_stop = false;
  auto late = ex::then(ex::read_env(sched_flow::get_stop_token),
                       [&](const auto &token) noexcept {
                         late_started = true;
                         late_saw_stop = token.stop_requested();

                         return 2;
                       });
  run(time::when_any(ex::just(7), std::move(late)), {&value}, [] {});

  check(value.result == outcome::value && value.index == 0 &&
        value.payload == 7 && late_started && late_saw_stop);

  ex::manual_execution_context clock;
  auto delayed = [&] {
    return ex::then(time::schedule_after(clock.get_scheduler(), 1ms),
                    []() noexcept { return 1; });
  };

  observations error;
  run(time::when_any(delayed(), ex::just_error(9)), {&error}, [&] {
    check(error.result == outcome::pending);

    check(clock.advance_by(1ms) && clock.run_one());
  });

  check(error.result == outcome::error && error.index == 1 &&
        error.payload == 9);

  observations loser_error;
  run(time::when_any(ex::just(5), ex::just_error(9)), {&loser_error}, [] {});

  check(loser_error.result == outcome::value && loser_error.payload == 5);

  observations nested;

  auto conditional = ex::let_value(
      ex::just(2), [](int &value) noexcept { return ex::just(value + 1); });
  auto normalized =
      ex::then(ex::stopped_as_optional(std::move(conditional)),
               [](const auto &value) noexcept { return value.value_or(0); });
  run(time::when_any(std::move(normalized), ex::just(9)), {&nested}, [] {});

  check(nested.result == outcome::value && nested.payload == 3);

  observations stopped;
  run(time::when_any(ex::just_stopped(), ex::just_error(6)), {&stopped}, [] {});

  check(stopped.result == outcome::stopped);

  sched_flow::inplace_stop_source source;
  check(source.request_stop());

  observations downstream;

  late_started = false;
  run(time::when_any(ex::then(ex::just(),
                              [&]() noexcept {
                                late_started = true;
                                return 2;
                              })),
      {&downstream, source.get_token()}, [] {});
  check(downstream.result == outcome::stopped && !late_started);
}

struct immediate_timer_scheduler {
  using scheduler_concept = ex::scheduler_t;

  struct attributes {
    auto query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept {
      return immediate_timer_scheduler{};
    }
  };

  struct sender {
    using sender_concept = ex::sender_t;
    using completion_signatures = ex::completion_signatures<ex::set_value_t()>;

    attributes get_env() const noexcept { return {}; }
    auto connect(ex::receiver auto downstream) const noexcept {
      return ex::connect(ex::just(), std::move(downstream));
    }
  };

  sender schedule() const noexcept { return {}; }
  auto schedule_after(std::chrono::milliseconds) const noexcept {
    return sender{};
  }
  bool operator==(const immediate_timer_scheduler &) const noexcept = default;
};

void timeouts() {
  ex::manual_execution_context clock;
  const auto scheduler = clock.get_scheduler();

  bool primary_started = false;
  auto primary = [&] {
    return ex::then(ex::just(), [&]() noexcept {
      primary_started = true;
      return 42;
    });
  };

  observations value;
  run(time::timeout_after(primary(), scheduler, 1ms), {&value}, [&] {
    check(primary_started && value.result == outcome::pending);

    check(clock.advance_by(1ms) && clock.run_one());
  });

  check(value.result == outcome::value && value.payload == 42);

  observations primary_error;
  run(time::timeout_after(ex::just_error(6), scheduler, 1ms), {&primary_error},
      [&] { check(clock.advance_by(1ms) && clock.run_one()); });

  check(primary_error.result == outcome::error && primary_error.payload == 6);

  observations primary_stop;
  run(time::timeout_after(ex::just_stopped(), scheduler, 1ms), {&primary_stop},
      [&] { check(clock.advance_by(1ms) && clock.run_one()); });

  check(primary_stop.result == outcome::stopped);

  primary_started = false;

  observations inline_expiry;
  run(time::timeout_after(primary(), immediate_timer_scheduler{}, 1ms),
      {&inline_expiry}, [] {});

  check(inline_expiry.result == outcome::expired && !primary_started);

  observations expiry_during_primary_start;
  auto reentrant_primary = ex::then(ex::just(), [&]() noexcept {
    check(clock.advance_by(1ms) && clock.run_one());

    check(expiry_during_primary_start.result == outcome::pending);

    return 17;
  });
  run(time::timeout_after(std::move(reentrant_primary), scheduler, 1ms),
      {&expiry_during_primary_start}, [] {});

  check(expiry_during_primary_start.result == outcome::expired);

  observations expiry;
  run(time::timeout_after(time::schedule_after(scheduler, 2ms), scheduler, 1ms),
      {&expiry}, [&] {
        check(clock.advance_by(1ms) && clock.run_one());

        check(expiry.result == outcome::pending);

        check(clock.advance_by(1ms) && clock.run_one());
      });

  check(expiry.result == outcome::expired);

  observations provider_error;
  run(time::timeout_after(primary(), scheduler, std::chrono::hours::max()),
      {&provider_error}, [] {});

  check(provider_error.result == outcome::error && !primary_started);

  sched_flow::inplace_stop_source source;

  observations downstream;
  run(time::timeout_after(time::schedule_after(scheduler, 2ms), scheduler, 1ms),
      {&downstream, source.get_token()}, [&] {
        check(source.request_stop());

        check(clock.advance_by(1ms) && clock.run_one());

        check(downstream.result == outcome::pending);

        check(clock.advance_by(1ms) && clock.run_one());
      });

  check(downstream.result == outcome::stopped);

  clock.finish();

  observations independent_stop;
  run(time::timeout_after(primary(), scheduler, 1ms), {&independent_stop},
      [] {});

  check(independent_stop.result == outcome::unavailable && !primary_started);
}

void repetition() {
  unsigned iterations = 0;

  observations completed;
  run(time::repeat_n(
          [&]() noexcept {
            ++iterations;
            return ex::just(7);
          },
          100000),
      {&completed}, [] {});
  check(completed.result == outcome::value && iterations == 100000);

  ex::manual_execution_context clock;

  sched_flow::inplace_stop_source source;

  observations stopped;

  iterations = 0;
  run(time::repeat_n(
          [&]() noexcept {
            ++iterations;
            return time::schedule_after(clock.get_scheduler(), 1ms);
          },
          5),
      {&stopped, source.get_token()}, [&] {
        check(iterations == 1);
        check(clock.advance_by(1ms) && clock.run_one() && iterations == 2);

        check(source.request_stop());

        check(clock.advance_by(1ms) && clock.run_one());
        check(!clock.run_one());
      });
  check(stopped.result == outcome::stopped && iterations == 2);
}

template <bool Static> void timed_fan_in_under_cleanup() {
  ex::manual_execution_context clock;
  const auto scheduler = clock.get_scheduler();

  observations result;

  int releases = 0;
  auto work = time::with_resource(
      ex::just(12),
      [&](int &handle) noexcept {
        auto primary = ex::bulk(
            ex::when_all(ex::just(handle),
                         time::schedule_at(scheduler, clock.now() + 1ms)),
            1, [](int, int &value) noexcept { ++value; });

        return time::when_any(std::move(primary),
                              time::schedule_after(scheduler, 2ms));
      },
      [&](int &handle) noexcept {
        return ex::then(ex::just(), [&]() noexcept {
          check(handle == 12);

          ++releases;
        });
      });
  run<Static>(std::move(work), {&result}, [&] {
    check(clock.advance_by(1ms) && clock.run_one());

    check(releases == 0 && result.result == outcome::pending);

    check(clock.advance_by(1ms) && clock.run_one() && !clock.run_one());
  });
  check(releases == 1 && result.result == outcome::value && result.index == 0 &&
        result.payload == 13);
}

struct cleanup_trace {
  int retirements = 0;
  int releases = 0;
};

struct borrowed_callable {
  int *handle;
  cleanup_trace &trace;

  borrowed_callable(int &handle, cleanup_trace &trace) noexcept
      : handle(&handle), trace(trace) {}
  borrowed_callable(borrowed_callable &&other) noexcept
      : handle(std::exchange(other.handle, nullptr)), trace(other.trace) {}
  ~borrowed_callable() {
    if (handle != nullptr) {
      check(*handle == 41);
      ++trace.retirements;
    }
  }

  int operator()() const noexcept { return *handle; }
};

template <bool Repeat, bool Static> void cleanup_waits_for_timed_control() {
  ex::manual_execution_context clock;
  const auto scheduler = clock.get_scheduler();

  sched_flow::inplace_stop_source source;

  observations result;

  cleanup_trace trace;
  auto work = time::with_resource(
      ex::just(41),
      [&](int &handle) noexcept {
        auto make_child = [&]() noexcept {
          return ex::then(time::schedule_at(scheduler, clock.now() + 1ms),
                          borrowed_callable{handle, trace});
        };
        if constexpr (Repeat) {
          return time::repeat_n(make_child, 1);
        } else {
          return time::when_any(make_child());
        }
      },
      [&](int &handle) noexcept {
        return ex::then(ex::just(), [&]() noexcept {
          check(trace.retirements == 1 && handle == 41);

          handle = 0;
          ++trace.releases;
        });
      });
  run<Static>(std::move(work), {&result, source.get_token()}, [&] {
    check(!clock.run_one() && trace.releases == 0);
    if constexpr (Repeat) {
      check(source.request_stop());
    }

    check(clock.advance_by(1ms) && clock.run_one() && !clock.run_one());
  });
  check(trace.retirements == 1 && trace.releases == 1);
  check(result.result == (Repeat ? outcome::stopped : outcome::value));
}

struct scope_trace {
  bool fan_retired = false;
  bool timer_retired = false;
  bool cleaned = false;
  bool tail_returning = false;
  bool joined = false;
};

struct retirement_marker {
  bool *retired;

  explicit retirement_marker(bool &flag) noexcept : retired(&flag) {}
  retirement_marker(retirement_marker &&other) noexcept
      : retired(std::exchange(other.retired, nullptr)) {}
  ~retirement_marker() {
    if (retired != nullptr) {
      *retired = true;
    }
  }
};

template <class Scheduler> struct scoped_join_receiver {
  using receiver_concept = ex::receiver_t;

  struct environment {
    Scheduler scheduler;
    Scheduler query(ex::get_scheduler_t) const noexcept { return scheduler; }
  };

  Scheduler scheduler;
  scope_trace &trace;

  auto get_env() const noexcept { return environment{scheduler}; }
  void set_value() && noexcept {
    check(trace.cleaned && trace.tail_returning && trace.fan_retired &&
          trace.timer_retired && !trace.joined);
    trace.joined = true;
  }
  void set_error(time::scope_join_error) && noexcept { std::abort(); }
};

struct scoped_race_receiver {
  using receiver_concept = ex::receiver_t;

  scope_trace &trace;
  void *owner;
  void (*reset)(void *) noexcept;

  void
  set_value(time::indexed_result<0, std::tuple<int>> &&result) && noexcept {
    auto &observed = trace;
    reset(owner);

    check(std::get<0>(result.payload) == 7 && observed.cleaned &&
          !observed.fan_retired && !observed.timer_retired);
    check(!observed.joined);
    observed.tail_returning = true;
  }
  void set_value(time::indexed_result<1, std::tuple<>> &&) && noexcept {
    std::abort();
  }
  void
  set_error(time::indexed_result<1, ex::manual_timer_error> &&) && noexcept {
    std::abort();
  }
  void set_stopped() && noexcept { std::abort(); }
};

template <bool Composed, bool Static> void scope_joins_timed_race_after_tail() {
  ex::manual_execution_context clock;

  time::counting_scope scope;

  scope_trace trace;

  const auto scheduler = clock.get_scheduler();
  auto loser =
      ex::then(time::schedule_after(scheduler, 2ms),
               [marker = retirement_marker(trace.timer_retired)]() noexcept {});
  auto work = [&] {
    auto value = [marker = retirement_marker(trace.fan_retired)]() noexcept {
      return 7;
    };
    auto timer = time::schedule_at(scheduler, clock.now() + 1ms);
    if constexpr (Composed) {
      return scope.get_token().nest(time::finally_always(
          time::when_any(ex::when_all(std::move(timer),
                                      ex::then(ex::just(), std::move(value))),
                         std::move(loser)),
          ex::then(ex::just(), [&]() noexcept { trace.cleaned = true; })));
    } else {
      return scope.get_token().nest(time::when_any(
          ex::then(std::move(timer),
                   [value = std::move(value), &trace]() noexcept {
                     trace.cleaned = true;
                     return value();
                   }),
          std::move(loser)));
    }
  }();
  auto join = ex::connect(scope.join(),
                          scoped_join_receiver{ex::inline_scheduler{}, trace});

  auto drive = [&] {
    scope.close();

    ex::start(join);

    check(clock.advance_by(1ms) && clock.run_one());
    check(trace.cleaned == !Composed && !trace.joined);
    check(clock.advance_by(1ms) && clock.run_one() && !clock.run_one());

    check(trace.tail_returning && trace.joined);
  };
  if constexpr (Static) {
    constexpr auto needs =
        *ex::static_connection_requirements<decltype(work),
                                            scoped_race_receiver>();
    alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
    ex::static_operation_storage storage(bytes);
    std::optional<ex::static_operation> owner;
    auto prepared = ex::try_prepare_static_connection(
        storage, std::move(work),
        scoped_race_receiver{
            trace, &owner, [](void *ptr) noexcept {
              static_cast<std::optional<ex::static_operation> *>(ptr)->reset();
            }});
    check(prepared.has_value());
    owner.emplace(std::move(*prepared));
    ex::start(*owner);
    drive();
    check(!owner && storage.idle());
  } else {
    using operation =
        ex::connect_result_t<decltype(work), scoped_race_receiver>;

    std::unique_ptr<operation> owner;

    owner.reset(new operation(ex::connect(
        std::move(work),
        scoped_race_receiver{
            trace, &owner, [](void *ptr) noexcept {
              static_cast<std::unique_ptr<operation> *>(ptr)->reset();
            }})));
    ex::start(*owner);
    drive();
    check(!owner);
  }
}

#ifndef TEST_WITHOUT_EXCEPTIONS
struct throwing_payload {
  throwing_payload() = default;
  throwing_payload(const throwing_payload &) {
    throw std::runtime_error("result capture");
  }
};

struct payload_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(const throwing_payload &)>;

  template <ex::receiver_of<completion_signatures> R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R result;
    operation(operation &&) = delete;
    explicit operation(R receiver) noexcept : result(std::move(receiver)) {}
    void start() & noexcept {
      const throwing_payload payload;
      ex::set_value(std::move(result), payload);
    }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R result) const noexcept {
    return operation<R>(std::move(result));
  }
};

struct capture_receiver : receiver {
  using receiver::set_value;
  void set_value(
      time::indexed_result<0, std::tuple<throwing_payload>> &&) && noexcept {
    std::abort();
  }
  void set_value(throwing_payload &&) && noexcept { std::abort(); }
};

void hosted_capture_errors() {
  observations any;
  auto race = ex::connect(time::when_any(payload_sender{}, ex::just_error(9)),
                          capture_receiver{{&any}});
  ex::start(race);

  check(any.result == outcome::error && any.index == 0);

  ex::manual_execution_context clock;

  observations timeout;
  auto deadline = ex::connect(
      time::timeout_after(payload_sender{}, clock.get_scheduler(), 1ms),
      capture_receiver{{&timeout}});
  ex::start(deadline);

  check(timeout.result == outcome::pending);

  check(clock.advance_by(1ms) && clock.run_one());

  check(timeout.result == outcome::error);

  observations repeat;
  auto iterations =
      ex::connect(time::repeat_n(
                      []() -> decltype(ex::just()) {
                        throw std::runtime_error("iteration factory");
                      },
                      1),
                  receiver{&repeat});
  ex::start(iterations);

  check(repeat.result == outcome::error);
}
#endif

} // namespace

int main() {
  erased_test::fail_ordinary_allocation = true;

  timers();

  races();

  timeouts();

  repetition();

  timed_fan_in_under_cleanup<true>();

  cleanup_waits_for_timed_control<false, true>();

  cleanup_waits_for_timed_control<true, true>();

  scope_joins_timed_race_after_tail<true, true>();

  scope_joins_timed_race_after_tail<false, true>();

  erased_test::fail_ordinary_allocation = false;
#ifndef TEST_WITHOUT_EXCEPTIONS
  timed_fan_in_under_cleanup<false>();

  cleanup_waits_for_timed_control<false, false>();

  cleanup_waits_for_timed_control<true, false>();

  scope_joins_timed_race_after_tail<true, false>();

  scope_joins_timed_race_after_tail<false, false>();

  hosted_capture_errors();
#endif
}

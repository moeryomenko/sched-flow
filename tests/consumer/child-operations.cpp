#include <sched-flow/execution.hpp>
#include <sched-flow/hosted.hpp>

#include <cstdlib>
#include <memory>
#include <optional>

namespace {

namespace ex = sched_flow::execution;

[[maybe_unused]] void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

template <class Sch> struct environment {
  Sch scheduler;

  Sch query(ex::get_scheduler_t) const noexcept { return scheduler; }
};

struct observe {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(int value) && noexcept { *result = value; }
  void set_error(int value) && noexcept { *result = -value; }
  void set_error(const std::exception_ptr &) && noexcept { *result = -100; }
  void set_stopped() && noexcept { *result = -200; }
};

template <class Sch> struct with_scheduler : observe {
  Sch scheduler;

  environment<Sch> get_env() const noexcept { return {scheduler}; }
};

template <class S, class R> void run(S &&sender, R receiver) {
  auto operation = ex::connect(std::forward<S>(sender), std::move(receiver));
  ex::start(operation);
}

template <class S, class R>
concept connects =
    requires { ex::connect(std::declval<S>(), std::declval<R>()); };

struct not_a_sender {
  int operator()(int &) && noexcept;
};

using invalid_let = decltype(ex::let_value(ex::just(2), not_a_sender{}));
static_assert(!ex::sender_in<invalid_let>);
static_assert(!connects<invalid_let, observe>);
using needs_origin = decltype(ex::on(ex::inline_scheduler{}, ex::just(2)));
static_assert(!ex::sender_in<needs_origin>);
static_assert(!connects<needs_origin, observe>);
using needs_origin_for_closure =
    decltype(ex::on(ex::just(2), ex::inline_scheduler{},
                    ex::then([](int value) noexcept { return value; })));
static_assert(!ex::sender_in<needs_origin_for_closure>);
static_assert(!connects<needs_origin_for_closure, observe>);

#if defined(TEST_WITHOUT_EXCEPTIONS)

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error                                                                         \
    "This installed child-operations consumer must compile without exceptions"
#endif

struct identity_child {
  auto operator()(int &value) && noexcept { return ex::just(value); }
};

using hosted_sender = decltype(ex::let_value(ex::just(2), identity_child{}));
static_assert(!ex::sender_in<hosted_sender>);
static_assert(!connects<hosted_sender, observe>);
using hosted_transfer =
    decltype(ex::schedule_from(ex::inline_scheduler{}, ex::just(1)));
static_assert(!ex::sender_in<hosted_transfer>);
static_assert(!connects<hosted_transfer, observe>);

#else

void selected_and_forwarded_channels() {
  int result = 0;
  run(ex::just(10) |
          ex::let_value([](int &value) noexcept { return ex::just(++value); }),
      observe{&result});
  check(result == 11);
  run(ex::let_error(ex::just_error(7),
                    [](int &value) noexcept { return ex::just(value * 2); }),
      observe{&result});
  check(result == 14);
  run(ex::let_stopped(ex::just_stopped(),
                      []() noexcept { return ex::just(3); }),
      observe{&result});
  check(result == 3);
  run(ex::let_value(ex::just_error(9), not_a_sender{}), observe{&result});
  check(result == -9);
}

void staged_transitions() {
  ex::manual_execution_context target;

  ex::manual_execution_context origin;

  const auto on_target = target.get_scheduler();

  const auto on_origin = origin.get_scheduler();

  int result = 0;

  int started = 0;
  auto make_child = [&] {
    return ex::then(ex::just(7), [&](int value) noexcept {
      ++started;
      return value;
    });
  };
  auto starts =
      ex::connect(ex::starts_on(on_target, make_child()), observe{&result});
  ex::start(starts);

  check(started == 0 && result == 0);

  check(target.run_one());

  check(started == 1 && result == 7);
  result = 0;
  auto transfer =
      ex::connect(make_child() | ex::continues_on(on_target), observe{&result});
  ex::start(transfer);

  check(started == 2 && result == 0);

  check(target.run_one());

  check(result == 7);
  result = 0;
  auto stopped = ex::connect(ex::schedule_from(on_target, ex::just_stopped()),
                             observe{&result});
  ex::start(stopped);

  check(result == 0 && target.run_one() && result == -200);
  result = 0;
  auto scoped =
      ex::connect(ex::on(on_target, make_child()),
                  with_scheduler<decltype(on_origin)>{{&result}, on_origin});
  ex::start(scoped);

  check(started == 2 && result == 0);

  check(target.run_one());

  check(started == 3 && result == 0);

  check(origin.run_one());

  check(result == 7);
  result = 0;

  target.finish();

  auto rejected = ex::connect(ex::continues_on(ex::just_error(29), on_target),
                              observe{&result});
  ex::start(rejected);

  check(result == -200 && !target.run_one());
}

struct borrowed_result {
  void *owner = nullptr;
  void (*destroy)(void *) noexcept = nullptr;
  int observed = 0;
  bool child_destroyed = false;
  void *pending = nullptr;
  void (*resume)(void *) noexcept = nullptr;
};

struct destroying_receiver {
  using receiver_concept = ex::receiver_t;
  borrowed_result *result;

  void set_value(const int &value, const int &child_value) && noexcept {
    auto *out = result;
    out->destroy(out->owner);
    check(!out->child_destroyed);
    out->observed = value + child_value;
  }
};

struct borrowed_child {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(const int &, const int &)>;

  int *retained_value;
  borrowed_result *result;
  bool deferred;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;

    int *retained_value;
    borrowed_result *result;
    bool deferred;
    R receiver;
    const int child_value = 5;

    operation(int *retained_value, borrowed_result *result, bool deferred,
              R receiver) noexcept
        : retained_value(retained_value), result(result), deferred(deferred),
          receiver(std::move(receiver)) {}
    operation(operation &&) = delete;
    ~operation() { result->child_destroyed = true; }

    static void complete(void *pointer) noexcept {
      auto &self = *static_cast<operation *>(pointer);
      ex::set_value(std::move(self.receiver),
                    std::as_const(*self.retained_value), self.child_value);
    }

    void start() & noexcept {
      if (deferred) {
        result->pending = this;
        result->resume = &complete;
      } else {
        complete(this);
        // The parent must retain the inline child until start returns.
        check(!result->child_destroyed);
      }
    }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const noexcept {
    return operation<R>(retained_value, result, deferred, std::move(receiver));
  }
};

void dependent_lifetime(bool deferred) {
  borrowed_result out;
  auto sender = ex::let_value(ex::just(12), [&](int &value) noexcept {
    return borrowed_child{&value, &out, deferred};
  });

  using S = decltype(sender);

  using R = destroying_receiver;

  using Op = ex::connect_result_t<S, R>;

  static_assert(std::same_as<ex::completion_signatures_of_t<S>,
                             borrowed_child::completion_signatures>);

  static_assert(!std::move_constructible<Op>);

  struct direct_connection {
    S &sender;
    borrowed_result &out;
    operator Op() && { return ex::connect(std::move(sender), R{&out}); }
  };

  std::optional<Op> operation;
  out.owner = &operation;
  out.destroy = [](void *pointer) noexcept {
    static_cast<std::optional<Op> *>(pointer)->reset();
  };

  ex::start(operation.emplace(direct_connection{sender, out}));
  if (deferred) {
    check(operation.has_value() && out.resume && out.observed == 0);
    out.resume(out.pending);
  }

  check(!operation.has_value() && out.observed == 17 && out.child_destroyed);
}

struct error_scheduler {
  using scheduler_concept = ex::scheduler_t;

  struct attributes {
    error_scheduler
    query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept {
      return {};
    }
  };

  struct work {
    using sender_concept = ex::sender_t;
    using completion_signatures =
        ex::completion_signatures<ex::set_value_t(), ex::set_error_t(int)>;

    attributes get_env() const noexcept { return {}; }

    template <class R> struct operation {
      using operation_state_concept = ex::operation_state_t;
      R receiver;
      void start() & noexcept { ex::set_error(std::move(receiver), 41); }
    };

    template <ex::receiver_of<completion_signatures> R>
    auto connect(R receiver) const noexcept {
      return operation<R>{std::move(receiver)};
    }
  };

  work schedule() const noexcept { return {}; }
  bool operator==(const error_scheduler &) const noexcept = default;
};

struct throwing_connect {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t(int)>;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    void start() & noexcept { std::abort(); }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R) const -> operation<R> {
    throw std::exception{};
  }
};

struct throws_on_copy {
  throws_on_copy() = default;
  throws_on_copy(throws_on_copy &&) = default;
  throws_on_copy(const throws_on_copy &) { throw std::exception{}; }
};

struct capture_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(const throws_on_copy &) && noexcept { *result = 1; }
  void set_error(const std::exception_ptr &) && noexcept { *result = -100; }
  void set_stopped() && noexcept { *result = -200; }
};

void transition_failures_and_exceptions() {
  int result = 0;
  run(ex::schedule_from(error_scheduler{}, ex::just_error(7)),
      observe{&result});
  check(result == -41);
  run(ex::continues_on(ex::just_stopped(), error_scheduler{}),
      observe{&result});
  check(result == -41);
  run(ex::starts_on(error_scheduler{}, ex::just(2)), observe{&result});
  check(result == -41);

  auto child =
      ex::let_value(ex::just(), []() noexcept { return throwing_connect{}; });

  using signatures = ex::completion_signatures_of_t<decltype(child)>;

  static_assert(
      std::same_as<signatures, ex::completion_signatures<
                                   ex::set_value_t(int),
                                   ex::set_error_t(std::exception_ptr)>>);

  run(std::move(child), observe{&result});
  check(result == -100);
  run(ex::let_value(ex::just(),
                    []() -> decltype(ex::just(1)) { throw std::exception{}; }),
      observe{&result});
  check(result == -100);

  ex::manual_execution_context target;
  auto scheduler = target.get_scheduler();

  result = 0;
  auto starts = ex::connect(ex::starts_on(scheduler, throwing_connect{}),
                            observe{&result});
  ex::start(starts);

  check(result == 0);

  check(target.run_one());

  check(result == -100);

  throws_on_copy input;
  auto predecessor = ex::then(
      ex::just(), [&]() noexcept -> throws_on_copy & { return input; });
  run(ex::let_value(predecessor,
                    [](throws_on_copy &) noexcept { return ex::just(2); }),
      observe{&result});
  check(result == -100);

  auto transfer = ex::schedule_from(scheduler, std::move(predecessor));

  result = 0;
  run(std::move(transfer), capture_receiver{&result});
  check(result == -100 && !target.run_one());
}

struct read_scheduler {
  template <class Env>
  auto operator()(const Env &env) const noexcept
      -> decltype(ex::get_scheduler(env)) {
    return ex::get_scheduler(env);
  }
};

void scoped_closure_context() {
  ex::manual_execution_context target;

  ex::manual_execution_context origin;

  ex::manual_execution_context fallback;

  auto on_target = target.get_scheduler();

  auto on_origin = origin.get_scheduler();

  auto on_fallback = fallback.get_scheduler();

  int result = 0;

  auto prior_work = ex::let_value(ex::schedule(on_origin), [&]() noexcept {
    return ex::then(ex::read_env(read_scheduler{}),
                    [&](auto scheduler) noexcept {
                      check(scheduler == on_origin);
                      return 23;
                    });
  });
  auto in_context = ex::let_value([&](int &value) noexcept {
    return ex::then(ex::read_env(read_scheduler{}),
                    [&, value](auto scheduler) noexcept {
                      check(scheduler == on_target);
                      return value + 1;
                    });
  });
  auto composed = std::move(prior_work) | ex::on(on_target, in_context);
  auto operation = ex::connect(
      std::move(composed),
      with_scheduler<decltype(on_fallback)>{{&result}, on_fallback});
  ex::start(operation);

  check(result == 0 && !target.run_one() && !fallback.run_one());

  check(origin.run_one());
  check(result == 0 && !origin.run_one());

  check(target.run_one());

  check(result == 0 && !fallback.run_one());

  check(origin.run_one());

  check(result == 24);
  result = 0;

  auto scoped = ex::on(on_target, ex::then(ex::read_env(read_scheduler{}),
                                           [&](auto scheduler) noexcept {
                                             check(scheduler == on_target);
                                             return 17;
                                           }));
  auto in_target =
      ex::connect(std::move(scoped),
                  with_scheduler<decltype(on_origin)>{{&result}, on_origin});
  ex::start(in_target);

  check(result == 0 && target.run_one() && result == 0);
  check(origin.run_one() && result == 17);
  result = 0;

  auto from_fallback = ex::on(ex::read_env(read_scheduler{}), on_target,
                              ex::then([&](auto scheduler) noexcept {
                                check(scheduler == on_fallback);
                                return 84;
                              }));
  auto restores_fallback = ex::connect(
      std::move(from_fallback),
      with_scheduler<decltype(on_fallback)>{{&result}, on_fallback});
  ex::start(restores_fallback);

  check(target.run_one() && result == 0 && !origin.run_one());
  check(fallback.run_one() && result == 84);
}

struct target_domain {
  int value = 52;

  template <class S>
    requires std::same_as<ex::tag_of_t<S>, ex::starts_on_t> ||
             std::same_as<ex::tag_of_t<S>, ex::schedule_from_t> ||
             std::same_as<ex::tag_of_t<S>, ex::on_t>
  auto transform_sender(S &&) const noexcept {
    return ex::just(value);
  }

  template <class S, class Env>
    requires std::same_as<ex::tag_of_t<S>, ex::continues_on_t>
  auto transform_sender(S &&, const Env &) const noexcept {
    return ex::just(73);
  }
};

struct domain_scheduler {
  using scheduler_concept = ex::scheduler_t;
  int value;

  struct attributes {
    int value;

    domain_scheduler
    query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept {
      return {value};
    }

    target_domain query(ex::get_domain_t) const noexcept { return {value}; }
  };

  struct work {
    using sender_concept = ex::sender_t;
    using completion_signatures = ex::completion_signatures<ex::set_value_t()>;
    int value;

    attributes get_env() const noexcept { return {value}; }

    template <ex::receiver_of<completion_signatures> R>
    auto connect(R receiver) const noexcept {
      return ex::connect(ex::just(), std::move(receiver));
    }
  };

  work schedule() const noexcept { return {value}; }
  target_domain query(ex::get_domain_t) const noexcept { return {value}; }
  bool operator==(const domain_scheduler &) const noexcept = default;
};

void domain_customizations() {
  const domain_scheduler target{62};

  int result = 0;
  run(ex::starts_on(target, ex::just(1)), observe{&result});
  check(result == 62);
  run(ex::schedule_from(target, ex::just(1)), observe{&result});
  check(result == 62);
  run(ex::on(target, ex::just(1)), observe{&result});
  check(result == 62);
  run(ex::continues_on(ex::just(1), target), observe{&result});
  check(result == 73);
}

#endif

} // namespace

int main() {
#if !defined(TEST_WITHOUT_EXCEPTIONS)
  selected_and_forwarded_channels();

  staged_transitions();

  dependent_lifetime(false);

  dependent_lifetime(true);

  transition_failures_and_exceptions();

  scoped_closure_context();

  domain_customizations();
#endif
}

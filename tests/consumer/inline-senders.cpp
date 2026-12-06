#include <sched-flow/execution.hpp>

#include <cstdlib>
#include <memory>
#include <new>

#if defined(TEST_WITHOUT_EXCEPTIONS) &&                                        \
    (defined(__cpp_exceptions) || defined(_CPPUNWIND))
#error "This installed inline-sender consumer must compile without exceptions"
#endif

namespace {

namespace ex = sched_flow::execution;

struct failure {
  int code;
};

struct result {
  int value = 0;
  int *reference = nullptr;
  bool stopped = false;
  bool exception = false;
};

struct observe {
  using receiver_concept = ex::receiver_t;
  result *out;

  void set_value() && noexcept { out->value = 1; }
  void set_value(int &&value) && noexcept { out->value = value; }
  void set_value(int &value) && noexcept { out->reference = &value; }
  void set_value(int value, int addend) && noexcept {
    out->value = value + addend;
  }
  void set_error(failure error) && noexcept { out->value = -error.code; }
  void set_error(const std::exception_ptr &error) && noexcept {
    out->exception = static_cast<bool>(error);
  }
  void set_stopped() && noexcept { out->stopped = true; }
};

struct read_key {
  template <class Env>
  auto operator()(Env &&env) & noexcept(noexcept(env.query(*this)))
      -> decltype(env.query(*this)) {
    return env.query(*this);
  }

  static constexpr bool query(sched_flow::forwarding_query_t) noexcept {
    return true;
  }
};

struct environment {
  int *input;
  int &query(const read_key &) const noexcept { return *input; }
};

struct with_environment : observe {
  int *input;
  environment get_env() const noexcept { return {input}; }
};

struct immovable_environment {
  mutable int value = 31;

  immovable_environment() = default;
  immovable_environment(immovable_environment &&) = delete;

  int &query(const read_key &) const noexcept { return value; }
};

struct borrowed_environment_receiver : observe {
  immovable_environment *env;
  immovable_environment &&get_env() const noexcept { return std::move(*env); }
};

struct prvalue_environment_receiver {
  using receiver_concept = ex::receiver_t;
  result *out;
  immovable_environment get_env() const noexcept { return {}; }
  void set_value(int value) && noexcept { out->value = value; }
};

struct read_by_value {
  int operator()(immovable_environment env) const noexcept { return env.value; }
};

struct read_by_reference {
  int &operator()(immovable_environment &&env) const noexcept {
    return env.value;
  }
};

struct move_observed_environment {
  int *identity;
  unsigned *moves;

  move_observed_environment(int &value, unsigned &moves) noexcept
      : identity(&value), moves(&moves) {}

  move_observed_environment(move_observed_environment &&other) noexcept(false)
      : identity(other.identity), moves(other.moves) {
    ++*moves;
  }

  int &query(const read_key &) const noexcept { return *identity; }
};

struct move_observed_receiver : observe {
  move_observed_environment *env;
  move_observed_environment &&get_env() const noexcept {
    return std::move(*env);
  }
};

struct twice {
  int operator()(int value) && noexcept { return value * 2; }
};

struct potentially_throwing {
  int operator()(int) &&;
};

struct throwing_capture {
  throwing_capture() = default;
  throwing_capture(throwing_capture &&) noexcept(false) {}
};

struct throwing_query {
  int operator()(environment) &;
};

struct no_call {
  void operator()() && noexcept;
};

template <class S, class R>
concept connectable =
    requires { ex::connect(std::declval<S>(), std::declval<R>()); };

template <class S, class Env>
concept has_typed_signatures =
    requires { typename ex::completion_signatures_of_t<S, Env>; };

template <class S>
concept has_prvalue_cpo_signatures = requires {
  ex::get_completion_signatures(std::declval<S>(), immovable_environment{});
};

using value_query_sender = decltype(ex::read_env(read_by_value{}));
using reference_query_sender = decltype(ex::read_env(read_by_reference{}));
using prvalue_env = ex::env_of_t<prvalue_environment_receiver>;
using borrowed_env = ex::env_of_t<borrowed_environment_receiver>;
using value_signatures = ex::completion_signatures<ex::set_value_t(int)>;
using reference_signatures = ex::completion_signatures<ex::set_value_t(int &)>;

static_assert(std::same_as<prvalue_env, immovable_environment>);
static_assert(std::same_as<borrowed_env, immovable_environment &&>);
static_assert(ex::sender_in<value_query_sender, prvalue_env>);
static_assert(!ex::sender_in<value_query_sender, borrowed_env>);
static_assert(ex::sender_in<reference_query_sender, prvalue_env>);
static_assert(ex::sender_in<reference_query_sender, borrowed_env>);
static_assert(
    !ex::sender_in<reference_query_sender, const immovable_environment &&>);
static_assert(std::same_as<
              ex::completion_signatures_of_t<value_query_sender, prvalue_env>,
              value_signatures>);
static_assert(!has_typed_signatures<value_query_sender, borrowed_env>);
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<reference_query_sender, prvalue_env>,
        reference_signatures>);
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<reference_query_sender, borrowed_env>,
        reference_signatures>);

static_assert(!has_prvalue_cpo_signatures<value_query_sender>);
static_assert(!std::invocable<ex::get_completion_signatures_t,
                              value_query_sender, borrowed_env>);
static_assert(std::same_as<decltype(ex::get_completion_signatures(
                               ex::read_env(read_by_reference{}),
                               immovable_environment{})),
                           reference_signatures>);
static_assert(std::same_as<decltype(ex::get_completion_signatures(
                               std::declval<reference_query_sender>(),
                               std::declval<borrowed_env>())),
                           reference_signatures>);

static_assert(!connectable<value_query_sender, borrowed_environment_receiver>);
static_assert(ex::sender_to<value_query_sender, prvalue_environment_receiver>);
static_assert(
    ex::sender_to<reference_query_sender, prvalue_environment_receiver>);
static_assert(
    ex::sender_to<reference_query_sender, borrowed_environment_receiver>);

struct opaque_signature_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = value_signatures;

  auto get_completion_signatures(immovable_environment)
      && -> ex::completion_signatures<ex::set_error_t(failure)>;
};

// Opaque senders still use forwarded member discovery and the nested fallback.
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<opaque_signature_sender, prvalue_env>,
        value_signatures>);
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<opaque_signature_sender, borrowed_env>,
        value_signatures>);
static_assert(
    std::same_as<decltype(ex::get_completion_signatures(
                     opaque_signature_sender{}, immovable_environment{})),
                 value_signatures>);

struct throwing_receiver : observe {
  throwing_receiver(throwing_receiver &&other) noexcept(false)
      : observe(other) {}
};

struct late_domain {
  template <class S, class Env>
    requires std::same_as<ex::tag_of_t<S>, ex::just_t>
  auto transform_sender(S &&, const Env &) const noexcept(false) {
    return ex::just_error(failure{23});
  }
};

struct late_environment {
  late_domain query(ex::get_domain_t) const noexcept { return {}; }
};

struct late_receiver : observe {
  late_environment get_env() const noexcept { return {}; }
};

struct early_domain {
  template <class S>
    requires std::same_as<ex::tag_of_t<S>, ex::then_t>
  auto transform_sender(S &&source) const noexcept {
    return ex::decompose_sender(
        std::forward<S>(source), [](auto, auto &&callable, auto &&) noexcept {
          return ex::just(20) |
                 ex::then(std::forward<decltype(callable)>(callable));
        });
  }
};

struct early_environment {
  early_domain query(ex::get_domain_t) const noexcept { return {}; }
};

struct early_source {
  using sender_concept = ex::sender_t;
  early_environment get_env() const noexcept { return {}; }
};

using invalid_adaptor = decltype(ex::then(ex::just(1), no_call{}));
static_assert(!ex::sender_in<invalid_adaptor>);
static_assert(!connectable<invalid_adaptor, observe>);
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<decltype(ex::just(0)), late_environment>,
        ex::completion_signatures<ex::set_error_t(failure)>>);
using reader_with_throw = decltype(ex::read_env(throwing_query{}));
using plain_value = decltype(ex::just(0));
using plain_adaptor = decltype(ex::then(ex::just(0), twice{}));
#ifdef TEST_WITHOUT_EXCEPTIONS
static_assert(!std::invocable<ex::just_t, throwing_capture>);
static_assert(!ex::sender_in<reader_with_throw, environment>);
static_assert(!connectable<plain_value, throwing_receiver>);
static_assert(!connectable<plain_adaptor, throwing_receiver>);
static_assert(!connectable<plain_value, late_receiver>);
#else
static_assert(std::invocable<ex::just_t, throwing_capture>);
static_assert(ex::sender_in<reader_with_throw, environment>);
static_assert(connectable<plain_value, throwing_receiver>);
static_assert(connectable<plain_adaptor, throwing_receiver>);
static_assert(connectable<plain_value, late_receiver>);
#endif

static_assert(
    std::same_as<ex::completion_signatures_of_t<decltype(ex::just(1, 2))>,
                 ex::completion_signatures<ex::set_value_t(int, int)>>);
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<decltype(ex::just_error(failure{1}))>,
        ex::completion_signatures<ex::set_error_t(failure)>>);
static_assert(
    std::same_as<ex::completion_signatures_of_t<decltype(ex::just_stopped())>,
                 ex::completion_signatures<ex::set_stopped_t()>>);
static_assert(!ex::sender_in<decltype(ex::read_env(read_key{}))>);
static_assert(std::same_as<ex::completion_signatures_of_t<
                               decltype(ex::read_env(read_key{})), environment>,
                           ex::completion_signatures<ex::set_value_t(int &)>>);
using potentially_throwing_sender =
    decltype(ex::then(ex::just(1), potentially_throwing{}));
#ifdef TEST_WITHOUT_EXCEPTIONS
static_assert(!ex::sender_in<potentially_throwing_sender>);
#else
static_assert(std::same_as<
              ex::completion_signatures_of_t<potentially_throwing_sender>,
              ex::completion_signatures<ex::set_value_t(int),
                                        ex::set_error_t(std::exception_ptr)>>);
#endif

void require(bool condition) {
  if (!condition) {
    std::abort();
  }
}

template <class S, class R> void run(S &&sender, R receiver) {
  auto operation = ex::connect(std::forward<S>(sender), std::move(receiver));

  static_assert(!std::is_move_constructible_v<decltype(operation)>);

  ex::start(operation);
}

void inline_completion() {
  result out;

  const auto source = ex::just(19, 23);
  auto operation = ex::connect(source, observe{&out});

  require(out.value == 0);

  ex::start(operation);

  require(out.value == 42);

  run(ex::just_error(failure{17}), observe{&out});

  require(out.value == -17);

  run(ex::just_stopped(), observe{&out});

  require(out.stopped);
}

void mapped_completions() {
  result out;

  const auto pipeline =
      ex::upon_error([](failure error) noexcept { return error.code; }) |
      ex::then(twice{});
  run(ex::just_error(failure{21}) | pipeline, observe{&out});

  require(out.value == 42);

  run(ex::upon_stopped(ex::just_stopped(), []() noexcept { return 13; }),
      observe{&out});

  require(out.value == 13);

  auto skipped = []() noexcept { std::abort(); };
  run(ex::then(ex::just_error(failure{5}), skipped), observe{&out});

  require(out.value == -5);

  run(ex::just(8) | ex::upon_stopped(skipped), observe{&out});

  require(out.value == 8);

  auto nested = ex::then(ex::just(), []() noexcept { return ex::just(31); });
  run(std::move(nested) | ex::then([](auto value) noexcept {
        static_assert(ex::sender<decltype(value)>);
        return 2;
      }),
      observe{&out});

  require(out.value == 2);

  auto move_only = ex::then(
      [value = std::make_unique<int>(11)]() noexcept { return *value; });
  run(ex::just() | std::move(move_only), observe{&out});

  require(out.value == 11);

  run(ex::then(early_source{}, twice{}), observe{&out});

  require(out.value == 40);

#ifndef TEST_WITHOUT_EXCEPTIONS
  run(ex::just(0), late_receiver{{&out}});

  require(out.value == -23);

  run(ex::then(ex::just(), []() -> int { throw std::exception{}; }),
      observe{&out});

  require(out.exception);
  out.exception = false;

  run(ex::read_env([](environment) -> int { throw std::exception{}; }),
      with_environment{{&out}, nullptr});

  require(out.exception);
#endif
}

void environment_completion() {
  result out;

  int input = 9;
  run(ex::read_env(read_key{}), with_environment{{&out}, &input});
  require(out.reference == &input);
  run(ex::read_env(read_key{}) | ex::then([](int &value) noexcept -> int & {
        ++value;
        return value;
      }),
      with_environment{{&out}, &input});
  require(out.reference == &input && input == 10);
}

void environment_categories() {
  result out;

  immovable_environment env;
  auto borrowed = borrowed_environment_receiver{{&out}, &env};
  run(ex::read_env(read_by_reference{}), borrowed);

  require(out.reference == &env.value);

  run(ex::read_env(read_by_value{}), prvalue_environment_receiver{&out});

  require(out.value == 31);
  out.value = 0;

  run(ex::read_env(read_by_reference{}), prvalue_environment_receiver{&out});

  require(out.value == 31);

  run(ex::read_env(read_key{}) | ex::then([](int &value) noexcept -> int & {
        ++value;
        return value;
      }),
      borrowed);

  require(out.reference == &env.value && env.value == 32);

  unsigned moves = 0;
  move_observed_environment observed{out.value, moves};
  auto receiver = move_observed_receiver{{&out}, &observed};

  auto skipped = []() noexcept { std::abort(); };

  using error_passthrough =
      decltype(ex::read_env(read_key{}) | ex::upon_error(skipped));

  using stopped_passthrough =
      decltype(ex::read_env(read_key{}) | ex::upon_stopped(skipped));

  static_assert(ex::sender_to<error_passthrough, move_observed_receiver>);

  static_assert(ex::sender_to<stopped_passthrough, move_observed_receiver>);

  run(ex::read_env(read_key{}) | ex::upon_error(skipped), receiver);

  require(out.reference == &out.value && moves == 0);

  run(ex::read_env(read_key{}) | ex::upon_stopped(skipped), receiver);

  require(out.reference == &out.value && moves == 0);
}

struct self_destroying_receiver {
  using receiver_concept = ex::receiver_t;

  void *state;
  void (*destroy)(void *) noexcept;
  int *output;

  void set_value(int value) && noexcept {
    auto *result = output;
    destroy(state);

    *result = value;
  }
};

template <class S> void test_inline_destruction(S &&source, int expected) {
  using Operation = ex::connect_result_t<S, self_destroying_receiver>;

  alignas(Operation) std::byte storage[sizeof(Operation)];

  int value = 0;
  auto *operation = ::new (static_cast<void *>(storage)) Operation(ex::connect(
      std::forward<S>(source),
      self_destroying_receiver{storage,
                               [](void *state) noexcept {
                                 std::destroy_at(
                                     static_cast<Operation *>(state));
                               },
                               &value}));
  ex::start(*operation);
  require(value == expected);
}

} // namespace

int main() {
  inline_completion();

  mapped_completions();

  environment_completion();

  environment_categories();

  test_inline_destruction(ex::just(7), 7);

  test_inline_destruction(
      ex::read_env([](ex::empty_env) noexcept { return 9; }), 9);

  test_inline_destruction(ex::then(ex::just(7), twice{}), 14);
}

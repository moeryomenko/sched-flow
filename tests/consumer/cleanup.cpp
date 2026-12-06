#include <sched-flow/ext/cleanup.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/static-connect.hpp>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <utility>

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

struct sink {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(int value = 1) && noexcept { *result = value; }
  void set_error(int value) && noexcept { *result = -value; }
  void set_error(const std::exception_ptr &) && noexcept { *result = -100; }
  void set_stopped() && noexcept { *result = -200; }
};

struct property {
  static constexpr bool query(const sched_flow::forwarding_query_t &) noexcept {
    return true;
  }
  int operator()(const auto &env) const noexcept { return env.query(*this); }
};

struct base_env {
  sched_flow::inplace_stop_token stop;
  int query(property) const noexcept { return 7; }
  sched_flow::inplace_stop_token
  query(sched_flow::get_stop_token_t) const noexcept {
    return stop;
  }
};

struct override_env {
  int query(property) const noexcept { return 8; }
};

struct borrowed_query {};

struct borrowed_override {
  int value = 99;

  borrowed_override() = default;
  borrowed_override(borrowed_override &&other) noexcept
      : value(std::exchange(other.value, -1)) {}
  ~borrowed_override() { value = -2; }

  const int &query(borrowed_query) const noexcept { return value; }
};

struct caches_query {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t(int)>;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R output;
    const int &borrowed;

    void start() & noexcept { ex::set_value(std::move(output), int{borrowed}); }
  };

  template <class R>
    requires requires(const R &receiver) {
      ex::get_env(receiver).query(borrowed_query{});
    }
  auto connect(R receiver) const noexcept {
    const int &borrow = ex::get_env(receiver).query(borrowed_query{});
    return operation<R>{std::move(receiver), borrow};
  }
};

struct token_sink : sink {
  sched_flow::inplace_stop_token token;
  base_env get_env() const noexcept { return {token}; }
};

template <class S, class R, class Check>
void run(S work, R receiver, Check while_live) {
#ifdef TEST_WITHOUT_EXCEPTIONS
  constexpr auto layout = *ex::static_connection_requirements<S, R>();
  alignas(layout.alignment) std::array<std::byte, layout.bytes> backing{};
  ex::static_operation_storage storage{backing};
  erased_test::fail_ordinary_allocation = true;
  auto short_backing =
      ex::static_operation_storage{std::span(backing).first(layout.bytes - 1)};
  auto rejected = ex::try_prepare_static_connection(
      short_backing, std::move(work), std::move(receiver));
  check(!rejected &&
        rejected.error() == ex::static_storage_error::short_backing);
  auto operation = ex::try_prepare_static_connection(storage, std::move(work),
                                                     std::move(receiver));
  check(operation.has_value());
  ex::start(*operation);
  while_live();
  operation->reset();
  check(storage.idle());
  erased_test::fail_ordinary_allocation = false;
#else
  auto operation = ex::connect(std::move(work), std::move(receiver));
  ex::start(operation);
  while_live();
#endif
}

struct read_mask {
  int operator()(const auto &env) const noexcept {
    check(!sched_flow::get_stop_token(env).stop_requested());

    static_assert(!requires { ex::get_scheduler(env); });

    return property{}(env);
  }
};

void environment_overrides() {
  sched_flow::inplace_stop_source source;
  source.request_stop();

  int result = 0;
  const token_sink output{{&result}, source.get_token()};
  run(ext::unstoppable(ex::read_env(read_mask{})), output,
      [&] { check(result == 7); });
  run(ext::write_env(ext::unstoppable(ex::read_env(read_mask{})),
                     override_env{}),
      output, [&] { check(result == 8); });
  run(ext::write_env(caches_query{}, borrowed_override{}), output,
      [&] { check(result == 99); });
}

template <class Finally> void finally_outcomes(Finally cleanup_after) {
  int result = 0;

  int cleaned = 0;
  const auto cleanup = [&] {
    return ex::then(ex::just(), [&]() noexcept { ++cleaned; });
  };
  run(cleanup_after(ex::just(6), cleanup()), sink{&result},
      [&] { check(cleaned == 1 && result == 6); });
  run(cleanup_after(ex::just_error(7), cleanup()), sink{&result},
      [&] { check(cleaned == 2 && result == -7); });
  run(cleanup_after(ex::just_stopped(), cleanup()), sink{&result},
      [&] { check(cleaned == 3 && result == -200); });
  run(cleanup_after(ex::just_stopped(), ex::just_error(8)), sink{&result},
      [&] { check(result == -8); });
  run(cleanup_after(ex::just_error(9), ex::just_stopped()), sink{&result},
      [&] { check(result == -200); });

  ex::manual_execution_context context;
  const auto asynchronous_cleanup = ex::then(
      ex::schedule(context.get_scheduler()), [&]() noexcept { ++cleaned; });
  result = 0;
  run(cleanup_after(ex::just(17), asynchronous_cleanup), sink{&result}, [&] {
    check(cleaned == 3 && result == 0);

    check(context.run_one());

    check(cleaned == 4 && result == 17);
  });
}

struct resource_trace {
  int phase = 0;
  int released = 0;
  int recovery_owner = 0;
};

struct handle {
  resource_trace *trace;
  int value = 42;

  explicit handle(resource_trace &log) noexcept : trace(&log) {}
  handle(handle &&other) noexcept
      : trace(std::exchange(other.trace, nullptr)) {}
  ~handle() { check(trace == nullptr); }
};

enum class use_outcome : std::uint8_t { value, error, stopped };

struct use_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(int &), ex::set_error_t(int),
                                ex::set_stopped_t()>;

  handle *borrow;
  use_outcome outcome;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R output;
    handle *borrow;
    use_outcome outcome;

    operation(R receiver, handle *resource, use_outcome result) noexcept
        : output(std::move(receiver)), borrow(resource), outcome(result) {}
    operation(operation &&) = delete;

    ~operation() {
      check(borrow->trace->phase == 3);
      borrow->trace->phase = 4;
    }

    void start() & noexcept {
      check(borrow->trace->phase == 2);

      borrow->trace->phase = 3;
      switch (outcome) {
      case use_outcome::value:
        return ex::set_value(std::move(output), borrow->value);
      case use_outcome::error:
        return ex::set_error(std::move(output), 9);
      case use_outcome::stopped:
        return ex::set_stopped(std::move(output));
      }
    }
  };

  template <class R> auto connect(R receiver) const noexcept {
    return operation<R>(std::move(receiver), borrow, outcome);
  }
};

struct release_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(), ex::set_error_t(int)>;

  handle *resource;
  bool fail;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R output;
    handle *resource;
    bool fail;

    operation(R receiver, handle *input, bool failure) noexcept
        : output(std::move(receiver)), resource(input), fail(failure) {}
    operation(operation &&) = delete;

    void start() & noexcept {
      static_assert(std::same_as<decltype(sched_flow::get_stop_token(
                                     ex::get_env(output))),
                                 sched_flow::never_stop_token>);

      auto &log = *std::exchange(resource->trace, nullptr);
      check(log.phase == 4);
      const auto native_id = std::exchange(resource->value, -1);
      if (fail) {
        log.recovery_owner = native_id;
        return ex::set_error(std::move(output), 11);
      }

      ++log.released;
      ex::set_value(std::move(output));
    }
  };

  template <class R> auto connect(R receiver) const noexcept {
    check(resource->trace->phase == 0);
    resource->trace->phase = 1;

    return operation<R>(std::move(receiver), resource, fail);
  }
};

auto release_factory(bool fail) noexcept {
  return [=](handle &resource) noexcept {
    return release_sender{&resource, fail};
  };
}

void resource_outcomes() {
  sched_flow::inplace_stop_source source;
  source.request_stop();

  for (const auto outcome :
       {use_outcome::value, use_outcome::error, use_outcome::stopped}) {
    for (const bool release_fails : {false, true}) {
      resource_trace log;

      int result = 0;

      const auto use = [=](handle &resource) noexcept {
        check(resource.trace->phase == 1);
        resource.trace->phase = 2;

        return use_sender{&resource, outcome};
      };
      auto work = ext::with_resource(ex::just(handle{log}), use,
                                     release_factory(release_fails));
      run(std::move(work), token_sink{{&result}, source.get_token()}, [&] {
        const int expected = outcome == use_outcome::value   ? 42
                             : outcome == use_outcome::error ? -9
                                                             : -200;
        check(result == (release_fails ? -11 : expected));
        check(log.released == !release_fails);
        check(log.recovery_owner == (release_fails ? 42 : 0));
      });
    }
  }
}

void asynchronous_use_retires_nested_state() {
  ex::manual_execution_context context;

  resource_trace log;

  int result = 0;

  const auto use = [&](handle &resource) noexcept {
    check(resource.trace->phase == 1);
    resource.trace->phase = 2;

    return ex::let_value(ex::schedule(context.get_scheduler()),
                         [&resource]() noexcept {
                           return use_sender{&resource, use_outcome::value};
                         });
  };
  auto work =
      ext::with_resource(ex::just(handle{log}), use, release_factory(false));
  run(std::move(work), sink{&result}, [&] {
    check(log.phase == 2 && log.released == 0 && result == 0);

    check(context.run_one());

    check(log.phase == 4 && log.released == 1 && result == 42);
  });
}

void asynchronous_fan_in_retires_use_children() {
  ex::manual_execution_context context;

  resource_trace log;

  int result = 0;

  const auto use = [&](handle &resource) noexcept {
    check(resource.trace->phase == 1);
    resource.trace->phase = 2;

    return ex::when_all(use_sender{&resource, use_outcome::value},
                        ex::schedule(context.get_scheduler()));
  };
  auto work =
      ext::with_resource(ex::just(handle{log}), use, release_factory(false));
  run(std::move(work), sink{&result}, [&] {
    check(log.phase == 3 && log.released == 0 && result == 0);

    check(context.run_one());

    check(log.phase == 4 && log.released == 1 && result == 42);
  });
}

struct lease_sink {
  using receiver_concept = ex::receiver_t;
  std::shared_ptr<int> *saved;

  void set_value(std::shared_ptr<int> lease) && noexcept {
    *saved = std::move(lease);
  }
  void set_error(int) && noexcept { std::abort(); }
};

void independent_lease_escapes_release() {
  resource_trace log;

  auto lease = std::make_shared<int>(42);

  std::shared_ptr<int> saved;

  auto work = ext::with_resource(
      ex::just(handle{log}),
      [lease = std::move(lease)](handle &resource) mutable noexcept {
        check(resource.trace->phase == 1);
        resource.trace->phase = 4;

        return ex::just(std::move(lease));
      },
      release_factory(false));
  run(std::move(work), lease_sink{&saved}, [&] { check(log.released == 1); });
  check(saved && *saved == 42 && saved.use_count() == 1);
}

struct acquire_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(handle), ex::set_error_t(int),
                                ex::set_stopped_t()>;
  bool stopped;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    bool stopped;
    R output;

    void start() & noexcept {
      if (stopped) {
        return ex::set_stopped(std::move(output));
      }

      ex::set_error(std::move(output), 13);
    }
  };

  template <class R> auto connect(R receiver) const noexcept {
    return operation<R>{stopped, std::move(receiver)};
  }
};

void acquisition_failure_skips_use_and_release() {
  int result = 0;

  const auto must_not_run = [](handle &) noexcept {
    std::abort();
    return ex::just();
  };
  for (const bool stopped : {true, false}) {
    run(ext::with_resource(acquire_sender{stopped}, must_not_run, must_not_run),
        sink{&result}, [&] { check(result == (stopped ? -200 : -13)); });
  }
}

template <class Finally>
concept accepts_nonempty_cleanup = requires(Finally cleanup_after) {
  cleanup_after(ex::just(), ex::just(42));
};

static_assert(!accepts_nonempty_cleanup<ext::finally_t>);
static_assert(!accepts_nonempty_cleanup<ext::finally_always_t>);

struct empty_use {
  auto operator()(handle &) const noexcept { return ex::just(); }
};

struct stoppable_release {
  auto operator()(handle &) const noexcept { return ex::just_stopped(); }
};

struct nonempty_release {
  auto operator()(handle &) const noexcept { return ex::just(42); }
};

struct potentially_throwing_release {
  auto operator()(handle &) const -> decltype(ex::just());
};

template <class Release>
using resource_expression = decltype(ext::with_resource(
    std::declval<decltype(ex::just(std::declval<handle>()))>(), empty_use{},
    std::declval<Release>()));

template <class S, class R>
concept statically_preparable =
    requires { ex::static_connection_requirements<S, R>(); };

static_assert(!ex::sender_in<resource_expression<stoppable_release>>);
static_assert(!ex::sender_in<resource_expression<nonempty_release>>);
static_assert(
    !ex::sender_in<resource_expression<potentially_throwing_release>>);
static_assert(
    !statically_preparable<resource_expression<stoppable_release>, sink>);
static_assert(
    !statically_preparable<resource_expression<nonempty_release>, sink>);
static_assert(!statically_preparable<
              resource_expression<potentially_throwing_release>, sink>);

#ifndef TEST_WITHOUT_EXCEPTIONS
struct injected_failure : std::exception {};

struct capture_fault {
  capture_fault() = default;
  capture_fault(const capture_fault &) { throw injected_failure{}; }
};

struct fault_sink : sink {
  using sink::set_value;
  void set_value(capture_fault &&) && noexcept { std::abort(); }
};

struct read_throwing_borrow {
  capture_fault *value;
  capture_fault &operator()() const noexcept { return *value; }
};

using throwing_primary = decltype(ex::then(ex::just(), read_throwing_borrow{}));
static_assert(
    !statically_preparable<
        decltype(ext::finally(std::declval<throwing_primary>(), ex::just())),
        fault_sink>);
static_assert(
    !statically_preparable<decltype(ext::finally_always(
                               std::declval<throwing_primary>(), ex::just())),
                           fault_sink>);

void primary_capture_failure() {
  capture_fault value;
  const auto primary = [&] {
    return ex::then(ex::just(),
                    [&]() noexcept -> capture_fault & { return value; });
  };

  int cleaned = 0;

  int result = 0;

  const auto cleanup = [&] {
    return ex::then(ex::just(), [&]() noexcept { ++cleaned; });
  };
  run(ext::finally(primary(), cleanup()), fault_sink{{&result}},
      [&] { check(result == -100 && cleaned == 0); });
  run(ext::finally_always(primary(), cleanup()), fault_sink{{&result}},
      [&] { check(result == -100 && cleaned == 1); });
  run(ext::finally_always(primary(), ex::just_error(4)), fault_sink{{&result}},
      [&] { check(result == -4); });
  run(ext::finally_always(primary(), ex::just_stopped()), fault_sink{{&result}},
      [&] { check(result == -200); });
}

struct bad_connection {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t()>;
  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    void start() & noexcept { std::abort(); }
  };
  template <class R> auto connect(R) const -> operation<R> {
    throw injected_failure{};
  }
};

struct connection_can_throw {
  auto operator()(handle &) const noexcept { return bad_connection{}; }
};

static_assert(!ex::sender_in<resource_expression<connection_can_throw>>);
static_assert(
    !statically_preparable<resource_expression<connection_can_throw>, sink>);

template <class Use> void use_failure(Use use_factory) {
  for (const bool release_fails : {false, true}) {
    resource_trace log;

    int result = 0;
    auto work = ext::with_resource(
        ex::just(handle{log}),
        [&](handle &resource) noexcept(noexcept(use_factory(resource))) {
          check(log.phase == 1);
          log.phase = 4;

          return use_factory(resource);
        },
        release_factory(release_fails));
    run(std::move(work), fault_sink{{&result}}, [&] {
      check(result == (release_fails ? -11 : -100));
      check(log.released == !release_fails);
      check(log.recovery_owner == (release_fails ? 42 : 0));
    });
  }
}

void use_failures_release() {
  use_failure(
      [](handle &) -> decltype(ex::just()) { throw injected_failure{}; });

  use_failure(connection_can_throw{});

  capture_fault value;
  use_failure([&](handle &) noexcept {
    return ex::then(ex::just(),
                    [&]() noexcept -> capture_fault & { return value; });
  });
}
#endif

} // namespace

int main() {
  environment_overrides();

  finally_outcomes(ext::finally);

  finally_outcomes(ext::finally_always);

  resource_outcomes();

  asynchronous_use_retires_nested_state();

  asynchronous_fan_in_retires_use_children();

  independent_lease_escapes_release();

  acquisition_failure_skips_use_and_release();
#ifndef TEST_WITHOUT_EXCEPTIONS
  primary_capture_failure();

  use_failures_release();
#endif
}

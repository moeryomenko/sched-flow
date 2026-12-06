#include <sched-flow/execution.hpp>
#include <sched-flow/static-connect.hpp>

#include <array>
#include <barrier>
#include <cstdlib>
#include <exception>
#include <thread>

namespace ex = sched_flow::execution;

namespace erased_test {
extern bool fail_ordinary_allocation;
}

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

struct sum_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(int left, int right) && noexcept { *result = left + right; }
  void set_stopped() && noexcept { std::abort(); }
};

void checked_bulk() {
  erased_test::fail_ordinary_allocation = true;

  int result = 0;

  auto work = ex::when_all(
      ex::bulk(ex::just(2), -3, [](int, int &n) noexcept { ++n; }),
      ex::just(5) | ex::bulk(3, [](int i, int &n) noexcept { n += i; }));

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), sum_receiver>();

  alignas(needs.alignment) std::byte bytes[needs.bytes];

  ex::static_operation_storage storage{bytes};

  auto operation = ex::try_prepare_static_connection(storage, std::move(work),
                                                     sum_receiver{&result});
  if (!operation) {
    std::abort();
  }

  ex::start(*operation);

  check(result == 10);

  operation->reset();

  check(storage.idle());

  erased_test::fail_ordinary_allocation = false;
}

struct user_error {
  int code;
};

struct deferred_result {
  void *state = nullptr;
  void (*notify)(void *, int) noexcept = nullptr;
  sched_flow::inplace_stop_token token;
  int connections = 0;
  int starts = 0;

  void finish(int outcome) noexcept { notify(state, outcome); }
};

struct deferred_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<
      ex::set_value_t(int), ex::set_error_t(user_error), ex::set_stopped_t()>;

  deferred_result *result;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;
    deferred_result *result;

    void start() & noexcept {
      result->token = sched_flow::get_stop_token(ex::get_env(receiver));
      ++result->starts;
      result->state = this;
      result->notify = [](void *state, int outcome) noexcept {
        auto &target = static_cast<operation *>(state)->receiver;
        if (outcome < 0) {
          ex::set_stopped(std::move(target));
        } else if (outcome == 0) {
          ex::set_error(std::move(target), user_error{73});
        } else {
          ex::set_value(std::move(target), std::move(outcome));
        }
      };
    }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const noexcept {
    ++result->connections;
    return operation<R>{std::move(receiver), result};
  }
};

struct fan_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(int left, int right) && noexcept {
    *result = 10 * left + right;
  }
  void set_error(user_error error) && noexcept { *result = -error.code; }
  void set_stopped() && noexcept { *result = -1; }
};

void drain_and_precedence() {
  deferred_result left, right;

  int result = 0;

  auto work = ex::when_all(deferred_sender{&left}, deferred_sender{&right});

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), fan_receiver>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  auto operation =
      ex::try_prepare_static_connection(storage, work, fan_receiver{&result});
  check(operation.has_value());

  check(left.connections == 1 && right.connections == 1);

  ex::start(*operation);

  check(left.starts == 1 && right.starts == 1);
  right.finish(-1);

  check(left.token.stop_requested() && result == 0);
  left.finish(0);

  check(result == -73);

  operation->reset();

  auto next =
      ex::try_prepare_static_connection(storage, work, fan_receiver{&result});
  check(next.has_value());
  ex::start(*next);

  right.finish(4);

  check(result == -73);

  left.finish(2);

  check(result == 24);

  next->reset();

  auto concurrent =
      ex::try_prepare_static_connection(storage, work, fan_receiver{&result});
  check(concurrent.has_value());
  ex::start(*concurrent);

  std::thread a([&] { left.finish(6); });

  std::thread b([&] { right.finish(3); });

  a.join();

  b.join();

  check(result == 63);
}

struct error_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;
  void set_error(user_error error) && noexcept { *result = error.code; }
  void set_stopped() && noexcept { std::abort(); }
};

void inline_error_does_not_skip_start() {
  deferred_result source;

  int result = 0;

  auto work =
      ex::when_all(ex::just_error(user_error{19}), deferred_sender{&source});

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), error_receiver>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  auto operation =
      ex::try_prepare_static_connection(storage, work, error_receiver{&result});
  check(operation.has_value());
  ex::start(*operation);

  check(source.starts == 1 && source.token.stop_requested() && result == 0);
  source.finish(-1);

  check(result == 19);
}

struct shared_query {
  auto operator()(const auto &env) const noexcept {
    if constexpr (std::same_as<decltype(sched_flow::get_stop_token(env)),
                               sched_flow::inplace_stop_token>) {
      return 42;
    } else {
      return 'x';
    }
  }
};

struct shared_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;
  void set_value(const int &value) && noexcept { *result = value; }
  void set_stopped() && noexcept { *result = -1; }
  void set_error(const user_error &error) && noexcept { *result = -error.code; }
#ifndef TEST_WITHOUT_EXCEPTIONS
  void set_error(const std::exception_ptr &) && noexcept { std::abort(); }
#endif
};

template <class Shared>
void concurrent_subscribers(const Shared &shared, deferred_result &source) {
  int left = 0, right = 0, late = 0;
  auto first = ex::connect(shared, shared_receiver{&left});
  auto second = ex::connect(shared, shared_receiver{&right});
  std::barrier launch(2);
  std::thread a([&] {
    launch.arrive_and_wait();
    ex::start(first);
  });
  std::thread b([&] {
    launch.arrive_and_wait();
    ex::start(second);
  });
  a.join();

  b.join();

  check(source.starts == 1 && left == 0 && right == 0);
  source.finish(31);

  check(left == 31 && right == 31);
  auto third = ex::connect(shared, shared_receiver{&late});
  ex::start(third);
  check(source.starts == 1 && late == 31);
}

void shared_sources() {
  auto read = ex::read_env(shared_query{});

  static_assert(std::same_as<ex::completion_signatures_of_t<decltype(read)>,
                             ex::completion_signatures<ex::set_value_t(char)>>);

  constexpr auto read_needs = *ex::static_split_requirements<decltype(read)>();

  alignas(read_needs.alignment) std::array<std::byte, read_needs.bytes>
      read_bytes{};
  ex::static_operation_storage read_storage{read_bytes};
  {
    erased_test::fail_ordinary_allocation = true;

    auto shared = ex::try_prepare_static_split(read_storage, std::move(read));
    check(shared.has_value());

    static_assert(
        std::same_as<ex::completion_signatures_of_t<decltype(*shared)>,
                     ex::completion_signatures<ex::set_stopped_t(),
                                               ex::set_value_t(const int &)>>);

    int result = 0;
    auto operation = ex::connect(*shared, shared_receiver{&result});
    ex::start(operation);

    check(result == 42 && !read_storage.idle());
    const auto busy = ex::try_prepare_static_split(read_storage, read);
    check(!busy && busy.error() == ex::static_storage_error::busy);
  }

  check(read_storage.idle());

  erased_test::fail_ordinary_allocation = false;

  constexpr auto needs = *ex::static_split_requirements<deferred_sender>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage backing{bytes};

  deferred_result state;
  {
    ex::static_operation_storage short_backing{
        std::span{bytes}.first(needs.bytes - 1)};
    const auto short_result =
        ex::try_prepare_static_split(short_backing, deferred_sender{&state});
    check(!short_result &&
          short_result.error() == ex::static_storage_error::short_backing);

    check(state.connections == 0 && state.starts == 0);

    auto shared =
        ex::try_prepare_static_split(backing, deferred_sender{&state});
    check(shared.has_value() && state.connections == 1 && state.starts == 0);
    concurrent_subscribers(*shared, state);
  }

  check(backing.idle());

#ifndef TEST_WITHOUT_EXCEPTIONS
  auto hosted_read = ex::split(read);

  int result = 0;
  auto operation = ex::connect(hosted_read, shared_receiver{&result});
  ex::start(operation);

  check(result == 42);

  deferred_result hosted;
  concurrent_subscribers(ex::split(deferred_sender{&hosted}), hosted);
#endif
}

struct variant_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(int), ex::set_value_t(char)>;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;
    void start() & noexcept { ex::set_value(std::move(receiver), 'a'); }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const noexcept {
    return operation<R>{std::move(receiver)};
  }
};

struct stoppable_receiver : shared_receiver {
  struct env {
    sched_flow::inplace_stop_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };
  env environment;
  env get_env() const noexcept { return environment; }
};

void shared_stop() {
  constexpr auto needs = *ex::static_split_requirements<deferred_sender>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage cache{bytes};

  deferred_result source;

  int observed = 0, peer = 0;

  sched_flow::inplace_stop_source stop;
  {
    auto shared = ex::try_prepare_static_split(cache, deferred_sender{&source});
    check(shared.has_value());
    auto first = ex::connect(
        *shared, stoppable_receiver{{&observed}, {stop.get_token()}});
    auto second = ex::connect(*shared, shared_receiver{&peer});

    ex::start(first);
    ex::start(second);

    stop.request_stop();

    check(source.starts == 1 && source.token.stop_requested());

    check(observed == 0 && peer == 0);

    source.finish(-1);

    check(observed == -1 && peer == -1);
  }
  {
    auto shared = ex::try_prepare_static_split(cache, deferred_sender{&source});
    check(shared.has_value());
    auto first = ex::connect(
        *shared, stoppable_receiver{{&observed}, {stop.get_token()}});
    auto second = ex::connect(*shared, shared_receiver{&peer});
    observed = peer = 0;

    ex::start(first);
    ex::start(second);

    check(source.starts == 1 && observed == -1 && peer == -1);
  }
}

struct releasing_receiver {
  using receiver_concept = ex::receiver_t;
  ex::static_operation **owner;
  int *result;

  void set_value(const int &value) && noexcept {
    auto *output = result;
    (*owner)->reset();

    *output = value;
  }
  void set_stopped() && noexcept { std::abort(); }
};

void release_during_delivery() {
  int result = 0;

  ex::static_operation *owner = nullptr;

  auto work = ex::when_all(ex::just(54));

  constexpr auto layout =
      *ex::static_connection_requirements<decltype(work), releasing_receiver>();

  alignas(layout.alignment) std::array<std::byte, layout.bytes> bytes{};
  ex::static_operation_storage backing{bytes};
  {
    auto operation = ex::try_prepare_static_connection(
        backing, work, releasing_receiver{&owner, &result});
    check(operation.has_value());
    owner = &*operation;
    ex::start(*owner);

    check(result == 54 && backing.idle());
  }

  auto source = ex::just(65);

  constexpr auto cache_layout =
      *ex::static_split_requirements<decltype(source)>();

  alignas(cache_layout.alignment) std::array<std::byte, cache_layout.bytes>
      cache_bytes{};
  ex::static_operation_storage cache{cache_bytes};
  auto shared = ex::try_prepare_static_split(cache, std::move(source));
  check(shared.has_value());

  constexpr auto subscriber_layout =
      *ex::static_connection_requirements<decltype(*shared),
                                          releasing_receiver>();

  alignas(subscriber_layout.alignment)
      std::array<std::byte, subscriber_layout.bytes>
          subscriber_bytes{};
  ex::static_operation_storage subscriber{subscriber_bytes};
  auto operation = ex::try_prepare_static_connection(
      subscriber, *shared, releasing_receiver{&owner, &result});
  check(operation.has_value());

  shared = std::unexpected(ex::static_storage_error::busy);
  owner = &*operation;
  ex::start(*owner);

  check(result == 65 && subscriber.idle() && cache.idle());
}

#ifndef TEST_WITHOUT_EXCEPTIONS
struct test_exception : std::exception {
  explicit test_exception(int code) noexcept : code(code) {}
  int code;
};

struct capture_failure {
  capture_failure() = default;
  capture_failure(const capture_failure &) { throw test_exception{92}; }
};

struct failed_capture_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(const capture_failure &) && noexcept { std::abort(); }
  void set_value(int) && noexcept { std::abort(); }
  void set_error(const std::exception_ptr &error) && noexcept {
    try {
      std::rethrow_exception(error);
    } catch (const test_exception &payload) {
      *result = payload.code;
    }
  }
  void set_stopped() && noexcept { std::abort(); }
};

void hosted_failures() {
  int result = 0;

  auto source =
      ex::then(ex::just(), []() noexcept { return capture_failure{}; });
  auto joined =
      ex::connect(ex::when_all(source), failed_capture_receiver{&result});
  ex::start(joined);

  check(result == 92);
  result = 0;

  auto shared = source | ex::split;
  auto subscriber = ex::connect(shared, failed_capture_receiver{&result});
  ex::start(subscriber);

  check(result == 92);

  int calls = 0;
  auto bulk = ex::connect(ex::bulk(ex::just(0), 5,
                                   [&](int i, const int &) {
                                     ++calls;

                                     if (i == 2) {
                                       throw test_exception{93};
                                     }
                                   }),
                          failed_capture_receiver{&result});
  ex::start(bulk);

  check(result == 93 && calls == 3);
}
#endif

struct variant_receiver {
  using receiver_concept = ex::receiver_t;
  bool *result;
  void set_value(std::variant<std::tuple<int>, std::tuple<char>> choice,
                 std::variant<std::tuple<int>> other) && noexcept {
    const auto *selected = std::get_if<1>(&choice);

    const auto *value = std::get_if<0>(&other);
    *result = selected && value && std::get<0>(*selected) == 'a' &&
              std::get<0>(*value) == 8;
  }
  void set_stopped() && noexcept { std::abort(); }
};

template <class S, class R>
concept checked_connection =
    requires { ex::static_connection_requirements<S, R>(); };

template <class S>
concept checked_split = requires { ex::static_split_requirements<S>(); };

struct throwing_bulk {
  void operator()(int, int &) {}
};

struct throwing_source : deferred_sender {
  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const {
    return deferred_sender::connect(std::move(receiver));
  }
};

static_assert(!checked_connection<decltype(ex::when_all(variant_sender{})),
                                  variant_receiver>);
static_assert(!checked_connection<
              decltype(ex::when_all(ex::bulk(ex::just(1), 1, throwing_bulk{}),
                                    ex::just(2))),
              sum_receiver>);
static_assert(!checked_split<throwing_source>);

void variant_form() {
  bool result = false;

  auto work = ex::when_all_with_variant(variant_sender{}, ex::just(8));

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), variant_receiver>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  auto operation = ex::try_prepare_static_connection(storage, work,
                                                     variant_receiver{&result});
  check(operation.has_value());
  ex::start(*operation);

  check(result);
}

int main() {
  checked_bulk();

  drain_and_precedence();

  inline_error_does_not_skip_start();

  shared_sources();

  shared_stop();

  release_during_delivery();

  variant_form();
#ifndef TEST_WITHOUT_EXCEPTIONS
  hosted_failures();
#endif
}

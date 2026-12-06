#include <sched-flow/sync_wait.hpp>

#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace ex = sched_flow::execution;
namespace wait = sched_flow::this_thread;

namespace {

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

template <class S>
concept waitable = requires(S &&s) { wait::sync_wait(std::forward<S>(s)); };

template <class S>
concept variant_waitable =
    requires(S &&s) { wait::sync_wait_with_variant(std::forward<S>(s)); };

struct alternatives {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(int), ex::set_value_t(int &),
                                ex::set_value_t(long, bool),
                                ex::set_stopped_t()>;

  int choice;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;
    int choice;

    void start() & noexcept {
      switch (choice) {
      case 0:
        ex::set_value(std::move(receiver), 42);

        break;
      case 1:
        ex::set_value(std::move(receiver), choice);

        break;
      case 2:
        ex::set_value(std::move(receiver), 5L, true);

        break;
      default:
        ex::set_stopped(std::move(receiver));

        break;
      }
    }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const noexcept {
    return operation<R>{std::move(receiver), choice};
  }
};

struct stopped_int {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(int), ex::set_stopped_t()>;

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const noexcept {
    return ex::connect(ex::just_stopped(), std::move(receiver));
  }
};

struct disconnected {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t(int)>;
};

struct normalizing_domain {
  using Variant = std::variant<std::tuple<long>>;

  template <class S>
    requires std::same_as<ex::tag_of_t<S>, ex::into_variant_t>
  auto transform_sender(S &&) const noexcept {
    return ex::just(Variant{std::in_place_index<0>, 17L});
  }
};

template <class Domain> struct domain_attributes {
  Domain query(ex::get_domain_t) const noexcept { return {}; }
};

struct normalization_only {
  using sender_concept = ex::sender_t;
  auto get_env() const noexcept {
    return domain_attributes<normalizing_domain>{};
  }
};

struct waiter_domain {
  auto apply_sender(wait::sync_wait_t, auto &&) const noexcept {
    return std::optional{std::tuple{19}};
  }
};

struct bad_waiter_domain {
  int apply_sender(wait::sync_wait_t, auto &&) const noexcept { return 19; }
};

struct variant_waiter_domain {
  using Variant = std::variant<std::tuple<int>>;

  auto apply_sender(wait::sync_wait_with_variant_t, auto &&) const noexcept {
    return std::optional{Variant{std::in_place_index<0>, 23}};
  }
};

template <class Domain> struct customized : disconnected {
  auto get_env() const noexcept { return domain_attributes<Domain>{}; }
};

struct delegating {
  using sender_concept = ex::sender_t;

  template <class Env>
  auto get_completion_signatures(Env &&env) const noexcept
      -> ex::completion_signatures_of_t<
          decltype(ex::schedule(ex::get_delegation_scheduler(env))), Env> {
    return {};
  }

  template <class R> auto connect(R receiver) const noexcept {
    const auto env = ex::get_env(receiver);
    auto delegation = ex::get_delegation_scheduler(env);
    check(delegation == ex::get_scheduler(env));

    return ex::connect(ex::schedule(delegation), std::move(receiver));
  }
};

using MoveOnly = std::unique_ptr<int>;
using BorrowMoveOnly =
    decltype(ex::just() |
             ex::then(static_cast<MoveOnly &(*)() noexcept>(nullptr)));

static_assert(!waitable<int>);
static_assert(!waitable<decltype(ex::just_error(7))>);
static_assert(!variant_waitable<decltype(ex::just_error(7))>);
static_assert(!waitable<decltype(ex::just_stopped())>);
static_assert(!waitable<alternatives>);
static_assert(!waitable<disconnected>);
static_assert(!variant_waitable<disconnected>);
static_assert(!waitable<BorrowMoveOnly>);
static_assert(!variant_waitable<BorrowMoveOnly>);
static_assert(!waitable<customized<bad_waiter_domain>>);
static_assert(!ex::sender_in<decltype(ex::stopped_as_optional(ex::just()))>);
static_assert(
    !ex::sender_in<decltype(ex::stopped_as_optional(ex::just_error(7)))>);
static_assert(
    !ex::sender_in<decltype(ex::stopped_as_optional(alternatives{}))>);
static_assert(
    !ex::sender_in<decltype(ex::stopped_as_optional(ex::just(std::nullopt)))>);

void wait_and_normalize_values() {
  auto result = wait::sync_wait(ex::just(21) |
                                ex::then([](int v) noexcept { return v * 2; }));
  check(result && std::get<0>(*result) == 42);

  check(!wait::sync_wait(stopped_int{}));
  check(wait::sync_wait(ex::just()).has_value());
  auto variant = wait::sync_wait_with_variant(ex::just());

  static_assert(std::is_same_v<decltype(variant),
                               std::optional<std::variant<std::tuple<>>>>);

  check(variant && variant->index() == 0);

  auto first = wait::sync_wait_with_variant(alternatives{0});

  static_assert(
      std::is_same_v<decltype(first),
                     std::optional<std::variant<std::tuple<int>,
                                                std::tuple<long, bool>>>>);

  check(first && std::get<0>(*first) == std::tuple{42});

  auto reference = wait::sync_wait_with_variant(alternatives{1});
  check(reference && std::get<0>(*reference) == std::tuple{1});

  auto second = wait::sync_wait(alternatives{2} | ex::into_variant);
  check(second && std::get<1>(std::get<0>(*second)) == std::tuple{5L, true});

  check(!wait::sync_wait_with_variant(alternatives{3}));

  auto value = wait::sync_wait(ex::just(5, true) | ex::stopped_as_optional);

  static_assert(
      std::is_same_v<
          decltype(value),
          std::optional<std::tuple<std::optional<std::tuple<int, bool>>>>>);

  check(value && std::get<0>(*value) == std::optional{std::tuple{5, true}});

  auto stopped = wait::sync_wait(stopped_int{} | ex::stopped_as_optional);
  check(stopped && !std::get<0>(*stopped));

  auto moved = wait::sync_wait(ex::just(std::make_unique<int>(11)) |
                               ex::stopped_as_optional);
  check(moved && std::get<0>(*moved) && **std::get<0>(*moved) == 11);

  auto converted = stopped_int{} | ex::stopped_as_error(37) |
                   ex::upon_error([](int v) noexcept { return v; });
  check(wait::sync_wait(std::move(converted)) == std::tuple{37});
  check(wait::sync_wait(ex::stopped_as_error(ex::just(7), 37)) ==
        std::tuple{7});
  auto forwarded = ex::just_error(13) | ex::into_variant |
                   ex::stopped_as_error(37) |
                   ex::upon_error([](int v) noexcept { return v; });
  check(wait::sync_wait(std::move(forwarded)) == std::tuple{13});
}

void wait_with_domains_and_environment() {
  // ERR-C06: the original sender cannot be queried or connected, but the
  // sender selected by its into_variant customization can.
  static_assert(!ex::sender_in<normalization_only>);

  auto normalized = wait::sync_wait_with_variant(normalization_only{});
  check(normalized && std::get<0>(*normalized) == std::tuple{17L});

  check(wait::sync_wait(customized<waiter_domain>{}) == std::tuple{19});

  auto customized_variant =
      wait::sync_wait_with_variant(customized<variant_waiter_domain>{});
  check(customized_variant &&
        std::get<0>(*customized_variant) == std::tuple{23});

  // ERR-C07: only the wait receiver's forwarded environment supplies the
  // query on which the child's successful completion depends.
  auto query = ex::read_env(ex::get_scheduler) | ex::stopped_as_optional;

  static_assert(!ex::sender_in<decltype(query)>);

  auto checked =
      std::move(query) | ex::then([](const auto &scheduler) noexcept {
        static_assert(
            ex::scheduler<
                typename std::remove_cvref_t<decltype(scheduler)>::value_type>);

        return scheduler.has_value();
      });
  check(wait::sync_wait(std::move(checked)) == std::tuple{true});
  check(wait::sync_wait(delegating{}).has_value());
}

void wait_across_threads() {
  ex::run_loop remote;
  std::jthread worker([&] { remote.run(); });

  auto caller = std::this_thread::get_id();
  auto work =
      ex::schedule(remote.get_static_scheduler()) | ex::then([&]() noexcept {
        remote.finish();
        return std::this_thread::get_id() != caller;
      });
  check(wait::sync_wait(std::move(work)) == std::tuple{true});
}

#ifndef TEST_WITHOUT_EXCEPTIONS
struct capture_failure : std::exception {};

struct throwing_copy {
  throwing_copy() = default;
  throwing_copy(const throwing_copy &) { throw capture_failure{}; }
  throwing_copy(throwing_copy &&) noexcept = default;
};

struct throwing_move {
  bool *armed;

  explicit throwing_move(bool &flag) noexcept : armed(&flag) {}
  throwing_move(const throwing_move &) noexcept = default;
  throwing_move(throwing_move &&other) : armed(other.armed) {
    if (*armed) {
      throw capture_failure{};
    }
  }
};

struct arms_on_stop {
  using sender_concept = ex::sender_t;
  using completion_signatures = stopped_int::completion_signatures;

  bool *armed;

  template <ex::receiver_of<completion_signatures> R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;
    bool *armed;

    void start() & noexcept {
      *armed = true;
      ex::set_stopped(std::move(receiver));
    }
  };

  template <ex::receiver_of<completion_signatures> R>
  auto connect(R receiver) const noexcept {
    return operation<R>{std::move(receiver), armed};
  }
};

template <class E, class Action> void catches(Action &&action) {
  try {
    std::forward<Action>(action)();
  } catch (const E &) {
    return;
  }

  std::abort();
}

void wait_reports_errors() {
  catches<capture_failure>([] {
    auto work = ex::just() | ex::then([]() -> int { throw capture_failure{}; });
    wait::sync_wait_with_variant(std::move(work));
  });

  auto code = std::make_error_code(std::errc::invalid_argument);
  try {
    wait::sync_wait(ex::stopped_as_error(stopped_int{}, code));

    std::abort();
  } catch (const std::system_error &e) {
    check(e.code() == code);
  }

  const throwing_copy payload;
  auto borrow = [&]() noexcept -> const throwing_copy & { return payload; };
  catches<capture_failure>(
      [&] { wait::sync_wait(ex::just() | ex::then(borrow)); });
  catches<capture_failure>(
      [&] { wait::sync_wait_with_variant(ex::just() | ex::then(borrow)); });
  catches<capture_failure>([&] {
    wait::sync_wait(ex::just() | ex::then(borrow) | ex::stopped_as_optional);
  });

  auto typed = ex::stopped_as_error(stopped_int{}, 6) | ex::stopped_as_optional;
  try {
    wait::sync_wait(std::move(typed));

    std::abort();
  } catch (int value) {
    check(value == 6);
  }

  auto original = std::make_exception_ptr(capture_failure{});
  catches<capture_failure>(
      [&] { wait::sync_wait(stopped_int{} | ex::stopped_as_error(original)); });

  bool armed = false;
  catches<capture_failure>([&] {
    wait::sync_wait(arms_on_stop{&armed} |
                    ex::stopped_as_error(throwing_move{armed}));
  });
}
#else
static_assert(!waitable<decltype(stopped_int{} | ex::stopped_as_error(1))>);
#endif

} // namespace

int main()
#ifndef TEST_WITHOUT_EXCEPTIONS
    try
#endif
{
  wait_and_normalize_values();

  wait_with_domains_and_environment();

  wait_across_threads();
#ifndef TEST_WITHOUT_EXCEPTIONS
  wait_reports_errors();
#endif
}
#ifndef TEST_WITHOUT_EXCEPTIONS
catch (...) {
  std::abort();
}
#endif

#include <sched-flow/stop_token.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <latch>
#include <memory>
#include <optional>
#include <semaphore>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

namespace sf = sched_flow;

struct callback {
  int &count;

  void operator()() && noexcept { ++count; }
};

struct capture_error : std::exception {};

struct throwing_capture {
  explicit throwing_capture(int) noexcept(false) {
#if defined(__cpp_exceptions)
    throw capture_error{};
#endif
  }
  void operator()() && noexcept { std::abort(); }
};

struct env {
  sf::inplace_stop_token token;

  sf::inplace_stop_token query(sf::get_stop_token_t) const & noexcept {
    return token;
  }
};

static_assert(sf::stoppable_token<sf::inplace_stop_token>);
static_assert(!sf::unstoppable_token<sf::inplace_stop_token>);
static_assert(sf::unstoppable_token<sf::never_stop_token>);
static_assert(!sf::stoppable_token<std::stop_token>);
static_assert(!sf::stoppable_token<sf::inplace_stop_token &>);
static_assert(
    std::same_as<sf::stop_callback_for_t<sf::inplace_stop_token, callback>,
                 sf::inplace_stop_callback<callback>>);
static_assert(std::same_as<sf::stop_token_of_t<env>, sf::inplace_stop_token>);
static_assert(std::same_as<sf::stop_token_of_t<int>, sf::never_stop_token>);
static_assert(!sf::get_stop_token(0).stop_possible());
static_assert(!sf::never_stop_token::stop_requested());
static_assert(
    std::same_as<sf::inplace_stop_callback<callback>::callback_type, callback>);
static_assert(!std::is_move_constructible_v<sf::inplace_stop_source>);
static_assert(!std::is_copy_assignable_v<sf::inplace_stop_source>);
static_assert(!std::is_move_assignable_v<sf::inplace_stop_callback<callback>>);
static_assert(
    !std::is_copy_constructible_v<sf::inplace_stop_callback<callback>>);
static_assert(
    std::is_nothrow_constructible_v<sf::inplace_stop_callback<callback>,
                                    sf::inplace_stop_token, callback>);
static_assert(!std::is_nothrow_constructible_v<
              sf::inplace_stop_callback<throwing_capture>,
              sf::inplace_stop_token, int>);
static_assert(std::is_nothrow_constructible_v<
              sf::stop_callback_for_t<sf::never_stop_token, callback>,
              sf::never_stop_token, int>);

constinit sf::inplace_stop_source constant_initialized_source;
constexpr auto constant_token = constant_initialized_source.get_token();
static_assert(constant_token != sf::inplace_stop_token{});

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

void token_and_callback_lifecycle() {
  sf::inplace_stop_source source;

  sf::inplace_stop_source other;

  sf::inplace_stop_token empty;

  auto token = source.get_token();
  check(source.stop_possible() && !source.stop_requested());

  check(token.stop_possible() && !token.stop_requested());

  check(!empty.stop_possible() && !empty.stop_requested());

  check(token != other.get_token());
  empty.swap(token);
  check(token == sf::inplace_stop_token{} && empty == source.get_token());
  check(sf::get_stop_token(env{empty}) == empty);

  int calls = 0;
  const sf::stop_callback_for_t<sf::never_stop_token, callback> never(
      sf::never_stop_token{}, callback{calls});
  const sf::inplace_stop_callback disengaged(token, callback{calls});
  {
    const sf::inplace_stop_callback removed(empty, callback{calls});
  }

  const sf::inplace_stop_callback registered(empty, callback{calls});
  check(calls == 0);
  check(source.request_stop() && calls == 1);
  check(source.stop_requested() && empty.stop_requested() &&
        empty.stop_possible());
  check(!source.request_stop() && calls == 1);

  const auto registering_thread = std::this_thread::get_id();
  const sf::inplace_stop_callback late(empty, [&] {
    check(std::this_thread::get_id() == registering_thread);

    ++calls;
  });
  check(calls == 2);
}

void reentrant_self_removal() {
  sf::inplace_stop_source source;
  const auto token = source.get_token();

  int calls = 0;

  struct remove_self;

  using registration = sf::inplace_stop_callback<remove_self>;

  struct remove_self {
    void operator()() && noexcept {
      auto &owner = slot;
      auto &count = calls;
      auto &stop = source;

      owner.reset();

      check(!stop.request_stop());
      const sf::inplace_stop_callback nested(stop.get_token(), callback{count});

      check(count == 1);
    }

    std::unique_ptr<registration> &slot;
    sf::inplace_stop_source &source;
    int &calls;
  };

  std::unique_ptr<registration> slot;
  slot =
      std::make_unique<registration>(token, remove_self{slot, source, calls});
  check(source.request_stop() && !slot && calls == 1);
}

void immediate_callback_outlives_source() {
  int calls = 0;

  std::optional<sf::inplace_stop_callback<callback>> late;
  {
    sf::inplace_stop_source source;
    check(source.request_stop());
    late.emplace(source.get_token(), callback{calls});
    check(calls == 1);
  }

  late.reset();
}

#if defined(__cpp_exceptions)
void failed_callable_construction_does_not_register() {
  sf::inplace_stop_source source;

  bool caught = false;
  try {
    const sf::inplace_stop_callback<throwing_capture> registration(
        source.get_token(), 0);
  } catch (const capture_error &) {
    caught = true;
  }

  check(caught && source.request_stop());
}
#endif

void concurrent_retirement() {
  sf::inplace_stop_source source;
  const auto token = source.get_token();

  std::latch invoked(1);

  std::latch release(1);

  int published = 0;
  auto active = [&] {
    invoked.count_down();

    release.wait();

    published = 42;
  };
  // Whichever callback runs first holds notification while the other one is
  // removed. This test does not depend on their execution order.
  std::atomic<int> selected{0};
  auto first = [&] {
    selected.store(1, std::memory_order_relaxed);

    active();
  };
  auto second = [&] {
    selected.store(2, std::memory_order_relaxed);

    active();
  };

  std::optional<sf::inplace_stop_callback<decltype(first)>> first_slot(
      std::in_place, token, first);
  std::optional<sf::inplace_stop_callback<decltype(second)>> second_slot(
      std::in_place, token, second);

  std::thread requester([&] { check(source.request_stop()); });

  invoked.wait();

  const int running = selected.load(std::memory_order_relaxed);

  check(token.stop_requested() && !source.request_stop());

  if (running == 1) {
    second_slot.reset();
  } else {
    first_slot.reset();
  }

  std::latch retiring(1);

  std::binary_semaphore retired(0);
  std::thread retire([&] {
    retiring.count_down();

    if (running == 1) {
      first_slot.reset();
    } else {
      second_slot.reset();
    }

    retired.release();

    check(published == 42);
  });
  retiring.wait();

  check(!retired.try_acquire_for(std::chrono::milliseconds(20)));

  release.count_down();

  retire.join();

  requester.join();

  check(selected.load(std::memory_order_relaxed) == running);
}

void registration_races_stop() {
  for (int attempt = 0; attempt < 100; ++attempt) {
    sf::inplace_stop_source source;
    const auto token = source.get_token();

    std::latch ready(2);

    std::atomic<bool> winner{false};

    int calls = 0;

    std::thread requester([&] {
      ready.arrive_and_wait();

      winner.store(source.request_stop(), std::memory_order_relaxed);
    });
    ready.arrive_and_wait();

    const sf::inplace_stop_callback registration(token, callback{calls});

    const bool main_won = source.request_stop();

    requester.join();

    check(winner.load(std::memory_order_relaxed) != main_won);

    check(calls == 1);
  }
}

void observes_request_publication() {
  sf::inplace_stop_source source;
  const auto token = source.get_token();

  int published = 0;
  std::thread requester([&] {
    published = 42;

    check(source.request_stop());
  });

  while (!token.stop_requested()) {
    std::this_thread::yield();
  }

  check(published == 42);

  requester.join();
}

void completed_retirement_ignores_next_callback() {
  sf::inplace_stop_source source;
  const auto token = source.get_token();

  std::latch second_invoked(1);

  std::latch retired(1);

  std::atomic<int> first{0};
  auto notify = [&](int id) {
    if (first.load(std::memory_order_relaxed) == 0) {
      first.store(id, std::memory_order_release);
    } else {
      second_invoked.count_down();

      retired.wait();
    }
  };
  auto notify_one = [&] { notify(1); };
  auto notify_two = [&] { notify(2); };

  std::optional<sf::inplace_stop_callback<decltype(notify_one)>> one(
      std::in_place, token, notify_one);
  std::optional<sf::inplace_stop_callback<decltype(notify_two)>> two(
      std::in_place, token, notify_two);

  std::thread requester([&] { check(source.request_stop()); });

  second_invoked.wait();

  if (first.load(std::memory_order_acquire) == 1) {
    one.reset();
  } else {
    two.reset();
  }

  retired.count_down();

  requester.join();
}

} // namespace

int main() {
  token_and_callback_lifecycle();

  reentrant_self_removal();

  immediate_callback_outlives_source();
#if defined(__cpp_exceptions)
  failed_callable_construction_does_not_register();
#endif
  concurrent_retirement();

  registration_races_stop();

  observes_request_publication();

  completed_retirement_ignores_next_callback();
}

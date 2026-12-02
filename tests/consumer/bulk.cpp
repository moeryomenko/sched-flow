#include <sched-flow/ext/bulk.hpp>
#include <sched-flow/ext/cleanup.hpp>
#include <sched-flow/ext/scope.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/static-connect.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <execution>
#include <latch>
#include <limits>
#include <optional>
#include <source_location>
#include <span>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

#if defined(TEST_WITHOUT_EXCEPTIONS) &&                                        \
    (defined(__cpp_exceptions) || defined(_CPPUNWIND))
#error "This installed consumer must compile without exceptions"
#endif

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;
namespace policies = std::execution;

void check(bool condition,
           std::source_location where = std::source_location::current()) {
  if (!condition) {
    std::fprintf(stderr, "%s:%u: check failed\n", where.file_name(),
                 where.line());
    std::abort();
  }
}

struct stop_env {
  sched_flow::inplace_stop_token token;
  auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
};

struct result {
  int value = 0;
  unsigned completions = 0;
  std::atomic<bool> done = false;
  std::exception_ptr error;
};

template <class Env = ex::empty_env> struct sink {
  using receiver_concept = ex::receiver_t;
  result *out;
  Env env{};

  auto get_env() const noexcept { return env; }
  void set_value(int value = 100) && noexcept { finish(value); }
  void set_error(ext::bulk_shape_error error) && noexcept {
    check(error == ext::bulk_shape_error::negative);
    finish(-1);
  }
  void set_error(std::exception_ptr error) && noexcept {
    out->error = std::move(error);
    finish(-2);
  }
  void set_error(long code) && noexcept { finish(static_cast<int>(code)); }
  void set_stopped() && noexcept { finish(-3); }

private:
  void finish(int value) noexcept {
    out->value = value;
    ++out->completions;
    out->done.store(true);
  }
};

template <class S, class R> void run(S &&sender, R receiver) {
  auto state = ex::connect(std::forward<S>(sender), std::move(receiver));
  static_assert(!std::is_move_constructible_v<decltype(state)>);
  ex::start(state);
}

void check_result(const result &out, int value) {
  check(out.done.load() && out.completions == 1 && out.value == value);
}

template <class Policy> void coverage(Policy policy) {
  constexpr int extent = 1027;
  std::array<unsigned, extent> visits{};
  result indexed;
  run(ex::just(7) | ext::bulk(policy, extent,
                              [&](int i, int &value) noexcept {
                                ++visits[static_cast<std::size_t>(i)];
                                ++value;
                              }),
      sink{&indexed});
  check_result(indexed, 7 + extent);
  for (auto visits_to_index : visits) {
    check(visits_to_index == 1);
  }

  result unchunked;
  visits.fill(0);
  run(ext::bulk_unchunked(
          ex::just(), policy, extent,
          [&](int i) noexcept { ++visits[static_cast<std::size_t>(i)]; }),
      sink{&unchunked});
  check_result(unchunked, 100);
  for (auto visits_to_index : visits) {
    check(visits_to_index == 1);
  }

  result chunked;
  int next = 0;
  unsigned chunks = 0;
  run(ex::just() | ext::bulk_chunked(policy, extent,
                                     [&](int first, int last) noexcept {
                                       check(first == next && first < last);
                                       check(last - first <= 256);
                                       next = last;
                                       ++chunks;
                                     }),
      sink{&chunked});
  check_result(chunked, 100);
  check(next == extent && chunks == 5);

  unsigned empty = 0;
  const auto unexpected_index = [](int) noexcept { std::abort(); };
  result zero_bulk;
  result zero_unchunked;
  result zero_chunked;
  run(ext::bulk(ex::just(), policy, 0, unexpected_index), sink{&zero_bulk});
  run(ex::just() | ext::bulk_unchunked(policy, 0, unexpected_index),
      sink{&zero_unchunked});
  run(ext::bulk_chunked(ex::just(), policy, 0,
                        [&](int first, int last) noexcept {
                          check(first == 0 && last == 0);
                          ++empty;
                        }),
      sink{&zero_chunked});
  check_result(zero_bulk, 100);
  check_result(zero_unchunked, 100);
  check_result(zero_chunked, 100);
  check(empty == 1);
}

struct borrowed_sink {
  using receiver_concept = ex::receiver_t;
  const int *expected;
  bool *same;
  void set_value(int &value) && noexcept { *same = &value == expected; }
};

struct move_only_body {
  move_only_body() = default;
  move_only_body(move_only_body &&) = default;
  void operator()(int) noexcept;
};

template <class P, class Shape, class F>
concept can_make_bulk = requires(P p, Shape shape, F f) {
  ext::bulk(ex::just(), p, shape, std::move(f));
};

using index_body = decltype([](int) noexcept {});
static_assert(!can_make_bulk<int, int, index_body>);
static_assert(!can_make_bulk<decltype(policies::seq), float, index_body>);
static_assert(!can_make_bulk<decltype(policies::seq), int, move_only_body>);

void shape_and_signatures() {
  result negative;
  result predecessor_error;
  result predecessor_stop;
  const auto unexpected = [](int) noexcept { std::abort(); };
  run(ext::bulk(ex::just(), policies::seq, -1, unexpected), sink{&negative});
  check_result(negative, -1);
  run(ext::bulk(ex::just_error(41L), policies::seq, -1, []() noexcept {}),
      sink{&predecessor_error});
  check_result(predecessor_error, 41);
  run(ext::bulk(ex::just_stopped(), policies::seq, -1, []() noexcept {}),
      sink{&predecessor_stop});
  check_result(predecessor_stop, -3);

  int original = 8;
  bool same = false;
  auto borrow =
      ex::just() | ex::then([&]() noexcept -> int & { return original; }) |
      ext::bulk(policies::seq, 1U, [&](unsigned i, int &value) noexcept {
        check(i == 0 && &value == &original);
        ++value;
      });
  static_assert(
      std::same_as<ex::completion_signatures_of_t<decltype(borrow)>,
                   ex::completion_signatures<ex::set_value_t(int &)>>);
  run(std::move(borrow), borrowed_sink{&original, &same});
  check(same && original == 9);

  result small;
  run(ext::bulk_chunked(ex::just(), policies::seq,
                        std::numeric_limits<std::int8_t>::max(),
                        [](std::int8_t begin, std::int8_t end) noexcept {
                          check(begin == 0 && end == 127);
                        }),
      sink{&small});
  check_result(small, 100);

  result boolean;
  run(ext::bulk_unchunked(ex::just(), policies::seq, true,
                          [](bool index) noexcept { check(!index); }),
      sink{&boolean});
  check_result(boolean, 100);
}

struct bulk_domain {
  template <class S, class... Envs>
    requires std::same_as<ex::tag_of_t<S>, ext::bulk_t>
  auto transform_sender(S &&work, const Envs &...) const noexcept {
    using Decomposition = ex::sender_decomposition<std::remove_cvref_t<S>>;
    const auto &data = Decomposition::template get<1>(work);
    static_assert(std::same_as<
                  std::tuple_element_t<0, std::remove_cvref_t<decltype(data)>>,
                  policies::parallel_policy>);
    return ex::just(std::get<1>(data));
  }
};

struct domain_env {
  auto query(ex::get_domain_t) const noexcept { return bulk_domain{}; }
};

struct domain_source {
  using sender_concept = ex::sender_t;
  auto get_env() const noexcept { return domain_env{}; }
};

void domain_customization() {
  auto body = [](int) noexcept { std::abort(); };
  result early;
  result late;
  run(ext::bulk(domain_source{}, policies::par, 12, body), sink{&early});
  run(ext::bulk(ex::just(), policies::par, 13, body), sink<domain_env>{&late});
  check_result(early, 12);
  check_result(late, 13);
}

template <class S>
concept statically_preparable =
    requires { ex::static_connection_requirements<S, sink<>>(); };

struct throwing_body {
  void operator()(unsigned) const noexcept(false);
};

using potentially_throwing =
    decltype(ext::bulk(ex::just(), policies::seq, 1U, throwing_body{}));
#ifdef TEST_WITHOUT_EXCEPTIONS
static_assert(!ex::sender_in<potentially_throwing>);
static_assert(!statically_preparable<potentially_throwing>);
#else
static_assert(
    std::same_as<ex::completion_signatures_of_t<potentially_throwing>,
                 ex::completion_signatures<
                     ex::set_value_t(), ex::set_error_t(std::exception_ptr)>>);
#endif

void coexist_with_core_bulk() {
  const auto make_work = [](int shape) {
    return ex::just(7) |
           ex::bulk(-1, [](int, int &) noexcept { std::abort(); }) |
           ext::bulk(policies::seq, shape,
                     [](int, int &value) noexcept { ++value; }) |
           ex::bulk(2, [](int, int &value) noexcept { value += 10; });
  };
  result value;
  run(make_work(2), sink{&value});
  check_result(value, 29);

  result rejected;
  run(make_work(-1), sink{&rejected});
  check_result(rejected, -1);

  auto work = make_work(2);
  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), sink<>>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  result checked;
  erased_test::fail_ordinary_allocation = true;
  auto prepared = ex::try_prepare_static_connection(storage, std::move(work),
                                                    sink{&checked});
  check(prepared.has_value());
  ex::start(*prepared);
  check_result(checked, 29);
  prepared->reset();
  check(storage.idle());
  erased_test::fail_ordinary_allocation = false;
}

struct mark_destruction {
  bool *flag;
  explicit mark_destruction(bool &output) noexcept : flag(&output) {}
  mark_destruction(mark_destruction &&other) noexcept
      : flag(std::exchange(other.flag, nullptr)) {}
  ~mark_destruction() {
    if (flag != nullptr) {
      *flag = true;
    }
  }
};

struct scope_join_sink {
  using receiver_concept = ex::receiver_t;
  std::atomic<bool> *joined;

  auto get_env() const noexcept {
    struct env {
      ex::inline_scheduler query(ex::get_scheduler_t) const noexcept {
        return {};
      }
    };
    return env{};
  }

  void set_value() && noexcept { joined->store(true); }
  void set_error(ext::scope_join_error) && noexcept { std::abort(); }
};

template <bool Checked> void scoped_bulk_cleanup() {
  ex::manual_execution_context child_queue;
  ext::counting_scope scope;
  std::latch entered{1};
  std::latch resume{1};
  std::latch cleanup_entered{1};
  std::latch cleanup_resume{1};
  std::atomic<bool> joined = false;
  bool use_destroyed = false;
  bool released = false;
  auto work = ext::with_resource(
      ex::just(7),
      [&](int &resource) noexcept {
        auto predecessor =
            ex::schedule(child_queue.get_scheduler()) |
            ex::let_value(
                [&resource, life = mark_destruction(use_destroyed)]() noexcept {
                  static_cast<void>(life);
                  return ex::then(ex::just(), [&resource]() noexcept -> int & {
                    return resource;
                  });
                });
        return std::move(predecessor) |
               ext::bulk_chunked(
                   policies::par, 600U,
                   [&](unsigned first, unsigned last, int &value) noexcept {
                     check(first == 0 && last == 256);
                     entered.count_down();
                     resume.wait();
                     value += 4;
                   });
      },
      [&](int &resource) noexcept {
        return ex::just() | ex::then([&]() noexcept {
                 check(use_destroyed && resource == 11 && !joined.load());
                 cleanup_entered.count_down();
                 cleanup_resume.wait();
                 released = true;
               });
      });

  const auto exercise = [&](auto &future) {
    check(future.has_value());
    auto join = ex::connect(scope.join(), scope_join_sink{&joined});
    ex::start(join);
    scope.close();
    std::jthread worker([&] { check(child_queue.run_one()); });
    entered.wait();
    check(scope.request_stop());
    check(!joined.load() && !cleanup_entered.try_wait());
    resume.count_down();
    cleanup_entered.wait();
    check(use_destroyed && !released && !joined.load());
    cleanup_resume.count_down();
    worker.join();
    check(released && joined.load());
    result delivery;
    run(std::move(*future), sink{&delivery});
    check_result(delivery, -3);
  };

  if constexpr (Checked) {
    constexpr auto needs = *ext::spawn_future_requirements<decltype(work)>();
    alignas(needs.operation.alignment)
        std::array<std::byte, needs.operation.bytes>
            operation_bytes{};
    alignas(needs.result.alignment) std::array<std::byte, needs.result.bytes>
        result_bytes{};
    ext::scope_storage operation{operation_bytes};
    ext::scope_storage results{result_bytes};
    erased_test::fail_ordinary_allocation = true;
    auto future = ext::try_spawn_future(operation, results, scope.get_token(),
                                        std::move(work));
    erased_test::fail_ordinary_allocation = false;
    exercise(future);
    check(operation.idle() && results.idle());
  } else {
    auto future = ext::spawn_future(scope.get_token(), std::move(work));
    exercise(future);
  }
}

template <class Adaptor> void checked_storage(Adaptor bulk) {
  result value;
  unsigned calls = 0;
  auto predecessor = ex::just(3) | ex::let_value([](int &input) noexcept {
                       return ex::just(input);
                     });
  auto work = [&] {
    if constexpr (std::same_as<Adaptor, ext::bulk_chunked_t>) {
      return bulk(std::move(predecessor), policies::par_unseq, 999U,
                  [&](unsigned first, unsigned last, int &input) noexcept {
                    calls += last - first;
                    input += static_cast<int>(last - first);
                  });
    } else {
      return bulk(std::move(predecessor), policies::par_unseq, 999U,
                  [&](unsigned, int &input) noexcept {
                    ++calls;
                    ++input;
                  });
    }
  }();
  using Work = decltype(work);
  constexpr auto needs = *ex::static_connection_requirements<Work &, sink<>>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes + 1> backing{};
  ex::static_operation_storage short_buffer{
      std::span(backing).first(needs.bytes - 1)};
  ex::static_operation_storage misaligned{std::span(backing).subspan(1)};
  ex::static_operation_storage exact{std::span(backing).first(needs.bytes)};

  erased_test::fail_ordinary_allocation = true;
  auto rejected =
      ex::try_prepare_static_connection(short_buffer, work, sink{&value});
  check(!rejected &&
        rejected.error() == ex::static_storage_error::short_backing);
  auto unaligned =
      ex::try_prepare_static_connection(misaligned, work, sink{&value});
  check(!unaligned &&
        unaligned.error() == ex::static_storage_error::misaligned_backing);
  check(short_buffer.idle() && misaligned.idle() && calls == 0 &&
        !value.done.load());
  auto prepared = ex::try_prepare_static_connection(exact, work, sink{&value});
  check(prepared.has_value() && !exact.idle() && calls == 0);
  ex::start(*prepared);
  check_result(value, 1002);
  check(calls == 999);
  prepared->reset();
  check(exact.idle());
  erased_test::fail_ordinary_allocation = false;
}

struct address_restricted_callable {
  unsigned *visits;

  void operator()(unsigned index) const noexcept {
    check(index == *visits);
    ++*visits;
  }
  void operator&() const = delete;
};

struct address_restricted_receiver {
  using receiver_concept = ex::receiver_t;
  unsigned *completions;

  void set_value() && noexcept { ++*completions; }
  void operator&() const = delete;
};

void deleted_address_of() {
  unsigned visits = 0;
  unsigned completions = 0;
  const auto make_work = [&] {
    return ext::bulk(ex::just(), policies::seq, 2U,
                     address_restricted_callable{&visits});
  };
  run(make_work(), address_restricted_receiver{&completions});
  check(visits == 2 && completions == 1);

  visits = 0;
  auto work = make_work();
  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work),
                                          address_restricted_receiver>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  erased_test::fail_ordinary_allocation = true;
  auto prepared = ex::try_prepare_static_connection(
      storage, std::move(work), address_restricted_receiver{&completions});
  check(prepared.has_value());
  ex::start(*prepared);
  check(visits == 2 && completions == 2);
  prepared->reset();
  check(storage.idle());
  erased_test::fail_ordinary_allocation = false;
}

struct releasing_sink {
  using receiver_concept = ex::receiver_t;
  std::optional<ex::static_operation> *owner;
  int *value;

  void set_value(const int &input) && noexcept {
    auto *output = value;
    owner->reset();
    *output = input;
  }
};

void release_at_completion() {
  auto work = ex::just(6) |
              ext::bulk(policies::seq, 1U,
                        [](unsigned, int &value) noexcept { value *= 7; });
  constexpr auto needs =
      *ex::static_connection_requirements<decltype(work), releasing_sink>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  std::optional<ex::static_operation> owner;
  int output = 0;
  auto prepared = ex::try_prepare_static_connection(
      storage, std::move(work), releasing_sink{&owner, &output});
  check(prepared.has_value());
  owner.emplace(std::move(*prepared));
  ex::start(*owner);
  check(output == 42 && !owner && storage.idle());
}

struct chunk_error : std::exception {
  int identity = 73;
};

template <bool Throw> void drain() {
  ex::manual_execution_context context;
  sched_flow::inplace_stop_source source;
  std::latch started{1};
  std::latch released{1};
  bool returned_from_chunk = false;
  result out;
  const auto body = [&](std::uint64_t first,
                        std::uint64_t last) noexcept(!Throw) {
    check(first == 0 && last == 256);
    started.count_down();
    released.wait();
    returned_from_chunk = true;
#ifndef TEST_WITHOUT_EXCEPTIONS
    if constexpr (Throw) {
      throw chunk_error{};
    }
#endif
  };
  auto work =
      ex::schedule(context.get_scheduler()) |
      ext::bulk_chunked(policies::par,
                        std::numeric_limits<std::uint64_t>::max(), body);
  auto state =
      ex::connect(std::move(work), sink<stop_env>{&out, {source.get_token()}});
  ex::start(state);
  std::jthread driver([&] { check(context.run_one()); });
  started.wait();
  check(!out.done.load());
  check(source.request_stop());
  check(!out.done.load());
  released.count_down();
  driver.join();
  check(returned_from_chunk);
  check_result(out, Throw ? -2 : -3);
  check(!context.run_one());
#ifndef TEST_WITHOUT_EXCEPTIONS
  if constexpr (Throw) {
    try {
      std::rethrow_exception(out.error);
    } catch (const chunk_error &error) {
      check(error.identity == 73);
    }
  }
#endif
}

} // namespace

int main() {
  coverage(policies::seq);
  coverage(policies::unseq);
  coverage(policies::par);
  coverage(policies::par_unseq);
  shape_and_signatures();
  domain_customization();
  coexist_with_core_bulk();
  scoped_bulk_cleanup<true>();
#ifndef TEST_WITHOUT_EXCEPTIONS
  scoped_bulk_cleanup<false>();
#endif
  checked_storage(ext::bulk);
  checked_storage(ext::bulk_chunked);
  checked_storage(ext::bulk_unchunked);
  deleted_address_of();
  release_at_completion();
  drain<false>();
#ifndef TEST_WITHOUT_EXCEPTIONS
  drain<true>();
#endif
}

#include "audit.hpp"

#include <sched-flow/execution.hpp>
#include <sched-flow/ext/cleanup.hpp>
#include <sched-flow/ext/scope.hpp>
#include <sched-flow/ext/time.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/memory.hpp>
#include <sched-flow/static-connect.hpp>
#include <sched-flow/stop_token.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <memory>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error "The STATIC inventory must compile without exceptions"
#endif

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;
using namespace std::chrono_literals;
using static_test::check;

namespace {

struct read_number {
  static constexpr bool query(const sched_flow::forwarding_query_t &) noexcept {
    return true;
  }
  int operator()(const auto &env) const noexcept { return env.query(*this); }
};

template <class F, class Scheduler = ex::inline_scheduler> struct receiver {
  using receiver_concept = ex::receiver_t;
  F receive;
  Scheduler scheduler{};
  sched_flow::inplace_stop_token stop{};

  struct environment {
    Scheduler scheduler;
    sched_flow::inplace_stop_token stop;
    Scheduler query(ex::get_scheduler_t) const noexcept { return scheduler; }
    auto query(sched_flow::get_stop_token_t) const noexcept { return stop; }
    int query(read_number) const noexcept { return 7; }
  };
  environment get_env() const noexcept { return {scheduler, stop}; }

  template <class... Args>
    requires std::is_nothrow_invocable_v<F &, Args...>
  void set_value(Args &&...args) && noexcept {
    receive(std::forward<Args>(args)...);
  }
  void set_error(const auto &) && noexcept { check(false); }
  void set_stopped() && noexcept { check(false); }
};

template <class S, class R>
concept checked_connection =
    requires { ex::static_connection_requirements<S, R>(); };

struct throwing_call {
  auto operator()(int &) && -> decltype(ex::just(0));
};
struct throwing_capture {
  throwing_capture(throwing_capture &&) noexcept(false);
  int operator()(int) && noexcept;
};
struct throwing_destruction {
  ~throwing_destruction() noexcept(false);
  int operator()(int) && noexcept;
};
using int_receiver = receiver<decltype([](int) noexcept {})>;
using error_only = decltype(ex::then(ex::just_error(0), [](int) noexcept {}));
static_assert(
    std::same_as<
        ex::completion_signatures_of_t<error_only, int_receiver::environment>,
        ex::completion_signatures<ex::set_error_t(int)>>);
static_assert(
    !checked_connection<decltype(ex::let_value(ex::just(0), throwing_call{})),
                        int_receiver>);
template <class F>
concept captures_then = requires { ex::then(ex::just(0), std::declval<F>()); };
static_assert(!captures_then<throwing_capture>);
static_assert(!captures_then<throwing_destruction>);

template <class S, class R, class Drive = void (*)()>
void execute(S sender, R sink, Drive drive = +[] {}) {
  constexpr auto layout = *ex::static_connection_requirements<S, R>();
  alignas(layout.alignment) std::array<std::byte, layout.bytes> backing{};
  ex::static_operation_storage storage{backing};
  auto op = ex::try_prepare_static_connection(storage, std::move(sender),
                                              std::move(sink));
  check(op.has_value());
  ex::start(*op);
  drive();
  op->reset();
  check(storage.idle());
}

void checked_backing() {
  struct alignas(128) payload {
    int *moves;
    explicit payload(int &count) noexcept : moves(&count) {}
    payload(payload &&other) noexcept : moves(other.moves) { ++*moves; }
  };
  int moves = 0;
  auto work = ex::just(payload{moves});
  std::optional<ex::static_operation> op;
  ex::static_operation_storage *active_storage{};
  auto sink = receiver{[&](payload &&value) noexcept {
    op.reset(); // The checked owner may disappear during terminal delivery.
    check(!active_storage->idle() && value.moves == &moves);
  }};
  constexpr auto need =
      *ex::static_connection_requirements<decltype(work), decltype(sink)>();
  static_assert(need.alignment >= alignof(payload));
  alignas(need.alignment) std::array<std::byte, need.bytes + 1> bytes{};
  std::span backing{bytes};
  ex::static_operation_storage short_region{backing.first(need.bytes - 1)};
  ex::static_operation_storage misaligned_region{backing.subspan(1)};
  ex::static_operation_storage exact_region{backing.first(need.bytes)};
  const auto original_moves = moves;
  auto bind = [&](ex::static_operation_storage &storage) noexcept {
    return ex::try_prepare_static_connection(storage, std::move(work), sink);
  };
  auto short_result = bind(short_region);
  check(!short_result &&
        short_result.error() == ex::static_storage_error::short_backing);
  auto misaligned_result = bind(misaligned_region);
  check(!misaligned_result && misaligned_result.error() ==
                                  ex::static_storage_error::misaligned_backing);
  check(moves == original_moves && short_region.idle() &&
        misaligned_region.idle());
  auto prepared = bind(exact_region);
  check(prepared.has_value());
  active_storage = &exact_region;
  op.emplace(std::move(*prepared));
  ex::start(*op);
  check(!op && exact_region.idle());
}

void core() {
  int result = 0;
  auto put = [&](int value) noexcept { result = value; };
  auto work = ex::when_all(
      ex::read_env(read_number{}) | ex::let_value([](int &value) noexcept {
        return ex::just(value);
      }) | ex::bulk(3, [](int index, int &value) noexcept { value += index; }),
      ex::just_stopped() | ex::let_stopped([]() noexcept {
        return ex::just_error(4);
      }) | ex::let_error([](int &value) noexcept { return ex::just(value); }),
      ex::just_error(5) |
          ex::upon_error([](int value) noexcept { return value; }),
      ex::just_stopped() | ex::upon_stopped([]() noexcept { return 6; }));
  execute(std::move(work), receiver{[&](int a, int b, int c, int d) noexcept {
            put(a + b + c + d);
          }});
  check(result == 25);

  using value_tuple = std::tuple<int>;
  using variant = std::variant<value_tuple>;
  execute(ex::when_all_with_variant(ex::just(11)),
          receiver{[&](variant v) noexcept {
            put(std::get<0>(std::get<value_tuple>(v)));
          }});
  check(result == 11);
  execute(ex::into_variant(ex::just(12)), receiver{[&](variant v) noexcept {
            put(std::get<0>(std::get<value_tuple>(v)));
          }});
  check(result == 12);
  execute(
      ex::stopped_as_optional(ex::just(13)),
      receiver{[&](std::optional<int> v) noexcept { put(v.value_or(-1)); }});
  check(result == 13);
  execute(ex::stopped_as_error(ex::just_stopped(), 14) |
              ex::upon_error([](int error) noexcept { return error; }),
          receiver{put});
  check(result == 14);

  unsigned starts = 0;
  auto seed = ex::just() | ex::then([&]() noexcept {
                ++starts;
                return 15;
              });
  constexpr auto need = *ex::static_split_requirements<decltype(seed)>();
  alignas(need.alignment) std::array<std::byte, need.bytes> cache{};
  ex::static_operation_storage storage{cache};
  {
    auto split = ex::try_prepare_static_split(storage, std::move(seed));
    check(split.has_value());
    execute(*split, receiver{put});
    check(result == 15);
    execute(*split, receiver{put});
    check(result == 15 && starts == 1 && !storage.idle());
  }
  check(storage.idle());
}

void manual() {
  ex::manual_execution_context from;
  ex::manual_execution_context to;
  auto origin = from.get_scheduler();
  auto target = to.get_scheduler();
  unsigned completions = 0;
  auto work = ex::on(target, ex::starts_on(target, ex::just(42)) |
                                 ex::continues_on(target)) |
              ex::then([](int value) noexcept { return value + 1; });
  execute(std::move(work),
          receiver{[&](int value) noexcept {
                     check(value == 43);
                     ++completions;
                   },
                   origin},
          [&] {
            check(to.run_one() && to.run_one() && to.run_one());
            check(completions == 0 && from.run_one() && completions == 1);
          });
  execute(ex::schedule_from(ex::inline_scheduler{}, ex::just()),
          receiver{[&]() noexcept { ++completions; }});
  check(completions == 2);

  ex::run_loop loop;
  auto scheduler = loop.get_static_scheduler();
  sched_flow::inplace_stop_source source;
  struct loop_receiver {
    using receiver_concept = ex::receiver_t;
    unsigned &completions;
    sched_flow::inplace_stop_token token;
    auto get_env() const noexcept {
      struct environment {
        sched_flow::inplace_stop_token token;
        auto query(sched_flow::get_stop_token_t) const noexcept {
          return token;
        }
      };
      return environment{token};
    }
    void set_value() && noexcept { check(false); }
    void set_stopped() && noexcept { ++completions; }
  };
  auto pending = ex::connect(ex::schedule(scheduler),
                             loop_receiver{completions, source.get_token()});
  ex::start(pending);
  check(completions == 2 && source.request_stop());
  loop.finish();
  loop.run();
  check(completions == 3);
}

void structured() {
  using scope_type = ext::counting_scope;
  constexpr auto scope_need = ext::scope_requirements<scope_type>();
  alignas(scope_need.alignment) std::array<std::byte, scope_need.bytes>
      scope_bytes{};
  ext::scope_storage scope_storage{scope_bytes};
  auto scope = ext::try_make_scope<scope_type>(scope_storage);
  check(scope.has_value());
  auto token = (**scope).get_token();
  ex::manual_execution_context context;
  auto scheduler = context.get_scheduler();
  unsigned starts = 0;
  auto child = ex::schedule(scheduler) | ex::then([&]() noexcept {
                 ++starts;
                 return 42;
               });
  constexpr auto need = *ext::spawn_future_requirements<decltype(child)>();
  alignas(need.operation.alignment) std::array<std::byte, need.operation.bytes>
      producer{};
  alignas(need.result.alignment) std::array<std::byte, need.result.bytes>
      result{};
  ext::scope_storage operation{producer};
  ext::scope_storage future_result{result};
  auto future = ext::try_spawn_future(operation, future_result, token, child);
  check(future.has_value() && !operation.idle() && !future_result.idle());
  auto exhausted =
      ext::try_spawn_future(operation, future_result, token, child);
  check(!exhausted && exhausted.error().code == ext::scope_prepare_errc::busy &&
        starts == 0);

  int cleaned = 0;
  auto nested = token.nest(ext::finally(
      ext::write_env(ext::unstoppable(ex::just()), ex::get_env(ex::just())),
      ex::then(ex::just(), [&]() noexcept { ++cleaned; })));
  execute(std::move(nested), receiver{[&]() noexcept { check(cleaned == 1); }});

  (**scope).close();
  bool joined = false;
  execute((**scope).join(), receiver{[&]() noexcept { joined = true; }}, [&] {
    check(!joined);
    check(context.run_one() && joined && starts == 1 && operation.idle());
  });
  auto detached = ex::then(ex::just(), []() noexcept { check(false); });
  constexpr auto detached_need = *ext::spawn_requirements<decltype(detached)>();
  alignas(detached_need.operation.alignment)
      std::array<std::byte, detached_need.operation.bytes>
          detached_bytes{};
  ext::scope_storage detached_storage{detached_bytes};
  auto rejected = ext::try_spawn(detached_storage, token, std::move(detached));
  check(!rejected && rejected.error().code == ext::scope_prepare_errc::closed);
  execute(std::move(*future),
          receiver{[](int value) noexcept { check(value == 42); }});
  check(future_result.idle());
  scope->reset();
  check(scope_storage.idle());

  ext::simple_counting_scope simple;
  bool spawned = false;
  auto inline_child = ex::then(ex::just(), [&]() noexcept { spawned = true; });
  constexpr auto inline_need =
      *ext::spawn_requirements<decltype(inline_child), ex::empty_env, false>();
  alignas(inline_need.operation.alignment)
      std::array<std::byte, inline_need.operation.bytes>
          inline_bytes{};
  ext::scope_storage inline_storage{inline_bytes};
  check(ext::try_spawn(inline_storage, simple.get_token(),
                       std::move(inline_child))
            .has_value());
  check(spawned && inline_storage.idle());
  simple.close();
  execute(simple.join(), receiver{[]() noexcept {}});

  int released = 0;
  auto handle = ext::with_resource(
      ex::just(5), [](int &n) noexcept { return ex::just(n + 1); },
      [&](int &n) noexcept {
        released = n;
        return ex::just();
      });
  execute(ext::finally_always(std::move(handle), ex::just()),
          receiver{[&](int n) noexcept { check(n == 6 && released == 5); }});

  auto timer = ext::schedule_at(scheduler, context.now() + 1ms);
  bool completed = false;
  execute(ext::timeout_after(timer, scheduler, 2ms),
          receiver{[&]() noexcept { completed = true; }}, [&] {
            check(context.advance_by(1ms) && context.run_one() && !completed);
            check(context.advance_by(1ms) && context.run_one() && completed);
          });
  execute(ext::when_any(ex::just(5)), receiver{[](auto &&winner) noexcept {
            check(std::get<0>(winner.payload) == 5);
          }});
  unsigned iterations = 0;
  execute(ext::repeat_n(
              [&]() noexcept {
                ++iterations;
                return ex::just();
              },
              100000),
          receiver{[]() noexcept {}});
  check(iterations == 100000);
}

void arena() {
  namespace mem = sched_flow::memory;
  mem::root_account root;
  mem::reclamation_domain domain;
  mem::arena arena(root);
  check(root.configure(32, 32, 1).has_value());
  check(domain.start({32, 1}).has_value());
  const mem::arena_descriptor options{24, 32};
  const auto layout = arena.requirements(options);
  check(layout && layout->bytes == 32 && layout->alignment == 32);
  alignas(32) std::array<std::byte, 32> backing{};
  const auto prepared = domain.prepare(arena, options, backing);
  check(prepared.has_value());
  auto pending = arena.try_reserve(prepared->generation);
  check(pending.has_value());
  auto lease = pending->materialize();
  auto slice = lease.slice(4, 8, mem::access_mode::read_only);
  check(slice && slice->identity() == lease.identity());
  lease.reset();
  check(arena.detach_returns() && domain.reclaim() == 0 &&
        root.try_usage()->retained == 32);
  slice->reset();
  check(domain.reclaim() == 1 && root.try_usage()->retained == 0 &&
        domain.finish().has_value());
}

} // namespace

int main() {
  static_test::verify_instrumentation();
  auto before = static_test::snapshot();
  checked_backing();
  core();
  manual();
  structured();
  arena();
  static_test::unchanged(before);
}

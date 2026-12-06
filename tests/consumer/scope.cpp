#include <sched-flow/ext/cleanup.hpp>
#include <sched-flow/ext/scope.hpp>
#include <sched-flow/hosted.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <latch>
#include <memory>
#include <thread>

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;

namespace erased_test {
extern bool fail_ordinary_allocation;
}

namespace {

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

template <class Scheduler = ex::inline_scheduler> struct join_receiver {
  using receiver_concept = ex::receiver_t;
  Scheduler scheduler;
  bool *joined;
  bool *failed = nullptr;
  const bool *destroyed = nullptr;
  sched_flow::inplace_stop_token stop{};
  const bool *fan_destroyed = nullptr;

  auto get_env() const noexcept {
    using sched_flow::get_stop_token_t;

    struct env {
      Scheduler scheduler;
      sched_flow::inplace_stop_token stop;
      Scheduler query(ex::get_scheduler_t) const noexcept { return scheduler; }
      auto query(get_stop_token_t) const noexcept { return stop; }
    };

    return env{scheduler, stop};
  }

  void set_value() && noexcept {
    check(failed == nullptr);
    check(destroyed == nullptr || *destroyed);
    check(fan_destroyed == nullptr || *fan_destroyed);
    *joined = true;
  }
  void set_error(ext::scope_join_error error) && noexcept {
    check(error == ext::scope_join_error::delivery_failed);
    check(failed != nullptr && destroyed != nullptr && *destroyed);
    check(fan_destroyed == nullptr || *fan_destroyed);
    *failed = true;
    *joined = true;
  }
};

struct result_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;

  void set_value(std::unique_ptr<int> &&value, int &&other) && noexcept {
    *result = *value + other;
  }
  void set_stopped() && noexcept { std::abort(); }
};

void independent_result() {
  using source_type = decltype(ex::just(std::make_unique<int>(40), 2));

  constexpr auto scope_needs = ext::scope_requirements<ext::counting_scope>();

  constexpr auto needs = *ext::spawn_future_requirements<source_type>();

  alignas(scope_needs.alignment) std::array<std::byte, scope_needs.bytes>
      scope{};

  alignas(needs.operation.alignment)
      std::array<std::byte, needs.operation.bytes>
          operation{};

  alignas(needs.result.alignment) std::array<std::byte, needs.result.bytes>
      result{};

  ext::scope_storage scope_backing{scope};

  ext::scope_storage operation_backing{operation};

  ext::scope_storage result_backing{result};

  auto owner = ext::try_make_scope<ext::counting_scope>(scope_backing);
  check(owner.has_value());

  auto work = ex::just(std::make_unique<int>(40), 2);

  erased_test::fail_ordinary_allocation = true;

  auto future = ext::try_spawn_future(operation_backing, result_backing,
                                      (**owner).get_token(), std::move(work));
  check(future.has_value() && operation_backing.idle());

  bool joined = false;
  auto join = ex::connect((**owner).join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);

  owner->reset();

  check(scope_backing.idle() && !result_backing.idle());

  int value = 0;
  {
    auto op = ex::connect(std::move(*future), result_receiver{&value});
    ex::start(op);

    check(value == 42);
  }

  check(result_backing.idle());

  erased_test::fail_ordinary_allocation = false;
}

struct marker {
  bool *destroyed;
  explicit marker(bool &flag) noexcept : destroyed(&flag) {}
  marker(marker &&other) noexcept
      : destroyed(std::exchange(other.destroyed, nullptr)) {}
  ~marker() {
    if (destroyed != nullptr) {
      *destroyed = true;
    }
  }
};

struct finish_child {
  marker lifetime;
  auto operator()() && noexcept { return ex::just(7); }
};

struct tail_receiver {
  using receiver_concept = ex::receiver_t;
  ex::static_operation *operation;
  bool *destroyed;
  std::latch *entered;
  std::latch *resume;

  void set_value(int &&value) && noexcept {
    auto *flag = destroyed;

    auto *entered_tail = entered;

    auto *resume_tail = resume;
    operation->reset();

    check(!*flag && value == 7);

    entered_tail->count_down();

    resume_tail->wait();

    check(!*flag && value == 7);
  }

  void set_stopped() && noexcept { std::abort(); }
};

template <bool Composed = false>
void deferred_join_waits_for_destruction(bool fail_delivery) {
  ex::manual_execution_context child_queue;

  ex::manual_execution_context join_queue;

  ext::simple_counting_scope scope;

  bool destroyed = false;

  bool fan_destroyed = false;
  auto work = [&] {
    auto scheduled = ex::schedule(child_queue.get_scheduler());
    if constexpr (Composed) {
      auto fan = ex::when_all(
          std::move(scheduled),
          ex::then(ex::just(7), [life = marker(fan_destroyed)](
                                    int value) noexcept { return value; }));

      return ext::finally_always(
          std::move(fan),
          ex::then(ex::just(), [life = marker(destroyed)]() noexcept {}));
    } else {
      return ex::let_value(std::move(scheduled),
                           finish_child{marker(destroyed)});
    }
  }();
  auto child = scope.get_token().nest(std::move(work));
  constexpr auto needs =
      *ex::static_connection_requirements<decltype(child), tail_receiver>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  std::latch entered_tail(1);

  std::latch resume_tail(1);

  alignas(ex::static_operation)
      std::array<std::byte, sizeof(ex::static_operation)>
          owner_bytes{};
  auto *facade = reinterpret_cast<ex::static_operation *>(owner_bytes.data());
  auto prepared = ex::try_prepare_static_connection(
      storage, std::move(child),
      tail_receiver{facade, &destroyed, &entered_tail, &resume_tail});
  check(prepared.has_value());
  facade = std::construct_at(facade, std::move(*prepared));
  ex::start(*facade);

  bool joined = false;

  bool failed = false;

  sched_flow::inplace_stop_source external_stop;
  external_stop.request_stop();

  if (fail_delivery) {
    join_queue.finish();
  }

  auto join = ex::connect(scope.join(),
                          join_receiver{join_queue.get_scheduler(), &joined,
                                        fail_delivery ? &failed : nullptr,
                                        &destroyed, external_stop.get_token(),
                                        Composed ? &fan_destroyed : nullptr});
  ex::start(join);
  // An open, joining scope can still acquire work.
  {
    auto accepted_while_joining = scope.get_token().nest(ex::just());
    scope.close();
  }

  std::jthread worker([&] { check(child_queue.run_one()); });
  entered_tail.wait();

  check(!destroyed && !joined && !join_queue.run_one());

  resume_tail.count_down();

  worker.join();

  if (!fail_delivery) {
    check(!joined && join_queue.run_one());
  }

  check(joined && failed == fail_delivery && storage.idle());

  std::destroy_at(facade);
}

struct empty_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;
  sched_flow::inplace_stop_token stop{};
  auto get_env() const noexcept {
    struct env {
      sched_flow::inplace_stop_token token;
      auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
    };

    return env{stop};
  }
  void set_value() && noexcept { *result = 1; }
  void set_stopped() && noexcept { *result = -1; }
};

struct generic_query_environment {
  template <class Key> bool query(const Key &) const noexcept { return true; }

  template <class Key, class Arg>
  bool query(const Key &, const Arg &) const noexcept {
    return true;
  }
};

struct opaque_retirement_environment {
  unsigned &holds;

  struct claim {};
  struct plan {
    unsigned &holds;
    claim hold() const noexcept {
      ++holds;
      return {};
    }
  };

  plan query(ex::detail::scoped_child_retirement_query) const noexcept {
    return {holds};
  }

  template <class Key, class Arg>
  bool query(const Key &, const Arg &) const noexcept {
    return true;
  }
};

struct snapshot_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t()>;
  ext::simple_counting_scope &scope;
  ex::static_storage_requirements &snapshot_size;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;
    ex::env_of_t<R> snapshot;
    ext::simple_counting_scope &scope;
    ex::static_storage_requirements &snapshot_size;

    void start() & noexcept {
      check(scope.try_join_from(snapshot) ==
            std::unexpected(ext::scope_join_prepare_error::self_dependency));
      snapshot_size = {sizeof(snapshot), alignof(decltype(snapshot))};
      ex::set_value(std::move(receiver));
    }
  };

  template <class R> auto connect(R receiver) const noexcept {
    return operation<R>{receiver, ex::get_env(receiver), scope, snapshot_size};
  }
};

template <class MakeSender>
auto measure_snapshot(MakeSender make_sender,
                      ex::static_storage_requirements &snapshot_size) {
  ext::simple_counting_scope scope;
  auto nested = scope.get_token().nest(
      make_sender(snapshot_sender{scope, snapshot_size}));
  constexpr auto needs =
      *ex::static_connection_requirements<decltype(nested), empty_receiver>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  int finished = 0;
  auto op = ex::try_prepare_static_connection(storage, std::move(nested),
                                              empty_receiver{&finished});
  check(op.has_value());
  ex::start(*op);
  op->reset();
  check(finished == 1 && storage.idle());

  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);

  return needs;
}

void checked_join_snapshot_compatibility() {
  ext::simple_counting_scope unrelated;
  const bool accepted =
      unrelated.try_join_from(generic_query_environment{}).has_value();

  ex::static_storage_requirements leaf{}, predecessor{}, branch{};
  const auto leaf_needs =
      measure_snapshot([](auto sender) noexcept { return sender; }, leaf);

  const auto predecessor_needs = measure_snapshot(
      [](auto sender) noexcept {
        return ex::let_value(sender, []() noexcept { return ex::just(); });
      },
      predecessor);

  const auto branch_needs = measure_snapshot(
      [](auto sender) noexcept {
        return ex::let_value(ex::just(),
                             [sender]() noexcept { return sender; });
      },
      branch);

  std::printf(
      "snapshot backing: leaf=%zu/%zu predecessor=%zu/%zu branch=%zu/%zu\n",
      leaf_needs.bytes, leaf_needs.alignment, predecessor_needs.bytes,
      predecessor_needs.alignment, branch_needs.bytes, branch_needs.alignment);
  std::fflush(stdout);
  if (!accepted || predecessor.bytes != leaf.bytes ||
      predecessor.alignment != leaf.alignment) {
    std::fprintf(stderr,
                 "scope query/storage compatibility: unrelated=%d leaf=%zu/%zu "
                 "predecessor=%zu/%zu\n",
                 accepted, leaf.bytes, leaf.alignment, predecessor.bytes,
                 predecessor.alignment);
    std::abort();
  }
}

struct overlay_property {
  static constexpr bool query(const sched_flow::forwarding_query_t &) noexcept {
    return true;
  }
};

struct overlay_properties {
  int value;
  int query(overlay_property) const noexcept { return value; }
};

struct overlay_receiver {
  using receiver_concept = ex::receiver_t;
  int &delivered;

  auto get_env() const noexcept { return overlay_properties{7}; }
  void set_value() && noexcept { delivered = 1; }
  void set_stopped() && noexcept { std::abort(); }
};

struct overlay_gate {
  void *state{};
  void (*complete)(void *) noexcept {};
};

template <class Probe> struct paused_overlay_leaf {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t()>;
  Probe probe;
  overlay_gate &gate;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    R receiver;
    Probe probe;
    overlay_gate &gate;

    void start() & noexcept {
      probe(ex::get_env(receiver));
      gate = {this, [](void *state) noexcept {
                ex::set_value(
                    std::move(static_cast<operation *>(state)->receiver));
              }};
    }
  };

  template <class R> auto connect(R receiver) const noexcept {
    return operation<R>{std::move(receiver), probe, gate};
  }
};

template <class Scope, bool RetainsLocal> void checked_join_from_overlay() {
  Scope outer;

  ext::simple_counting_scope eager;

  ext::counting_scope downstream;
  // The snapshot includes the originating STATIC reservation as an ordinary
  // property. Keep that backing live and leave room for the later holder.
  alignas(std::max_align_t) std::array<std::byte, 4096> origin_bytes{};

  std::size_t origin_used = 0;

  bool matched = false;

  std::function<void(ex::static_operation &)> run_producer;
  auto capture = ex::read_env([&](const auto &env) noexcept {
    run_producer = [&, snapshot = env](ex::static_operation &origin) {
      using error = ext::scope_join_prepare_error;

      bool rejected_outer = false;

      overlay_gate gate;
      auto inspect = [&](const auto &routed_env) noexcept {
        rejected_outer = outer.try_join_from(routed_env) ==
                         std::unexpected(error::self_dependency);
        check(eager.try_join_from(routed_env) ==
              std::unexpected(error::self_dependency));
        check((downstream.try_join_from(routed_env) ==
               std::unexpected(error::self_dependency)) == RetainsLocal);
        check(routed_env.query(overlay_property{}) == 7);
      };
      auto leaf = paused_overlay_leaf{inspect, gate};
      auto producer = [&] {
        if constexpr (RetainsLocal) {
          auto held = ex::let_value(leaf, []() noexcept { return ex::just(); });
          auto overlaid = ext::write_env(std::move(held), snapshot);

          return ext::write_env(
              downstream.get_token().nest(std::move(overlaid)),
              overlay_properties{9});
        } else {
          return ext::write_env(leaf, snapshot);
        }
      }();
      constexpr auto needs =
          *ext::spawn_requirements<decltype(producer), ex::empty_env, false>();
      check(needs.operation.bytes <= origin_bytes.size() - origin_used &&
            needs.operation.alignment <= alignof(std::max_align_t));
      alignas(needs.operation.alignment)
          std::array<std::byte, needs.operation.bytes>
              bytes{};
      ext::scope_storage backing{bytes};
      erased_test::fail_ordinary_allocation = true;
      check(ext::try_spawn(backing, eager.get_token(), std::move(producer))
                .has_value());
      check(gate.complete != nullptr && !backing.idle());

      origin.reset();

      bool joined = false;
      auto join = ex::connect(outer.join(), join_receiver<>{{}, &joined});
      ex::start(join);
      check(joined == !RetainsLocal && !backing.idle());
      gate.complete(gate.state);

      check(backing.idle() && joined);

      erased_test::fail_ordinary_allocation = false;
      matched = rejected_outer == RetainsLocal;
      if (!matched) {
        std::fprintf(stderr, "local overlay: rejected=%d held=%d\n",
                     rejected_outer, RetainsLocal);
      }
    };
  });
  auto nested = outer.get_token().nest(std::move(capture));
  constexpr auto needs =
      *ex::static_connection_requirements<decltype(nested), overlay_receiver>();
  check(needs.bytes <= origin_bytes.size() &&
        needs.alignment <= alignof(std::max_align_t));
  origin_used = needs.bytes;
  ex::static_operation_storage backing{origin_bytes};

  int delivered = 0;
  auto origin = ex::try_prepare_static_connection(backing, std::move(nested),
                                                  overlay_receiver{delivered});
  check(origin.has_value());
  ex::start(*origin);
  check(delivered == 1 && run_producer);
  run_producer(*origin);
  check(backing.idle());
  auto join_external = [](auto &scope) {
    bool done = false;
    auto join = ex::connect(scope.join(), join_receiver<>{{}, &done});
    ex::start(join);
    check(done);
  };
  join_external(eager);
  join_external(downstream);
  check(matched);
}

void checked_join_from_nested_work() {
  ext::simple_counting_scope outer;

  ext::counting_scope inner;

  ext::simple_counting_scope independent;

  ext::simple_counting_scope detached;

  ex::manual_execution_context child_queue;

  ex::manual_execution_context eager_queue;

  bool checked = false;

  bool retained_outer = false;

  bool retained_inner = false;

  int delivered = 0;

  auto work =
      ex::let_value(ex::schedule(child_queue.get_scheduler()), [&]() noexcept {
        return ex::read_env([&](const auto &env) noexcept {
          static_assert(noexcept(outer.try_join_from(env)));

          using error = ext::scope_join_prepare_error;

          check(outer.try_join_from(env) ==
                std::unexpected(error::self_dependency));
          check(inner.try_join_from(env) ==
                std::unexpected(error::self_dependency));
          check(independent.try_join_from(env).has_value());

          auto spawn = [&]<class Producer, class Environment>(
                           Producer producer, const Environment &environment,
                           bool deferred = false) noexcept {
            constexpr auto needs =
                *ext::spawn_requirements<Producer, Environment, false>();
            alignas(needs.operation.alignment)
                std::array<std::byte, needs.operation.bytes>
                    bytes{};

            ext::scope_storage backing{bytes};
            check(ext::try_spawn(backing, detached.get_token(),
                                 std::move(producer), environment)
                      .has_value());

            check(backing.idle() != deferred);
            if (deferred) {
              check(eager_queue.run_one() && backing.idle());
            }
          };
          auto probe = ex::read_env([&](const auto &producer_env) noexcept {
            check(outer.try_join_from(producer_env).has_value());
            check(inner.try_join_from(producer_env).has_value());
            check(detached.try_join_from(producer_env) ==
                  std::unexpected(error::self_dependency));
          });
          spawn(probe, env);

          auto composed = ex::let_value(
              ex::schedule(eager_queue.get_scheduler()), [&]() noexcept {
                return ex::read_env([&](const auto &producer_env) noexcept {
                  retained_outer = outer.try_join_from(producer_env) ==
                                   std::unexpected(error::self_dependency);
                  retained_inner = inner.try_join_from(producer_env) ==
                                   std::unexpected(error::self_dependency);
                  check(detached.try_join_from(producer_env) ==
                        std::unexpected(error::self_dependency));
                });
              });
          spawn(std::move(composed), env, true);

          unsigned custom_holds = 0;
          ex::detail::joined_env<opaque_retirement_environment, decltype(env)>
              replaced_plan{{custom_holds}, env};
          spawn(ex::let_value(ex::just(), [probe]() noexcept { return probe; }),
                replaced_plan);
          check(custom_holds == 1);
          auto transformed = ext::write_env(
              ex::let_value(
                  ex::just(),
                  [&]() noexcept {
                    return ex::read_env([&](const auto &producer_env) noexcept {
                      check(outer.try_join_from(producer_env) ==
                            std::unexpected(error::self_dependency));
                      check(inner.try_join_from(producer_env) ==
                            std::unexpected(error::self_dependency));
                      check(detached.try_join_from(producer_env) ==
                            std::unexpected(error::self_dependency));
                      check(
                          independent.try_join_from(producer_env).has_value());
                    });
                  }),
              opaque_retirement_environment{custom_holds});
          spawn(std::move(transformed), env);
          check(custom_holds == 2);

          checked = true;
        });
      });
  auto nested = outer.get_token().nest(inner.get_token().nest(std::move(work)));

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(nested), empty_receiver>();

  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage backing{bytes};
  auto child = ex::try_prepare_static_connection(backing, std::move(nested),
                                                 empty_receiver{&delivered});
  check(child.has_value());
  ex::start(*child);

  check(!checked);
  // Create the thread before disabling allocation in the checked paths.
  std::latch ready(1);

  std::latch go(1);
  std::jthread worker([&] {
    ready.count_down();

    go.wait();

    check(child_queue.run_one());
  });
  ready.wait();

  erased_test::fail_ordinary_allocation = true;

  go.count_down();

  worker.join();

  erased_test::fail_ordinary_allocation = false;

  check(checked && delivered == 1);

  child->reset();

  check(backing.idle());

  for (auto *scope : {&outer, &independent, &detached}) {
    auto prepared = scope->try_join_from(ex::empty_env{});
    check(prepared.has_value());

    bool joined = false;
    auto join = ex::connect(*prepared, join_receiver<>{{}, &joined});
    ex::start(join);

    check(joined);
  }

  bool inner_joined = false;
  auto join = ex::connect(inner.join(), join_receiver<>{{}, &inner_joined});
  ex::start(join);

  check(inner_joined);
  if (!retained_outer || !retained_inner) {
    std::fprintf(
        stderr,
        "eager control missed retained dependency: simple=%d counting=%d\n",
        !retained_outer, !retained_inner);
    std::abort();
  }
}

struct immovable_environment {
  immovable_environment() = default;
  immovable_environment(immovable_environment &&) = delete;
};

template <bool Borrowed> struct category_receiver {
  using receiver_concept = ex::receiver_t;
  int *result;
  immovable_environment *environment;

  decltype(auto) get_env() const noexcept {
    if constexpr (Borrowed) {
      return std::move(*environment);
    } else {
      return immovable_environment{};
    }
  }
  void set_value() && noexcept { *result = 1; }
  void set_stopped() && noexcept { *result = -1; }
};

template <bool Borrowed> void nesting_preserves_environment_category() {
  ext::counting_scope scope;

  immovable_environment environment;

  int outcome = 0;

  auto child = scope.get_token().nest(ex::just());

  using Receiver = category_receiver<Borrowed>;

  constexpr auto needs =
      *ex::static_connection_requirements<decltype(child), Receiver>();
  alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  auto operation = ex::try_prepare_static_connection(
      storage, std::move(child), Receiver{&outcome, &environment});
  check(operation.has_value());
  ex::start(*operation);
  check(outcome == 1);
  operation->reset();
  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);
}

void closed_nest_and_cancellation(bool use_scope_stop) {
  ext::counting_scope scope;

  ex::manual_execution_context queue;

  sched_flow::inplace_stop_source external;

  auto source = ex::schedule(queue.get_scheduler());
  auto accepted = scope.get_token().nest(source);
  scope.close();

  auto rejected_copy = accepted;

  auto rejected = ext::nest(source, scope.get_token());
  auto run = [&](auto &&nested, bool should_queue) {
    using Source = decltype(nested);

    constexpr auto needs =
        *ex::static_connection_requirements<Source, empty_receiver>();
    alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
    ex::static_operation_storage storage{bytes};
    int result = 0;
    auto operation = ex::try_prepare_static_connection(
        storage, std::forward<decltype(nested)>(nested),
        empty_receiver{&result, external.get_token()});
    check(operation.has_value());
    ex::start(*operation);
    if (should_queue) {
      check(result == 0);

      if (use_scope_stop) {
        check(scope.request_stop());
      } else {
        check(external.request_stop());
      }

      check(queue.run_one());
    }

    check(result == -1 && !queue.run_one());
  };
  run(accepted, false); // Non-consuming connection requires a new association.
  run(std::move(rejected_copy), false);
  run(std::move(rejected), false);
  run(std::move(accepted), true); // The existing association survives closure.
  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);
}

void checked_spawn_rejects_before_start() {
  ext::simple_counting_scope scope;

  ex::manual_execution_context queue;
  auto work = ex::schedule(queue.get_scheduler());

  using Source = decltype(work);

  constexpr auto needs =
      *ext::spawn_future_requirements<Source &, ex::empty_env, false>();

  alignas(needs.operation.alignment)
      std::array<std::byte, needs.operation.bytes + 1>
          bytes{};

  alignas(needs.result.alignment) std::array<std::byte, needs.result.bytes>
      cache_bytes{};

  ext::scope_storage short_storage{
      std::span{bytes}.first(needs.operation.bytes - 1)};
  ext::scope_storage misaligned{std::span{bytes}.subspan(1)};
  ext::scope_storage operation(bytes);

  ext::scope_storage result(cache_bytes);

  const auto token = scope.get_token();
  auto short_spawn = ext::try_spawn_future(short_storage, result, token, work);
  auto misaligned_spawn =
      ext::try_spawn_future(misaligned, result, token, work);

  check(!short_spawn &&
        short_spawn.error().code == ext::scope_prepare_errc::short_backing);

  check(!misaligned_spawn && misaligned_spawn.error().code ==
                                 ext::scope_prepare_errc::misaligned_backing);

  check(!queue.run_one() && result.idle());
  {
    auto accepted = ext::try_spawn_future(operation, result, token, work);
    check(accepted.has_value() && !operation.idle() && !result.idle());
    auto busy = ext::try_spawn_future(operation, result, token, work);
    check(!busy && busy.error().code == ext::scope_prepare_errc::busy);

    int outcome = 0;

    sched_flow::inplace_stop_source consumer_stop;
    auto await =
        ex::connect(std::move(*accepted),
                    empty_receiver{&outcome, consumer_stop.get_token()});
    ex::start(await);

    check(consumer_stop.request_stop());

    check(outcome == 0 && !operation.idle());
    check(queue.run_one() && outcome == -1 && operation.idle());
  }

  check(result.idle());

  scope.close();

  auto rejected = ext::try_spawn_future(operation, result, token, work);
  check(!rejected && rejected.error().code == ext::scope_prepare_errc::closed);

  check(operation.idle() && result.idle() && !queue.run_one());

  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);
}

void checked_detached_spawn() {
  ext::counting_scope scope;

  bool ran = false;
  auto work = ex::let_value(ex::just(), [&]() noexcept {
    ran = true;
    return ex::just();
  });

  constexpr auto needs = *ext::spawn_requirements<decltype(work)>();

  static_assert(needs.result.bytes == 0);

  alignas(needs.operation.alignment)
      std::array<std::byte, needs.operation.bytes>
          bytes{};
  ext::scope_storage operation(bytes);

  erased_test::fail_ordinary_allocation = true;

  check(ext::try_spawn(operation, scope.get_token(), std::move(work))
            .has_value());
  check(ran && operation.idle());

  erased_test::fail_ordinary_allocation = false;

  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);
}

#ifndef TEST_WITHOUT_EXCEPTIONS
void failed_hosted_spawn_releases_provisional_association() {
  ext::simple_counting_scope scope;

  erased_test::fail_ordinary_allocation = true;

  bool failed = false;
  try {
    check(!ext::spawn(scope.get_token(), ex::just()).has_value());
  } catch (const std::bad_alloc &) {
    failed = true;
  }

  erased_test::fail_ordinary_allocation = false;

  check(failed);
  // Neither allocation nor association acceptance succeeded; no join is owed.
}

void hosted_spawn() {
  ext::simple_counting_scope scope;

  ex::manual_execution_context queue;

  int ran = 0;
  auto spawned = ext::spawn(
      scope.get_token(),
      ext::finally_always(
          ex::when_all(ex::schedule(queue.get_scheduler()), ex::just()),
          ex::then(ex::just(), [&]() noexcept { ++ran; })));
  check(spawned.has_value() && ran == 0);

  auto future = ext::spawn_future(scope.get_token(),
                                  ex::just(std::make_unique<int>(40), 2));
  check(future.has_value() && queue.run_one() && ran == 1);

  bool joined = false;
  auto join = ex::connect(scope.join(), join_receiver<>{{}, &joined});
  ex::start(join);

  check(joined);

  int value = 0;
  auto result = ex::connect(std::move(*future), result_receiver{&value});
  ex::start(result);

  check(value == 42);
}
#endif

} // namespace

int main() {
  static_assert(ext::async_scope<ext::simple_counting_scope>);

  static_assert(ext::async_scope<ext::counting_scope>);

  independent_result();

  deferred_join_waits_for_destruction(false);

  deferred_join_waits_for_destruction(true);

  deferred_join_waits_for_destruction<true>(false);

  deferred_join_waits_for_destruction<true>(true);

  checked_join_snapshot_compatibility();

  checked_join_from_overlay<ext::simple_counting_scope, false>();

  checked_join_from_overlay<ext::simple_counting_scope, true>();

  checked_join_from_overlay<ext::counting_scope, false>();

  checked_join_from_overlay<ext::counting_scope, true>();

  checked_join_from_nested_work();

  closed_nest_and_cancellation(false);

  closed_nest_and_cancellation(true);

  nesting_preserves_environment_category<false>();

  nesting_preserves_environment_category<true>();

  checked_spawn_rejects_before_start();

  checked_detached_spawn();
#ifndef TEST_WITHOUT_EXCEPTIONS
  failed_hosted_spawn_releases_provisional_association();

  hosted_spawn();
#endif
}

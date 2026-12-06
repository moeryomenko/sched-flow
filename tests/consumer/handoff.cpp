#include <sched-flow/ext/cleanup.hpp>
#include <sched-flow/ext/handoff.hpp>
#include <sched-flow/ext/scope.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/io.hpp>
#include <sched-flow/static-connect.hpp>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

namespace {

namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;
namespace io = sched_flow::io;
namespace memory = sched_flow::memory;

void check(bool condition) {
  if (!condition) {
    std::abort();
  }
}

template <class Signature> struct declared_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<Signature>;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    void start() & noexcept { std::terminate(); }
  };
  template <class R> auto connect(R &&) && noexcept -> operation<R> {
    return {};
  }
};

struct throwing_move {
  throwing_move() = default;
  throwing_move(throwing_move &&) noexcept(false);
};

template <class Signature>
using handoff_of = decltype(ext::deliver_on_preserving(
    declared_sender<Signature>{}, ex::inline_scheduler{}));

static_assert(!ex::sender_in<handoff_of<ex::set_value_t(int &)>>);
static_assert(!ex::sender_in<handoff_of<ex::set_value_t(int &&)>>);
static_assert(!ex::sender_in<handoff_of<ex::set_value_t(int *)>>);
static_assert(!ex::sender_in<handoff_of<ex::set_value_t(std::string_view)>>);
static_assert(!ex::sender_in<handoff_of<ex::set_value_t(std::span<int>)>>);
static_assert(
    !ex::sender_in<handoff_of<ex::set_value_t(std::tuple<int, int &>)>>);
static_assert(!ex::sender_in<handoff_of<ex::set_error_t(throwing_move)>>);
static_assert(!ex::sender_in<handoff_of<ex::set_value_t(throwing_move)>>);
static_assert(ex::sender_in<handoff_of<ex::set_error_t(io::io_error)>>);
static_assert(
    ex::sender_in<handoff_of<ex::set_value_t(io::owned_read_result)>>);

struct scheduler_failure {
  int number;
};

struct throwing_cause {
  throwing_cause() = default;
  throwing_cause(const throwing_cause &) {
    throw std::runtime_error("delivery cause capture");
  }
};

enum class delivery : std::uint8_t { success, error, stopped, throwing_error };

struct test_scheduler {
  using scheduler_concept = ex::scheduler_t;
  delivery result;
  bool *connected;

  bool operator==(const test_scheduler &) const = default;

  struct sender;
  sender schedule() const noexcept;
};

struct test_scheduler::sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<
      ex::set_value_t(), ex::set_error_t(std::unique_ptr<scheduler_failure>),
      ex::set_error_t(const throwing_cause &), ex::set_stopped_t()>;

  test_scheduler target;
  test_scheduler
  query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept {
    return target;
  }
  const sender &get_env() const noexcept { return *this; }

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    delivery result;
    R receiver;

    void start() & noexcept {
      static_assert(std::same_as<sched_flow::stop_token_of_t<ex::env_of_t<R>>,
                                 sched_flow::never_stop_token>);
      switch (result) {
      case delivery::success:
        ex::set_value(std::move(receiver));

        break;
      case delivery::error:
        ex::set_error(std::move(receiver),
                      std::make_unique<scheduler_failure>(7));

        break;
      case delivery::stopped:
        ex::set_stopped(std::move(receiver));

        break;
      case delivery::throwing_error: {
        const throwing_cause cause;
        ex::set_error(std::move(receiver), cause);

        break;
      }
      }
    }
  };

  template <class R> auto connect(R receiver) const noexcept -> operation<R> {
    *target.connected = true;
    return {target.result, std::move(receiver)};
  }
};

test_scheduler::sender test_scheduler::schedule() const noexcept {
  return {*this};
}

using value_packet = std::tuple<ex::set_value_t, std::unique_ptr<int>>;
using read_packet = std::tuple<ex::set_value_t, io::owned_read_result>;
using error_packet = std::tuple<ex::set_error_t, io::io_error>;
using stopped_packet = std::tuple<ex::set_stopped_t>;
using failed_delivery =
    std::tuple<ex::set_error_t, std::unique_ptr<scheduler_failure>>;

struct result_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(std::unique_ptr<int>),
                                ex::set_value_t(io::owned_read_result),
                                ex::set_error_t(io::io_error),
                                ex::set_stopped_t()>;
  delivery source_result;
  bool *delivery_connected;
  memory::lease buffer;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    delivery source_result;
    bool *delivery_connected;
    memory::lease buffer;
    R receiver;
    void start() & noexcept {
      static_assert(std::same_as<sched_flow::stop_token_of_t<ex::env_of_t<R>>,
                                 sched_flow::inplace_stop_token>);

      check(*delivery_connected);
      if (sched_flow::get_stop_token(ex::get_env(receiver)).stop_requested()) {
        ex::set_stopped(std::move(receiver));
        return;
      }
      switch (source_result) {
      case delivery::success:
        ex::set_value(std::move(receiver), std::make_unique<int>(11));

        break;
      case delivery::error:
        ex::set_error(
            std::move(receiver),
            io::io_error{.operation = io::operation_kind::write,
                         .confirmed_bytes = 4096,
                         .effects = io::effect_state::confirmed_prefix});

        break;
      case delivery::stopped:
        ex::set_stopped(std::move(receiver));

        break;
      case delivery::throwing_error:
        ex::set_value(std::move(receiver),
                      io::owned_read_result{std::move(buffer), 0, 4});

        break;
      }
    }
  };

  template <class R> auto connect(R receiver) && noexcept -> operation<R> {
    return {source_result, delivery_connected, std::move(buffer),
            std::move(receiver)};
  }
};

template <class E> struct error_type;
template <class E> struct error_type<ex::set_error_t(E)> {
  using type = E;
};

using handoff = decltype(ext::deliver_on_preserving(
    std::declval<result_sender>(), std::declval<test_scheduler>()));

template <class... Sigs>
auto pick_envelope(ex::completion_signatures<Sigs...>) -> typename error_type<
    std::tuple_element_t<sizeof...(Sigs) - 1, std::tuple<Sigs...>>>::type;

struct stop_env {
  sched_flow::inplace_stop_token token;
  auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
};

using envelope = decltype(pick_envelope(
    ex::completion_signatures_of_t<handoff, stop_env>()));
static_assert(std::is_nothrow_move_constructible_v<envelope>);
static_assert(std::is_nothrow_move_assignable_v<envelope>);
static_assert(!std::is_copy_constructible_v<envelope>);
static_assert(
    std::same_as<ex::completion_signatures_of_t<handoff, stop_env>,
                 ex::completion_signatures<
                     ex::set_value_t(std::unique_ptr<int>),
                     ex::set_value_t(io::owned_read_result),
                     ex::set_error_t(io::io_error), ex::set_stopped_t(),
                     ex::set_error_t(envelope)>>);

template <class Tag, class S>
concept has_completion_scheduler = requires(const S &source) {
  ex::get_completion_scheduler<Tag>(ex::get_env(source));
};

static_assert(has_completion_scheduler<ex::set_value_t, handoff>);
static_assert(!has_completion_scheduler<ex::set_error_t, handoff>);

struct result_receiver {
  using receiver_concept = ex::receiver_t;
  stop_env env;
  int *result;
  std::optional<envelope> *failure;

  stop_env get_env() const noexcept { return env; }
  void set_value(std::unique_ptr<int> value) && noexcept { *result = *value; }
  void set_value(io::owned_read_result &&) && noexcept { *result = 1; }
  void set_error(io::io_error error) && noexcept {
    *result = -static_cast<int>(error.confirmed_bytes);
  }
  void set_error(envelope error) && noexcept {
    failure->emplace(std::move(error));
  }
  void set_stopped() && noexcept { *result = -1; }
};

template <class S, class R>
concept statically_preparable =
    requires { ex::static_connection_requirements<S, R>(); };

static_assert(!statically_preparable<handoff, result_receiver>);

envelope &require_failure(std::optional<envelope> &failure) noexcept {
  if (!failure) {
    std::abort();
  }

  return *failure;
}

bool run(delivery source_result, delivery target_result, int &result,
         std::optional<envelope> &failure,
         sched_flow::inplace_stop_token token = {}, memory::lease buffer = {}) {
  bool target_connected = false;
  auto state = ex::connect(
      ext::deliver_on_preserving(
          result_sender{source_result, &target_connected, std::move(buffer)},
          test_scheduler{target_result, &target_connected}),
      result_receiver{{token}, &result, &failure});
  check(target_connected);

  ex::start(state);

  return failure.has_value();
}

void successful_delivery_preserves_all_channels() {
  int result = 0;

  std::optional<envelope> failure;
  check(!run(delivery::success, delivery::success, result, failure));
  check(result == 11);
  check(!run(delivery::error, delivery::success, result, failure));
  check(result == -4096);
  check(!run(delivery::stopped, delivery::success, result, failure));
  check(result == -1);
}

void failed_delivery_retains_source_after_operation_destruction() {
  int result = 0;

  std::optional<envelope> failure;
  check(run(delivery::success, delivery::error, result, failure));
  check(*std::get<1>(std::get<value_packet>(
            require_failure(failure).source_outcome())) == 11);
  check(std::get<1>(std::get<failed_delivery>(require_failure(failure).cause()))
            ->number == 7);
  failure.reset();
  check(run(delivery::error, delivery::stopped, result, failure));
  auto &error = std::get<1>(
      std::get<error_packet>(require_failure(failure).source_outcome()));

  check(error.confirmed_bytes == 4096);
  check(error.effects == io::effect_state::confirmed_prefix);

  check(
      std::holds_alternative<stopped_packet>(require_failure(failure).cause()));
  failure.reset();

  sched_flow::inplace_stop_source stop;
  stop.request_stop();
  check(run(delivery::success, delivery::throwing_error, result, failure,
            stop.get_token()));
  check(std::holds_alternative<stopped_packet>(
      require_failure(failure).source_outcome()));
  try {
    std::rethrow_exception(
        std::get<std::exception_ptr>(require_failure(failure).cause()));
  } catch (const std::runtime_error &error) {
    check(std::string_view(error.what()) == "delivery cause capture");
  }
}

void retained_read_keeps_root_charge_until_envelope_release() {
  memory::root_account root;
  check(root.configure(64, 16, 1).has_value());
  memory::unit_slot slot(root);

  std::array<std::byte, 64> bytes{};
  const memory::reserve_request request{&slot, bytes, bytes.size()};

  memory::reservation pending;
  check(root.try_reserve(std::span{&request, 1}, std::span{&pending, 1})
            .has_value());
  auto buffer = pending.materialize();
  const auto identity = buffer.identity();

  int result = 0;

  std::optional<envelope> failure;
  check(run(delivery::throwing_error, delivery::throwing_error, result, failure,
            {}, std::move(buffer)));
  auto retained = std::move(require_failure(failure));
  failure.reset();

  const auto &read =
      std::get<1>(std::get<read_packet>(retained.source_outcome()));

  check(read.buffer.identity() == identity);
  check(read.view()->data() == bytes.data());
  check(root.try_usage()->retained == bytes.size());
  {
    auto last_owner = std::move(retained);

    check(root.try_usage()->retained == bytes.size());
  }

  check(slot.idle());

  check(root.try_usage()->retained == 0);
}

struct read_resource {
  memory::lease buffer;
  bool use_destroyed = false;
  bool released = false;
};

struct deferred_read {
  void *state = nullptr;
  void (*complete)(void *) noexcept = nullptr;
  ex::manual_execution_context *join_queue = nullptr;
};

struct borrowed_read {
  using sender_concept = ex::sender_t;
  using completion_signatures =
      ex::completion_signatures<ex::set_value_t(io::owned_read_result)>;

  read_resource *resource;
  deferred_read *deferred = nullptr;

  template <class R> struct operation {
    using operation_state_concept = ex::operation_state_t;
    read_resource *resource;
    deferred_read *deferred;
    R receiver;

    ~operation() {
      check(!resource->released);
      if (deferred != nullptr && deferred->join_queue != nullptr) {
        check(!deferred->join_queue->run_one());
      }

      resource->use_destroyed = true;
    }

    void start() & noexcept {
      if (deferred != nullptr) {
        deferred->state = this;
        deferred->complete = [](void *state) noexcept {
          static_cast<operation *>(state)->deliver();
        };

        return;
      }

      deliver();
    }

    void deliver() noexcept {
      ex::set_value(std::move(receiver),
                    io::owned_read_result{resource->buffer, 0, 4});
    }
  };

  template <class R> auto connect(R receiver) const noexcept -> operation<R> {
    return {resource, deferred, std::move(receiver)};
  }
};

using resource_handoff = decltype(ext::deliver_on_preserving(
    std::declval<borrowed_read>(),
    std::declval<ex::manual_execution_context &>().get_scheduler()));
using resource_failure =
    decltype(pick_envelope(ex::completion_signatures_of_t<resource_handoff>()));

struct resource_receiver {
  using receiver_concept = ex::receiver_t;
  bool *released;
  std::optional<resource_failure> *failure;
  memory::lease *value;

  void set_value(io::owned_read_result &&result) && noexcept {
    check(*released);
    *value = std::move(result.buffer);
  }
  void set_error(resource_failure error) && noexcept {
    check(*released);
    failure->emplace(std::move(error));
  }
  void set_error(const std::exception_ptr &) && noexcept { std::abort(); }
};

void cleanup_retires_handoff_before_release(bool target_closed) {
  memory::root_account root;
  check(root.configure(64, 16, 1).has_value());
  memory::unit_slot slot(root);

  std::array<std::byte, 64> bytes{};
  const memory::reserve_request request{&slot, bytes, bytes.size()};

  memory::reservation pending;
  check(root.try_reserve(std::span{&request, 1}, std::span{&pending, 1})
            .has_value());
  auto lease = pending.materialize();
  const auto identity = lease.identity();

  ex::manual_execution_context target;
  if (target_closed) {
    target.finish();
  }

  bool released = false;

  std::optional<resource_failure> failure;

  memory::lease value;
  {
    auto work = ext::with_resource(
        ex::just(read_resource{std::move(lease)}),
        [&target](read_resource &resource) {
          return ext::deliver_on_preserving(borrowed_read{&resource},
                                            target.get_scheduler());
        },
        [&released](read_resource &resource) noexcept {
          return ex::then(ex::just(), [&released, &resource]() noexcept {
            check(resource.use_destroyed);
            resource.released = true;
            released = true;

            resource.buffer.reset();
          });
        });
    auto operation = ex::connect(
        std::move(work), resource_receiver{&released, &failure, &value});
    ex::start(operation);

    if (!target_closed) {
      check(!released);

      check(target.run_one());
    }

    check(released);
  }

  check(root.try_usage()->retained == bytes.size());

  if (target_closed) {
    check(!value);

    if (!failure) {
      std::abort();
    }

    const auto &read =
        std::get<1>(std::get<read_packet>(failure->source_outcome()));

    check(read.buffer.identity() == identity);
    check(read.view()->data() == bytes.data());

    failure.reset();
  } else {
    check(!failure);

    check(value.identity() == identity);
    value.reset();
  }

  check(slot.idle());

  check(root.try_usage()->retained == 0);
}

struct scoped_read_result {
  ex::manual_execution_context &join_queue;
  read_resource &resource;
  void *facade = nullptr;
  void (*reset_facade)(void *) noexcept = nullptr;
  bool tail_finished = false;
  bool joined = false;
  std::optional<resource_failure> failure;
};

struct scoped_read_receiver {
  using receiver_concept = ex::receiver_t;
  scoped_read_result &out;

  void set_value(io::owned_read_result &&) && noexcept { std::abort(); }
  void set_stopped() && noexcept { std::abort(); }
  void set_error(resource_failure error) && noexcept {
    out.failure.emplace(std::move(error));
    out.reset_facade(out.facade);
    check(!out.resource.use_destroyed);
    check(!out.joined && !out.join_queue.run_one());
    out.tail_finished = true;
  }
};

struct scoped_join_receiver {
  using receiver_concept = ex::receiver_t;
  scoped_read_result &out;

  struct env {
    decltype(std::declval<ex::manual_execution_context &>()
                 .get_scheduler()) scheduler;
    auto query(ex::get_scheduler_t) const noexcept { return scheduler; }
  };

  env get_env() const noexcept { return {out.join_queue.get_scheduler()}; }
  void set_value() && noexcept {
    check(out.tail_finished && out.resource.use_destroyed);
    out.joined = true;
  }
  void set_error(ext::scope_join_error) && noexcept { std::abort(); }
};

void scope_join_waits_for_failed_handoff_retirement() {
  memory::root_account root;
  check(root.configure(64, 16, 1).has_value());
  memory::unit_slot slot(root);

  std::array<std::byte, 64> bytes{};
  const memory::reserve_request request{&slot, bytes, bytes.size()};

  memory::reservation pending;
  check(root.try_reserve(std::span{&request, 1}, std::span{&pending, 1})
            .has_value());
  read_resource resource{pending.materialize()};

  const auto identity = resource.buffer.identity();

  ex::manual_execution_context target;
  target.finish();

  ex::manual_execution_context join_queue;
  scoped_read_result out{join_queue, resource, nullptr, nullptr,
                         false,      false,    {}};
  deferred_read deferred{.join_queue = &join_queue};

  ext::simple_counting_scope scope;
  auto work = scope.get_token().nest(ext::deliver_on_preserving(
      borrowed_read{&resource, &deferred}, target.get_scheduler()));

  using Operation = ex::connect_result_t<decltype(work), scoped_read_receiver>;

  struct connection {
    decltype(work) &source;
    scoped_read_result &result;
    operator Operation() && {
      return ex::connect(std::move(source), scoped_read_receiver{result});
    }
  };

  std::optional<Operation> operation;
  out.facade = &operation;
  out.reset_facade = [](void *facade) noexcept {
    static_cast<std::optional<Operation> *>(facade)->reset();
  };

  ex::start(operation.emplace(connection{work, out}));

  scope.close();
  auto join = ex::connect(scope.join(), scoped_join_receiver{out});
  ex::start(join);

  check(!out.joined && !join_queue.run_one());

  check(deferred.complete != nullptr);
  deferred.complete(deferred.state);

  check(!operation && out.tail_finished && resource.use_destroyed);
  check(join_queue.run_one() && out.joined);

  resource.buffer.reset();

  check(root.try_usage()->retained == bytes.size());

  if (!out.failure) {
    std::abort();
  }

  const auto &read =
      std::get<1>(std::get<read_packet>(out.failure->source_outcome()));

  check(read.buffer.identity() == identity);
  check(read.view()->data() == bytes.data());

  out.failure.reset();

  check(slot.idle());

  check(root.try_usage()->retained == 0);
}

struct value_receiver {
  using receiver_concept = ex::receiver_t;
  stop_env env;
  int *result;

  stop_env get_env() const noexcept { return env; }
  void set_value(int value) && noexcept { *result = value; }
  template <class E> void set_error(E &&) && noexcept { std::abort(); }
};

void downstream_stop_does_not_cancel_queued_delivery() {
  ex::manual_execution_context target;

  sched_flow::inplace_stop_source stop;

  int result = 0;
  auto state = ex::connect(
      ext::deliver_on_preserving(ex::just(13), target.get_scheduler()),
      value_receiver{{stop.get_token()}, &result});
  ex::start(state);

  check(result == 0);

  check(stop.request_stop());

  check(target.run_one());

  check(result == 13);

  check(!target.run_one());
}

} // namespace

int main() try {
  successful_delivery_preserves_all_channels();

  failed_delivery_retains_source_after_operation_destruction();

  retained_read_keeps_root_charge_until_envelope_release();

  cleanup_retires_handoff_before_release(false);

  cleanup_retires_handoff_before_release(true);

  scope_join_waits_for_failed_handoff_retirement();

  downstream_stop_does_not_cancel_queued_delivery();
} catch (...) {
  return EXIT_FAILURE;
}

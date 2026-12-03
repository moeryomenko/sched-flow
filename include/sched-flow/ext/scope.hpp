#pragma once

#include <sched-flow/hosted.hpp>
#include <sched-flow/static-connect.hpp>

#include <atomic>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <variant>

namespace sched_flow::ext {

enum class scope_join_error : std::uint8_t { delivery_failed };
enum class scope_join_prepare_error : std::uint8_t { self_dependency };

namespace scope_detail {

namespace ex = execution;
namespace core = execution::detail;

struct join_waiter {
  void *state;
  void (*deliver)(void *) noexcept;
};

class scope_state {
public:
  ~scope_state() {
    if (count_ != 0 || (used_ && !joined_)) {
      std::terminate();
    }
  }

  bool acquire() noexcept {
    const std::lock_guard lock(mutex_);
    if (closed_ || joined_) {
      return false;
    }
    increment();
    return true;
  }

  void accept() noexcept {
    const std::lock_guard lock(mutex_);
    used_ = true;
  }

  // A tail extends an existing obligation and does not reopen admission.
  void acquire_tail() noexcept {
    const std::lock_guard lock(mutex_);
    if (count_ == 0) {
      std::terminate();
    }
    increment();
  }

  void release() noexcept {
    join_waiter waiter{};
    {
      const std::lock_guard lock(mutex_);
      if (--count_ == 0 && waiter_.deliver != nullptr) {
        joined_ = true;
        waiter = std::exchange(waiter_, {});
      }
    }
    if (waiter.deliver != nullptr) {
      waiter.deliver(waiter.state);
    }
  }

  void close() noexcept {
    const std::lock_guard lock(mutex_);
    closed_ = true;
  }

  // True selects inline delivery. Otherwise the final release owns delivery.
  bool begin_join(join_waiter waiter) noexcept {
    const std::lock_guard lock(mutex_);
    if (joined_ || waiter_.deliver != nullptr) {
      std::terminate();
    }
    if (count_ == 0) {
      joined_ = true;
      return true;
    }
    waiter_ = waiter;
    return false;
  }

  bool begin_stop() noexcept {
    const std::lock_guard lock(mutex_);
    if (joined_) {
      return false;
    }
    increment();
    return true;
  }

private:
  void increment() noexcept {
    if (count_ == std::numeric_limits<std::size_t>::max()) {
      std::terminate();
    }
    ++count_;
  }

  core::hosted_mutex mutex_;
  std::size_t count_ = 0;
  join_waiter waiter_{};
  bool used_ = false;
  bool closed_ = false;
  bool joined_ = false;
};

class association {
public:
  association() noexcept = default;
  explicit association(scope_state *state) noexcept : state_(state) {}
  association(association &&other) noexcept
      : state_(std::exchange(other.state_, nullptr)) {}
  association &operator=(association &&) = delete;
  ~association() {
    if (state_ != nullptr) {
      state_->release();
    }
  }

  explicit operator bool() const noexcept { return state_ != nullptr; }

  void accept() const noexcept {
    if (state_ != nullptr) {
      state_->accept();
    }
  }

  scope_state *state() const noexcept { return state_; }

  static association acquire(scope_state *state) noexcept {
    return association(state != nullptr && state->acquire() ? state : nullptr);
  }

  association duplicate() const noexcept { return acquire(state_); }

  void take(association &other) noexcept {
    state_ = std::exchange(other.state_, nullptr);
  }

  association tail() const noexcept {
    state_->acquire_tail();
    return association(state_);
  }

private:
  scope_state *state_ = nullptr;
};

// Neither source belongs to the bridge. A callback can destroy its operation
// on its own notification thread without invalidating either stop source.
template <class External> struct combined_stop_token {
  inplace_stop_token scope;
  External external;

  bool operator==(const combined_stop_token &) const = default;
  bool stop_requested() const noexcept {
    return scope.stop_requested() || external.stop_requested();
  }
  bool stop_possible() const noexcept {
    return scope.stop_possible() || external.stop_possible();
  }

  template <class Fn> class callback_type {
    struct notify {
      callback_type *self;
      void operator()() const noexcept {
        if (!self->called_.exchange(true, std::memory_order_relaxed)) {
          std::forward<Fn>(self->callback_)();
        }
      }
    };

    using ExternalCallback = stop_callback_for_t<External, notify>;

  public:
    template <class Init>
      requires std::constructible_from<Fn, Init> &&
                   std::constructible_from<ExternalCallback, External, notify>
    explicit callback_type(combined_stop_token token, Init &&init) noexcept(
        std::is_nothrow_constructible_v<Fn, Init> &&
        std::is_nothrow_constructible_v<ExternalCallback, External, notify>)
        : callback_(std::forward<Init>(init)),
          scope_(token.scope, notify{this}),
          external_(std::move(token.external), notify{this}) {}

  private:
    Fn callback_;
    std::atomic<bool> called_{false};
    inplace_stop_callback<notify> scope_;
    ExternalCallback external_;
  };
};

template <class Token> struct stop_environment {
  Token token;
  Token query(get_stop_token_t) const noexcept { return token; }
};

template <class Parent> struct retirement_plan {
  Parent parent;
  scope_state *state;

  auto hold() const noexcept {
    state->acquire_tail();
    return std::tuple(parent.hold(), association(state));
  }
};

template <bool Counting, class Env, bool InheritDependencies = true>
struct nested_env_t {
  scope_state *state;
  inplace_stop_token stop;
  core::forwarding_env<Env> parent;

  auto query(get_stop_token_t) const noexcept
    requires Counting
  {
    return combined_stop_token{stop, get_stop_token(parent.env)};
  }

  auto query(core::scoped_child_retirement_query) const noexcept {
    return retirement_plan{core::child_retirement_plan(parent), state};
  }

  core::scope_match query(core::enclosing_scope_query,
                          const void *scope) const noexcept {
    if (state == scope) {
      return {true};
    }
    if constexpr (InheritDependencies) {
      return {core::depends_on_scope(parent, scope)};
    }
    return {false};
  }

  template <core::forwarding_query_type Query, class... Args>
    requires(!std::same_as<Query, core::scoped_child_retirement_query>) &&
            (!std::same_as<Query, core::enclosing_scope_query>) &&
            (!Counting || !std::same_as<Query, get_stop_token_t>) &&
            requires(const core::forwarding_env<Env> &env, const Query &key,
                     Args &&...args) {
              env.query(key, std::forward<Args>(args)...);
            }
  decltype(auto) query(const Query &key, Args &&...args) const
      noexcept(noexcept(parent.query(key, std::forward<Args>(args)...))) {
    return parent.query(key, std::forward<Args>(args)...);
  }
};

template <bool Counting, class S> class nested_sender;

template <bool Counting, class Env>
using nested_child_env =
    core::child_scope_env<nested_env_t<Counting, Env>, Env>;

template <bool Counting> class token {
public:
  template <ex::sender S>
    requires core::sender_capture<S>
  auto nest(S &&source) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<S>, S>) {
    return nested_sender<Counting, std::decay_t<S>>(associate(), stop_,
                                                    std::forward<S>(source));
  }

  association associate() const noexcept {
    return association::acquire(state_);
  }
  inplace_stop_token stop_token() const noexcept { return stop_; }

private:
  friend struct scope_access;
  token(scope_state &state, inplace_stop_token stop) noexcept
      : state_(&state), stop_(stop) {}

  scope_state *state_;
  inplace_stop_token stop_;
};

struct scope_access {
  template <bool Counting>
  static token<Counting> make_token(scope_state &state,
                                    inplace_stop_token stop = {}) noexcept {
    return token<Counting>(state, stop);
  }
};

template <class Op> union operation_slot {
  operation_slot() noexcept {}
  ~operation_slot() {}
  Op operation;
};

template <bool Counting, class Source, class R>
struct nest_control
    : core::child_control_lifetime<nest_control<Counting, Source, R>,
                                   core::static_storage_env<ex::env_of_t<R>>> {
  using Parent = ex::env_of_t<R>;
  using Env = nested_child_env<Counting, Parent>;
  using ChildReceiver = core::input_receiver_t<Source, Env>;
  using Child = ex::connect_result_t<Source, ChildReceiver>;
  static constexpr auto nested_storage = core::operation_storage<Child>::value;

  template <class Receiver>
  nest_control(
      association association, inplace_stop_token stop, Source &&source,
      Receiver
          &&receiver) noexcept(std::is_nothrow_constructible_v<R, Receiver> &&
                               core::nothrow_routed_sender<Source, Env>)
      : retirement_(core::hold_child_retirement(receiver)),
        association_(std::move(association)), stop_(stop),
        receiver_(std::forward<Receiver>(receiver)) {
    if (association_) {
      ::new (static_cast<void *>(std::addressof(child_.operation)))
          Child(ex::connect(
              std::forward<Source>(source),
              ChildReceiver{
                  this, &ChildReceiver::template routes_for<nest_control>}));
    }
    this->register_retirement(ex::get_env(receiver_));
  }

  ~nest_control() {
    if (association_) {
      std::destroy_at(std::addressof(child_.operation));
    }
  }

  auto child_env() const noexcept -> Env {
    return core::with_held_scopes(
        retirement_, [this]() noexcept -> nested_env_t<Counting, Parent> {
          return {association_.state(), stop_, {ex::get_env(receiver_)}};
        });
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    auto tail = association_.tail();
    auto active = this->pin();
    Channel{}(std::move(receiver_), std::forward<Args>(args)...);
  }

  void start() noexcept {
    if (association_) {
      ex::start(child_.operation);
    } else {
      ex::set_stopped(std::move(receiver_));
    }
  }

private:
  [[no_unique_address]] core::child_retirement_t<ex::env_of_t<R>> retirement_;
  association association_;
  inplace_stop_token stop_;
  R receiver_;
  operation_slot<Child> child_;
};

template <class Source, class Env>
using nest_signatures = ex::transform_completion_signatures_of<
    Source, Env, ex::completion_signatures<ex::set_stopped_t()>>;

template <bool Counting, class S> class nested_sender {
public:
  using sender_concept = ex::sender_t;

  template <class Source>
  nested_sender(
      association association, inplace_stop_token stop,
      Source &&source) noexcept(std::is_nothrow_constructible_v<S, Source>)
      : association_(std::move(association)), stop_(stop),
        source_(std::forward<Source>(source)) {
    association_.accept();
  }

  nested_sender(nested_sender &&other) noexcept(
      std::is_nothrow_move_constructible_v<S>)
      : nested_sender(std::move(other), std::move(other.source_)) {}

  nested_sender(const nested_sender &other) noexcept(
      std::is_nothrow_copy_constructible_v<S>)
    requires std::copy_constructible<S> &&
             (core::execution_exceptions ||
              std::is_nothrow_copy_constructible_v<S>)
      : nested_sender(other.association_.duplicate(), other.stop_,
                      other.source_) {}

  template <
      class Env, class Self,
      class Source = decltype(std::forward_like<Self>(std::declval<S &>())),
      class ChildEnv = nested_child_env<Counting, Env>>
    requires core::routed_sender<Source, ChildEnv> &&
             (core::execution_exceptions ||
              core::nothrow_routed_sender<Source, ChildEnv>)
  auto get_completion_signatures_for_env(this Self &&) noexcept
      -> nest_signatures<Source, ChildEnv> {
    return {};
  }

  template <
      class Self, class R,
      class Source = decltype(std::forward_like<Self>(std::declval<S &>())),
      class Env = ex::env_of_t<std::remove_cvref_t<R>>,
      class ChildEnv = nested_child_env<Counting, Env>>
    requires core::routed_sender<Source, ChildEnv> &&
             ex::receiver_of<R, nest_signatures<Source, ChildEnv>> &&
             std::constructible_from<std::remove_cvref_t<R>, R> &&
             (core::static_storage_env<Env>
                  ? (core::nothrow_routed_sender<Source, ChildEnv> &&
                     std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
                  : core::execution_exceptions)
  auto connect(this Self &&self,
               R &&receiver) noexcept(core::static_storage_env<Env>) {
    using Control = nest_control<Counting, Source, std::remove_cvref_t<R>>;
    auto claim = [&]() noexcept {
      if constexpr (std::same_as<Self, nested_sender>) {
        return std::move(self.association_);
      } else {
        return self.association_.duplicate();
      }
    };
    if constexpr (core::static_storage_env<Env>) {
      auto &storage = core::get_static_storage(ex::get_env(receiver));
      return core::static_state_operation<Control>(
          storage.template construct<Control>(
              false, claim(), self.stop_, std::forward_like<Self>(self.source_),
              std::forward<R>(receiver)));
    } else {
      return core::retained_operation<Control>(
          claim(), self.stop_, std::forward_like<Self>(self.source_),
          std::forward<R>(receiver));
    }
  }

private:
  // Move the association only after the sender capture succeeds.
  nested_sender(nested_sender &&other,
                S &&source) noexcept(std::is_nothrow_move_constructible_v<S>)
      : stop_(other.stop_), source_(std::move(source)) {
    association_.take(other.association_);
  }

  association association_;
  inplace_stop_token stop_;
  S source_;
};

template <class Env>
using join_env_t = core::joined_env<stop_environment<never_stop_token>,
                                    core::forwarding_env<Env>>;

template <class Env>
using join_source_t = ex::schedule_result_t<decltype(ex::get_scheduler(
    std::declval<const std::remove_reference_t<Env> &>()))>;

template <class Env>
concept join_environment = requires {
  typename join_source_t<Env>;
} && core::routed_sender<join_source_t<Env>, join_env_t<Env>>;

using join_signatures =
    ex::completion_signatures<ex::set_value_t(),
                              ex::set_error_t(scope_join_error)>;

template <class R> class join_operation {
  using Env = ex::env_of_t<R>;
  using Source = join_source_t<Env>;
  using Input = core::input_receiver_t<Source, join_env_t<Env>>;
  using Delivery = ex::connect_result_t<Source, Input>;

public:
  using operation_state_concept = ex::operation_state_t;
  static constexpr auto nested_storage =
      core::operation_storage<Delivery>::value;

  template <class Receiver>
  join_operation(scope_state &state, Receiver &&receiver) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      core::nothrow_routed_sender<Source, join_env_t<Env>> &&
      noexcept(ex::schedule(ex::get_scheduler(ex::get_env(receiver)))))
      : scope_(state), receiver_(std::forward<Receiver>(receiver)),
        delivery_(ex::connect(
            ex::schedule(ex::get_scheduler(ex::get_env(receiver_))),
            Input{this, &Input::template routes_for<join_operation>})) {}

  join_operation(join_operation &&) = delete;

  auto child_env() const noexcept -> join_env_t<Env> {
    return {{}, {ex::get_env(receiver_)}};
  }

  template <class Channel, class... Args> void finish(Args &&...) noexcept {
    if constexpr (std::same_as<Channel, ex::set_value_t>) {
      ex::set_value(std::move(receiver_));
    } else {
      ex::set_error(std::move(receiver_), scope_join_error::delivery_failed);
    }
  }

  void start() & noexcept {
    if (scope_.begin_join(
            {this, [](void *self) noexcept {
               ex::start(static_cast<join_operation *>(self)->delivery_);
             }})) {
      ex::set_value(std::move(receiver_));
    }
  }

private:
  scope_state &scope_;
  R receiver_;
  Delivery delivery_;
};

struct join_sender {
  using sender_concept = ex::sender_t;
  scope_state *state;

  template <class Env>
    requires join_environment<Env>
  auto get_completion_signatures_for_env() const noexcept -> join_signatures {
    return {};
  }

  template <class R>
    requires join_environment<ex::env_of_t<std::remove_cvref_t<R>>> &&
             ex::receiver_of<R, join_signatures> &&
             std::constructible_from<std::remove_cvref_t<R>, R> &&
             (core::execution_exceptions ||
              std::is_nothrow_constructible_v<
                  join_operation<std::remove_cvref_t<R>>, scope_state &, R>)
  auto connect(R &&receiver) const
      noexcept(std::is_nothrow_constructible_v<
               join_operation<std::remove_cvref_t<R>>, scope_state &, R>)
          -> join_operation<std::remove_cvref_t<R>> {
    return {*state, std::forward<R>(receiver)};
  }
};

template <class Env>
auto prepare_join(scope_state &state, const Env &env) noexcept
    -> std::expected<join_sender, scope_join_prepare_error> {
  if (core::depends_on_scope(env, &state)) {
    return std::unexpected(scope_join_prepare_error::self_dependency);
  }
  return join_sender{&state};
}

} // namespace scope_detail

class simple_counting_scope {
public:
  auto get_token() noexcept {
    return scope_detail::scope_access::make_token<false>(state_);
  }
  void close() noexcept { state_.close(); }
  auto join() noexcept { return scope_detail::join_sender{&state_}; }
  template <class Env>
  [[nodiscard]] auto try_join_from(const Env &env) noexcept {
    return scope_detail::prepare_join(state_, env);
  }

private:
  scope_detail::scope_state state_;
};

class counting_scope {
public:
  auto get_token() noexcept {
    return scope_detail::scope_access::make_token<true>(state_,
                                                        stop_.get_token());
  }
  void close() noexcept { state_.close(); }
  auto join() noexcept { return scope_detail::join_sender{&state_}; }
  template <class Env>
  [[nodiscard]] auto try_join_from(const Env &env) noexcept {
    return scope_detail::prepare_join(state_, env);
  }

  bool request_stop() noexcept {
    if (!state_.begin_stop()) {
      return false;
    }
    auto tail = scope_detail::association(&state_);
    return stop_.request_stop();
  }

private:
  scope_detail::scope_state state_;
  inplace_stop_source stop_;
};

template <class T>
concept async_scope_token = std::copyable<T> && requires(const T &token) {
  { token.nest(execution::just()) } -> execution::sender;
};

template <class S>
concept async_scope = requires(S &scope) {
  requires async_scope_token<decltype(scope.get_token())>;
  { scope.close() } noexcept;
  { scope.join() } -> execution::sender;
};

template <execution::sender S, async_scope_token Token>
  requires requires(const Token &token, S &&source) {
    token.nest(std::forward<S>(source));
  }
auto nest(S &&source, const Token &token) noexcept(
    noexcept(token.nest(std::forward<S>(source)))) {
  return token.nest(std::forward<S>(source));
}

} // namespace sched_flow::ext

namespace sched_flow::execution::detail {

template <bool Counting, class Env, bool InheritDependencies>
struct stable_scope_plan<
    ext::scope_detail::nested_env_t<Counting, Env, InheritDependencies>> {
  using scope_env =
      ext::scope_detail::nested_env_t<Counting, Env, InheritDependencies>;

  static bool contains(const scope_env &env, const void *scope) noexcept {
    return env.state == scope ||
           lookup_scope<held_plan_scope_query>(env.parent, scope);
  }
};

template <bool Counting, class S>
inline constexpr bool uses_typed_signature_discovery<
    ext::scope_detail::nested_sender<Counting, S>> = true;

template <>
inline constexpr bool
    uses_typed_signature_discovery<ext::scope_detail::join_sender> = true;

template <class R>
struct operation_storage<ext::scope_detail::join_operation<R>> {
  static constexpr auto value =
      ext::scope_detail::join_operation<R>::nested_storage;
};

} // namespace sched_flow::execution::detail

#include <sched-flow/detail/scope-spawn.hpp>

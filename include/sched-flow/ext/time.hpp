#pragma once

#include <sched-flow/hosted.hpp>

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow::ext {

using monotonic_clock = std::chrono::steady_clock;

struct schedule_at_t {
  template <execution::scheduler Scheduler, class Deadline>
    requires std::same_as<Deadline, monotonic_clock::time_point> &&
             requires(const Scheduler &scheduler, Deadline deadline) {
               { scheduler.schedule_at(deadline) } -> execution::sender;
             } &&
             (execution::detail::execution_exceptions ||
              noexcept(std::declval<const Scheduler &>().schedule_at(
                  std::declval<Deadline &>())))
  constexpr auto operator()(const Scheduler &scheduler, Deadline deadline) const
      noexcept(noexcept(scheduler.schedule_at(deadline))) {
    return scheduler.schedule_at(deadline);
  }
};

struct schedule_after_t {
  template <execution::scheduler Scheduler, class Rep, class Period>
    requires requires(const Scheduler &scheduler,
                      std::chrono::duration<Rep, Period> delay) {
      { scheduler.schedule_after(delay) } -> execution::sender;
    } && (execution::detail::execution_exceptions ||
          noexcept(std::declval<const Scheduler &>().schedule_after(
              std::declval<std::chrono::duration<Rep, Period> &>())))
  constexpr auto operator()(const Scheduler &scheduler,
                            std::chrono::duration<Rep, Period> delay) const
      noexcept(noexcept(scheduler.schedule_after(delay))) {
    return scheduler.schedule_after(delay);
  }
};

inline constexpr schedule_at_t schedule_at{};
inline constexpr schedule_after_t schedule_after{};

// Each child's index remains part of its value or error type, even when
// multiple children have identical normalized payload types.
template <std::size_t Index, class Payload> struct indexed_result {
  static constexpr std::size_t index = Index;
  Payload payload;
};

enum class timeout_error : std::uint8_t { expired, timer_unavailable };

namespace time_detail {

namespace ex = execution;
namespace core = execution::detail;

template <class Scheduler, class Duration>
using relative_sender_t = decltype(schedule_after(
    std::declval<const Scheduler &>(), std::declval<Duration>()));

template <class Scheduler, class Duration>
concept capturable_timer =
    requires { typename relative_sender_t<Scheduler, Duration>; } &&
    std::constructible_from<
        std::decay_t<relative_sender_t<Scheduler, Duration>>,
        relative_sender_t<Scheduler, Duration>> &&
    (core::execution_exceptions ||
     std::is_nothrow_constructible_v<
         std::decay_t<relative_sender_t<Scheduler, Duration>>,
         relative_sender_t<Scheduler, Duration>>);

template <class Control, class R, class... Args>
auto connect_control(R &&receiver, Args &&...args) noexcept(
    core::static_storage_env<ex::env_of_t<R>>) {
  if constexpr (core::static_storage_env<ex::env_of_t<R>>) {
    auto &storage = core::get_static_storage(ex::get_env(receiver));

    return core::static_state_operation<Control>(
        storage.template construct<Control>(false, std::forward<R>(receiver),
                                            std::forward<Args>(args)...));
  } else {
    return core::retained_operation<Control>(std::forward<R>(receiver),
                                             std::forward<Args>(args)...);
  }
}

template <class Channel, class... Args> struct completion_record {
  using signature = Channel(Args...);

  template <class... Input>
  explicit completion_record(Input &&...input) noexcept(
      std::is_nothrow_constructible_v<std::tuple<Args...>, Input...>)
      : payload(std::forward<Input>(input)...) {}

  void deliver(auto &receiver) noexcept {
    std::apply(
        [&](auto &&...args) noexcept {
          Channel{}(std::move(receiver), std::move(args)...);
        },
        std::move(payload));
  }

  std::tuple<Args...> payload;
};

template <class Channel, std::size_t I, class Payload> struct indexed_record {
  using result = indexed_result<I, Payload>;
  using signature = Channel(result);

  template <class... Args>
  explicit indexed_record(Args &&...args) noexcept(
      std::is_nothrow_constructible_v<Payload, Args...>)
      : value{Payload(std::forward<Args>(args)...)} {}

  void deliver(auto &receiver) noexcept {
    Channel{}(std::move(receiver), std::move(value));
  }

  result value;
};

using stopped_record = completion_record<ex::set_stopped_t>;

template <bool Timeout, std::size_t I>
using capture_error_record =
    std::conditional_t<Timeout,
                       completion_record<ex::set_error_t, std::exception_ptr>,
                       indexed_record<ex::set_error_t, I, std::exception_ptr>>;

template <bool Timeout, std::size_t I, class Sig> struct race_case {};

template <std::size_t I, class... Args>
  requires std::constructible_from<core::owned_tuple<Args...>, Args...>
struct race_case<false, I, ex::set_value_t(Args...)> {
  using Payload = core::owned_tuple<Args...>;
  using record = indexed_record<ex::set_value_t, I, Payload>;
  static constexpr bool nothrow =
      std::is_nothrow_constructible_v<Payload, Args...>;
};

template <std::size_t I, class E>
  requires std::constructible_from<std::decay_t<E>, E>
struct race_case<false, I, ex::set_error_t(E)> {
  using record = indexed_record<ex::set_error_t, I, std::decay_t<E>>;
  static constexpr bool nothrow =
      std::is_nothrow_constructible_v<std::decay_t<E>, E>;
};

template <std::size_t I> struct race_case<false, I, ex::set_stopped_t()> {
  using record = stopped_record;
  static constexpr bool nothrow = true;
};

template <std::size_t I, class Channel, class... Args>
  requires(I == 0 || std::same_as<Channel, ex::set_error_t>) &&
          std::constructible_from<core::owned_tuple<Args...>, Args...>
struct race_case<true, I, Channel(Args...)> {
  using record = completion_record<Channel, std::decay_t<Args>...>;
  static constexpr bool nothrow =
      std::is_nothrow_constructible_v<core::owned_tuple<Args...>, Args...>;
};

using timeout_record = completion_record<ex::set_error_t, timeout_error>;

template <class Channel>
  requires std::same_as<Channel, ex::set_value_t> ||
           std::same_as<Channel, ex::set_stopped_t>
struct race_case<true, 1, Channel()> {
  using record = timeout_record;
  static constexpr bool nothrow = true;
  static constexpr timeout_error reason =
      std::same_as<Channel, ex::set_value_t> ? timeout_error::expired
                                             : timeout_error::timer_unavailable;
};

template <bool Timeout, std::size_t I, class... Sigs>
  requires(requires { typename race_case<Timeout, I, Sigs>::record; } && ...)
auto race_records(ex::completion_signatures<Sigs...> *) -> core::concatenate_t<
    core::type_list<typename race_case<Timeout, I, Sigs>::record...>,
    std::conditional_t<(race_case<Timeout, I, Sigs>::nothrow && ...),
                       core::type_list<>,
                       core::type_list<capture_error_record<Timeout, I>>>>;

struct race_stop_property {
  inplace_stop_token token;
  auto query(get_stop_token_t) const noexcept { return token; }
};

template <class Env>
using race_stop_env =
    core::joined_env<race_stop_property, core::forwarding_env<Env>>;

template <class Env>
using race_env = core::child_scope_env<race_stop_env<Env>, Env>;

template <bool Timeout, std::size_t I, class Child, class Env>
using child_records = decltype(race_records<Timeout, I>(
    static_cast<ex::completion_signatures_of_t<Child, race_env<Env>> *>(
        nullptr)));

template <bool Timeout, std::size_t I, class... Sigs>
constexpr bool capture_is_nothrow(ex::completion_signatures<Sigs...> *) {
  return (race_case<Timeout, I, Sigs>::nothrow && ...);
}

template <class... Records>
auto result_signatures(core::type_list<Records...> *)
    -> core::unique_signatures<typename Records::signature...>;

struct stop_request {
  void *state;
  void (*notify)(void *) noexcept;
  void operator()() const noexcept { notify(state); }
};

template <class Env>
using downstream_callback =
    stop_callback_for_t<stop_token_of_t<Env>, stop_request>;

template <class Env>
concept nothrow_stop_registration =
    std::is_nothrow_constructible_v<downstream_callback<Env>,
                                    stop_token_of_t<Env>, stop_request> &&
    std::destructible<downstream_callback<Env>>;

template <bool Timeout, class Env, class Sequence, class... Children>
struct race_plan {};

template <bool Timeout, class Env, std::size_t... I, class... Children>
  requires nothrow_stop_registration<Env> &&
           (core::routed_sender<Children, race_env<Env>> && ...) && (requires {
             typename child_records<Timeout, I, Children, Env>;
           } && ...) &&
           (core::execution_exceptions || core::static_storage_env<Env>) &&
           (!core::static_storage_env<Env> ||
            ((core::nothrow_routed_sender<Children, race_env<Env>> && ...) &&
             (capture_is_nothrow<Timeout, I>(
                  static_cast<ex::completion_signatures_of_t<
                      Children, race_env<Env>> *>(nullptr)) &&
              ...)))
struct race_plan<Timeout, Env, std::index_sequence<I...>, Children...> {
  using records =
      core::concatenate_t<core::type_list<stopped_record>,
                          child_records<Timeout, I, Children, Env>...>;
  using signatures =
      decltype(result_signatures(static_cast<records *>(nullptr)));
  using storage = typename core::rebind<core::unique_variant, records>::type;
};

template <class State, std::size_t I> struct race_route {
  State *state;

  auto child_env() const noexcept { return state->child_env(); }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    state->template complete<I, Channel>(std::forward<Args>(args)...);
  }
};

template <class State, std::size_t I, class Child, class Env> struct race_slot {
  using Route = race_route<State, I>;
  using Receiver = core::input_receiver_t<Child, Env>;
  using Operation = ex::connect_result_t<Child, Receiver>;

  race_slot(State *state,
            Child &&child) noexcept(core::nothrow_routed_sender<Child, Env>)
      : route{state},
        operation(ex::connect(
            std::forward<Child>(child),
            Receiver{&route, &Receiver::template routes_for<Route>})) {}

  Route route;
  Operation operation;
};

template <bool Timeout, class S, class R, class Sequence> struct race_control;

template <bool Timeout, class S, class R, std::size_t... I>
struct race_control<Timeout, S, R, std::index_sequence<I...>>
    : core::child_control_lifetime<
          race_control<Timeout, S, R, std::index_sequence<I...>>,
          core::static_storage_env<ex::env_of_t<R>>> {
  using Env = ex::env_of_t<R>;
  template <std::size_t J> using Child = core::sender_part_t<S, J + 2>;
  template <std::size_t J>
  using Slot = race_slot<race_control, J, Child<J>, race_env<Env>>;
  using Plan = race_plan<Timeout, Env, std::index_sequence<I...>, Child<I>...>;

  static constexpr auto nested_storage = [] {
    ex::static_storage_requirements total{0, 1};
    ((total = core::add_storage(
          total, core::operation_storage<typename Slot<I>::Operation>::value)),
     ...);

    return total;
  }();

  template <class Receiver>
  race_control(Receiver &&downstream, S &&source) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      (core::nothrow_routed_sender<Child<I>, race_env<Env>> && ...))
      : scope_retirement_(core::hold_child_retirement(downstream)),
        receiver_(std::forward<Receiver>(downstream)) {
    (std::get<I>(children_).emplace(
         this, std::forward_like<S>(source.template get<I + 2>())),
     ...);
    this->register_retirement(ex::get_env(receiver_));
  }

  auto child_env() const noexcept -> race_env<Env> {
    return core::with_held_scopes(
        scope_retirement_, [&]() noexcept -> race_stop_env<Env> {
          return {{stop_source_.get_token()}, {ex::get_env(receiver_)}};
        });
  }

  void start() noexcept {
    {
      const auto &environment = ex::get_env(receiver_);
      callback_.emplace(
          sched_flow::get_stop_token(environment),
          stop_request{this, [](void *state) noexcept {
                         static_cast<race_control *>(state)->stop();
                       }});
    }

    if constexpr (Timeout) {
      if (authorize(1)) {
        start_child<1>();
        if (authorize(1)) {
          start_child<0>();
        }
      }
    } else if (authorize(sizeof...(I))) {
      (start_child<I>(), ...);
    }

    retire(); // Startup hold also protects inline callback registration.
  }

  void stop() noexcept {
    [[maybe_unused]] auto active = this->pin();
    if (claim(true)) {
      select_stopped();
      retire();
    }
  }

  template <std::size_t J, class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if (claim(false)) {
      using Case = race_case<Timeout, J, Channel(Args && ...)>;

      using Record = typename Case::record;
      if constexpr (requires { Case::reason; }) {
        result_.template emplace<Record>(Case::reason);
      } else if constexpr (Case::nothrow) {
        result_.template emplace<Record>(std::forward<Args>(args)...);
      } else {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        capture<J, Record>(std::forward<Args>(args)...);
#else
        static_assert(Case::nothrow);
#endif
      }

      stop_source_.request_stop();
    }

    retire();
  }

private:
  template <std::size_t J> void start_child() noexcept {
    ex::start(std::get<J>(children_)->operation);
  }

  bool authorize(std::size_t count) noexcept {
    const std::lock_guard lock(mutex_);
    if (winner_) {
      return false;
    }

    remaining_ += count;

    return true;
  }

  bool claim(bool downstream) noexcept {
    const std::lock_guard lock(mutex_);
    if (winner_) {
      return false;
    }

    winner_ = true;
    remaining_ += downstream;

    return true;
  }

  void select_stopped() noexcept {
    // The variant starts with stopped; this is the only winner that needs
    // no capture before requesting cancellation.
    stop_source_.request_stop();
  }

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  template <std::size_t J, class Record, class... Args>
  void capture(Args &&...args) noexcept {
    try {
      result_.template emplace<Record>(std::forward<Args>(args)...);
    } catch (...) {
      result_.template emplace<capture_error_record<Timeout, J>>(
          std::current_exception());
    }
  }
#endif

  void retire() noexcept {
    {
      const std::lock_guard lock(mutex_);
      if (--remaining_ != 0) {
        return;
      }
    }

    callback_.reset();
    std::visit([&](auto &record) noexcept { record.deliver(receiver_); },
               result_);
  }

  [[no_unique_address]] core::child_retirement_t<Env> scope_retirement_;
  R receiver_;
  inplace_stop_source stop_source_;
  core::hosted_mutex mutex_;
  std::size_t remaining_ = 1;
  bool winner_ = false;
  typename Plan::storage result_;
  std::optional<downstream_callback<Env>> callback_;
  std::tuple<std::optional<Slot<I>>...> children_;
};

template <class S>
using race_indices = std::make_index_sequence<
    ex::sender_decomposition<std::remove_cvref_t<S>>::size - 2>;

template <bool Timeout, class S, class Env, std::size_t... I>
auto plan_for(std::index_sequence<I...>)
    -> race_plan<Timeout, Env, std::index_sequence<I...>,
                 core::sender_part_t<S, I + 2>...>;

template <bool Timeout> struct race_adaptor {
  using nonthrowing_connection = void;

  template <class S, class Env>
  using signatures_for_env = typename decltype(plan_for<Timeout, S, Env>(
      race_indices<S>{}))::signatures;

  template <class S, class R>
    requires ex::receiver_of<R, signatures_for_env<S, ex::env_of_t<R>>> &&
             (!core::static_storage_env<ex::env_of_t<R>> ||
              std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
  static auto
  connect(S &&source,
          R &&receiver) noexcept(core::static_storage_env<ex::env_of_t<R>>) {
    using Control =
        race_control<Timeout, S, std::remove_cvref_t<R>, race_indices<S>>;

    return time_detail::connect_control<Control>(std::forward<R>(receiver),
                                                 std::forward<S>(source));
  }
};

} // namespace time_detail

struct when_any_t : time_detail::race_adaptor<false> {
  template <execution::sender... Children>
    requires(sizeof...(Children) != 0) &&
            (std::constructible_from<std::decay_t<Children>, Children> &&
             ...) &&
            (execution::detail::execution_exceptions ||
             (std::is_nothrow_constructible_v<std::decay_t<Children>,
                                              Children> &&
              ...))
  constexpr auto operator()(Children &&...children) const noexcept(
      (std::is_nothrow_constructible_v<std::decay_t<Children>, Children> &&
       ...)) {
    return execution::detail::make_sender(*this, execution::empty_env{},
                                          std::forward<Children>(children)...);
  }
};

struct timeout_after_t : time_detail::race_adaptor<true> {
  template <execution::sender Child, class Scheduler, class Rep, class Period>
    requires time_detail::capturable_timer<
                 Scheduler, std::chrono::duration<Rep, Period>> &&
             std::constructible_from<std::decay_t<Child>, Child> &&
             (execution::detail::execution_exceptions ||
              std::is_nothrow_constructible_v<std::decay_t<Child>, Child>)
  constexpr auto operator()(Child &&child, const Scheduler &scheduler,
                            std::chrono::duration<Rep, Period> delay) const
      noexcept(noexcept(execution::detail::make_sender(
          *this, execution::empty_env{}, std::forward<Child>(child),
          schedule_after(scheduler, delay)))) {
    return execution::detail::make_sender(*this, execution::empty_env{},
                                          std::forward<Child>(child),
                                          schedule_after(scheduler, delay));
  }
};

inline constexpr when_any_t when_any{};
inline constexpr timeout_after_t timeout_after{};

namespace time_detail {

template <class Factory> struct repeat_data {
  Factory factory;
  std::size_t count;
};

template <class...> using discard_values = ex::completion_signatures<>;

template <class F, class Env, class Child = std::invoke_result_t<F &>>
  requires core::routed_sender<Child, core::scoped_forwarding_env<Env>>
struct repeat_plan {
  using Receiver =
      core::input_receiver_t<Child, core::scoped_forwarding_env<Env>>;
  using Operation = ex::connect_result_t<Child, Receiver>;
  static constexpr bool nothrow =
      std::is_nothrow_invocable_v<F &> &&
      core::nothrow_routed_sender<Child, core::scoped_forwarding_env<Env>>;
  static constexpr bool static_supported =
      nothrow && core::operation_storage<Operation>::value.bytes == 0 &&
      core::operation_storage<Operation>::value.alignment != 0;
  using signatures = core::with_capture_error<
      ex::transform_completion_signatures_of<
          Child, core::scoped_forwarding_env<Env>,
          ex::completion_signatures<ex::set_value_t(), ex::set_stopped_t()>,
          discard_values>,
      nothrow>;

  repeat_plan(F &factory, Receiver receiver) noexcept(nothrow)
      : operation(ex::connect(std::invoke(factory), std::move(receiver))) {}

  Operation operation;
};

template <class S>
using repeat_factory_t =
    decltype(std::declval<std::remove_cvref_t<core::sender_part_t<S, 1>>>()
                 .factory);

template <class S, class Env>
  requires(core::execution_exceptions || core::static_storage_env<Env>) &&
              (!core::static_storage_env<Env> ||
               repeat_plan<repeat_factory_t<S>, Env>::static_supported)
using repeat_plan_t = repeat_plan<repeat_factory_t<S>, Env>;

template <class Data, class F, class R>
struct repeat_control
    : core::child_control_lifetime<repeat_control<Data, F, R>,
                                   core::static_storage_env<ex::env_of_t<R>>> {
  using Env = ex::env_of_t<R>;
  using Plan = repeat_plan<F, Env>;
  using Receiver = typename Plan::Receiver;
  static constexpr ex::static_storage_requirements nested_storage{0, 1};

  template <class Downstream>
  repeat_control(Downstream &&receiver, Data &&data) noexcept(
      std::is_nothrow_constructible_v<R, Downstream> &&
      std::is_nothrow_constructible_v<
          F, decltype((std::forward<Data>(data).factory))>)
      : scope_retirement_(core::hold_child_retirement(receiver)),
        receiver_(std::forward<Downstream>(receiver)), remaining_(data.count),
        factory_(std::forward<Data>(data).factory) {
    this->register_retirement(ex::get_env(receiver_));
  }

  auto child_env() const noexcept -> core::scoped_forwarding_env<Env> {
    return core::forward_with_held_scopes(receiver_, scope_retirement_);
  }

  void start() noexcept { next(); }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, ex::set_value_t>) {
      next();
    } else {
      Channel{}(std::move(receiver_), std::forward<Args>(args)...);
    }
  }

private:
  void next() noexcept {
    {
      const std::lock_guard lock(mutex_);
      ready_ = true;
      if (driving_) {
        return;
      }

      driving_ = true;
    }
    // An inline completion publishes ready and returns. The new child is
    // constructed only after the previous child's start call returns.
    for (;;) {
      {
        const std::lock_guard lock(mutex_);
        if (!std::exchange(ready_, false)) {
          driving_ = false;
          return;
        }
      }

      iteration_.reset();
      if (core::schedule_stop_requested(receiver_)) {
        ex::set_stopped(std::move(receiver_));
        return;
      }
      if (remaining_ == 0) {
        ex::set_value(std::move(receiver_));
        return;
      }

      --remaining_;
      auto *child = connect_iteration();
      if (child == nullptr) {
        return;
      }

      ex::start(*child);
    }
  }

  auto connect_iteration() noexcept -> typename Plan::Operation * {
    const Receiver receiver{this,
                            &Receiver::template routes_for<repeat_control>};
    if constexpr (Plan::nothrow) {
      return &iteration_.emplace(factory_, receiver).operation;
    } else {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
      try {
        return &iteration_.emplace(factory_, receiver).operation;
      } catch (...) {
        ex::set_error(std::move(receiver_), std::current_exception());
      }
#endif
      return nullptr;
    }
  }

  [[no_unique_address]] core::child_retirement_t<Env> scope_retirement_;
  R receiver_;
  std::size_t remaining_;
  F factory_;
  core::hosted_mutex mutex_;
  bool ready_ = false;
  bool driving_ = false;
  std::optional<Plan> iteration_;
};

} // namespace time_detail

struct repeat_n_t {
  using nonthrowing_connection = void;

  template <class F>
    requires std::constructible_from<std::decay_t<F>, F> &&
             execution::sender<std::invoke_result_t<std::decay_t<F> &>> &&
             (time_detail::core::execution_exceptions ||
              (std::is_nothrow_constructible_v<std::decay_t<F>, F> &&
               std::is_nothrow_move_constructible_v<std::decay_t<F>>))
  constexpr auto operator()(F &&factory, std::size_t count) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F> &&
               std::is_nothrow_move_constructible_v<std::decay_t<F>>) {
    return time_detail::core::make_sender(
        *this, time_detail::repeat_data<std::decay_t<F>>{
                   std::forward<F>(factory), count});
  }

  template <class S, class Env>
  using signatures_for_env =
      typename time_detail::repeat_plan_t<S, Env>::signatures;

  template <class S, class R>
    requires execution::receiver_of<
                 R, signatures_for_env<S, execution::env_of_t<R>>> &&
             std::constructible_from<
                 time_detail::repeat_factory_t<S>,
                 decltype((std::declval<S>().template get<1>().factory))> &&
             (!time_detail::core::static_storage_env<execution::env_of_t<R>> ||
              (std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
               std::is_nothrow_constructible_v<
                   time_detail::repeat_factory_t<S>,
                   decltype((std::declval<S>().template get<1>().factory))>))
  static auto connect(S &&source, R &&receiver) noexcept(
      time_detail::core::static_storage_env<execution::env_of_t<R>>) {
    using Data = time_detail::core::sender_part_t<S, 1>;

    using Control =
        time_detail::repeat_control<Data, time_detail::repeat_factory_t<S>,
                                    std::remove_cvref_t<R>>;

    return time_detail::connect_control<Control>(
        std::forward<R>(receiver), std::forward<S>(source).template get<1>());
  }
};

inline constexpr repeat_n_t repeat_n{};

} // namespace sched_flow::ext

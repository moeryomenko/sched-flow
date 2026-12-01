#pragma once

#include <sched-flow/stop_token.hpp>

#include <concepts>
#include <type_traits>
#include <utility>

namespace sched_flow::execution {

struct receiver_t {};
struct sender_t {};
struct scheduler_t {};
struct operation_state_t {};

namespace detail {

template <class T>
concept completion_receiver_expression =
    !std::is_lvalue_reference_v<T> &&
    !std::is_const_v<std::remove_reference_t<T>>;

template <class T>
concept has_environment =
    requires(T &&object) { std::as_const(object).get_env(); };

} // namespace detail

// R10-NC23 A1 checks the member call after forwarding payload arguments.
struct set_value_t {
  template <detail::completion_receiver_expression Receiver, class... Values>
    requires requires(Receiver &&receiver, Values &&...values) {
      {
        std::forward<Receiver>(receiver).set_value(
            std::forward<Values>(values)...)
      } noexcept;
    }
  constexpr decltype(auto) operator()(Receiver &&receiver,
                                      Values &&...values) const noexcept {
    return std::forward<Receiver>(receiver).set_value(
        std::forward<Values>(values)...);
  }
};

struct set_error_t {
  template <detail::completion_receiver_expression Receiver, class Error>
    requires requires(Receiver &&receiver, Error &&error) {
      {
        std::forward<Receiver>(receiver).set_error(std::forward<Error>(error))
      } noexcept;
    }
  constexpr decltype(auto) operator()(Receiver &&receiver,
                                      Error &&error) const noexcept {
    return std::forward<Receiver>(receiver).set_error(
        std::forward<Error>(error));
  }
};

struct set_stopped_t {
  template <detail::completion_receiver_expression Receiver>
    requires requires(Receiver &&receiver) {
      { std::forward<Receiver>(receiver).set_stopped() } noexcept;
    }
  constexpr decltype(auto) operator()(Receiver &&receiver) const noexcept {
    return std::forward<Receiver>(receiver).set_stopped();
  }
};

inline constexpr set_value_t set_value{};
inline constexpr set_error_t set_error{};
inline constexpr set_stopped_t set_stopped{};

struct empty_env {};

struct get_env_t {
  template <class T>
    requires requires(T &&object) {
      { std::as_const(object).get_env() } noexcept -> std::destructible;
    }
  constexpr decltype(auto) operator()(T &&object) const noexcept {
    return std::as_const(object).get_env();
  }

  template <class T>
    requires(!detail::has_environment<T>)
  constexpr empty_env operator()(T &&) const noexcept {
    return {};
  }
};

inline constexpr get_env_t get_env{};

template <class T> using env_of_t = decltype(get_env(std::declval<T>()));

template <class R>
concept receiver =
    std::derived_from<typename std::remove_cvref_t<R>::receiver_concept,
                      receiver_t> &&
    !std::is_final_v<std::remove_cvref_t<R>> &&
    requires(const std::remove_cvref_t<R> &r) {
      { get_env(r) } -> std::destructible;
    } && std::move_constructible<std::remove_cvref_t<R>> &&
    std::constructible_from<std::remove_cvref_t<R>, R>;

template <class S>
concept sender =
    std::derived_from<typename std::remove_cvref_t<S>::sender_concept,
                      sender_t> &&
    requires(const std::remove_cvref_t<S> &s) {
      { get_env(s) } -> std::destructible;
    } && std::move_constructible<std::remove_cvref_t<S>> &&
    std::constructible_from<std::remove_cvref_t<S>, S>;

namespace detail {

template <class T>
concept completion_argument = std::is_object_v<T> || std::is_reference_v<T>;

template <class> inline constexpr bool is_completion_signature = false;

template <completion_argument... Values>
inline constexpr bool is_completion_signature<set_value_t(Values...)> = true;

template <completion_argument Error>
inline constexpr bool is_completion_signature<set_error_t(Error)> = true;

template <>
inline constexpr bool is_completion_signature<set_stopped_t()> = true;

} // namespace detail

template <class... Signatures>
  requires(detail::is_completion_signature<Signatures> && ...)
struct completion_signatures {};

namespace detail {

template <class> inline constexpr bool is_completion_signatures = false;

template <class... Signatures>
inline constexpr bool
    is_completion_signatures<completion_signatures<Signatures...>> = true;

template <class Signature, class Receiver>
inline constexpr bool accepts_completion = false;

template <class Tag, class... Args, class Receiver>
inline constexpr bool accepts_completion<Tag(Args...), Receiver> =
    std::invocable<Tag, Receiver, Args...>;

template <class Completions, class Receiver>
inline constexpr bool accepts_completions = false;

template <class... Signatures, class Receiver>
inline constexpr bool
    accepts_completions<completion_signatures<Signatures...>, Receiver> =
        (accepts_completion<Signatures, Receiver> && ...);

// This slice uses the identity late transform. Both callers use this hook so
// domain support can replace the policy without adding another protocol.
template <class Sender, class Env>
constexpr Sender &&late_transform(Sender &&sender, const Env &) noexcept {
  return std::forward<Sender>(sender);
}

template <class S, class Env>
using member_signatures_t =
    decltype(late_transform(std::declval<S>(), std::declval<Env>())
                 .get_completion_signatures(std::declval<Env>()));

template <class S, class Env>
using nested_signatures_t = std::remove_cvref_t<decltype(late_transform(
    std::declval<S>(), std::declval<Env>()))>::completion_signatures;

} // namespace detail

template <class R, class Completions>
concept receiver_of =
    receiver<R> &&
    detail::accepts_completions<Completions, std::remove_cvref_t<R>>;

struct get_completion_signatures_t {
  template <sender S, class Env>
  constexpr auto operator()(S &&, Env &&) const
      noexcept(noexcept(detail::member_signatures_t<S, Env>()))
          -> decltype(detail::member_signatures_t<S, Env>()) {
    return detail::member_signatures_t<S, Env>();
  }

  template <sender S, class Env>
    requires(!requires { typename detail::member_signatures_t<S, Env>; })
  constexpr auto operator()(S &&, Env &&) const
      noexcept(noexcept(detail::nested_signatures_t<S, Env>()))
          -> decltype(detail::nested_signatures_t<S, Env>()) {
    return detail::nested_signatures_t<S, Env>();
  }
};

inline constexpr get_completion_signatures_t get_completion_signatures{};

template <class S, class Env = empty_env>
concept sender_in =
    sender<S> && std::destructible<Env> && requires(S &&s, Env &&env) {
      requires detail::is_completion_signatures<
          decltype(get_completion_signatures(std::forward<S>(s),
                                             std::forward<Env>(env)))>;
    };

template <class S, class Env = empty_env>
  requires sender_in<S, Env>
using completion_signatures_of_t =
    decltype(get_completion_signatures(std::declval<S>(), std::declval<Env>()));

struct start_t {
  template <class Operation>
    requires requires(Operation &operation) {
      { operation.start() } noexcept;
    }
  constexpr decltype(auto) operator()(Operation &operation) const noexcept {
    return operation.start();
  }
};

inline constexpr start_t start{};

template <class O>
concept operation_state =
    std::is_object_v<O> &&
    std::derived_from<typename O::operation_state_concept, operation_state_t> &&
    requires(O &operation) {
      { start(operation) } noexcept;
    };

struct connect_t {
  template <sender S, receiver R>
    requires requires(S &&s, R &&r) {
      {
        detail::late_transform(std::forward<S>(s), get_env(r))
            .connect(std::forward<R>(r))
      } -> operation_state;
    }
  constexpr decltype(auto) operator()(S &&s, R &&r) const
      noexcept(noexcept(detail::late_transform(std::forward<S>(s), get_env(r))
                            .connect(std::forward<R>(r)))) {
    return detail::late_transform(std::forward<S>(s), get_env(r))
        .connect(std::forward<R>(r));
  }
};

inline constexpr connect_t connect{};

template <class S, class R>
using connect_result_t =
    decltype(connect(std::declval<S>(), std::declval<R>()));

template <class S, class R>
concept sender_to =
    sender_in<S, env_of_t<R>> &&
    receiver_of<R, completion_signatures_of_t<S, env_of_t<R>>> &&
    requires(S &&s, R &&r) { connect(std::forward<S>(s), std::forward<R>(r)); };

struct schedule_t {
  template <class Sch>
    requires requires(Sch &&scheduler) {
      { std::forward<Sch>(scheduler).schedule() } -> sender;
    }
  constexpr decltype(auto) operator()(Sch &&scheduler) const
      noexcept(noexcept(std::forward<Sch>(scheduler).schedule())) {
    return std::forward<Sch>(scheduler).schedule();
  }
};

inline constexpr schedule_t schedule{};

namespace detail {

template <class Tag>
concept completion_tag =
    std::same_as<Tag, set_value_t> || std::same_as<Tag, set_error_t> ||
    std::same_as<Tag, set_stopped_t>;

} // namespace detail

template <detail::completion_tag Tag> struct get_completion_scheduler_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }

  template <class Env>
    requires requires(const Env &env, const get_completion_scheduler_t &key) {
      { env.query(key) } noexcept;
    }
  constexpr auto operator()(const Env &env) const noexcept
      -> decltype(env.query(
          std::declval<const get_completion_scheduler_t &>()));
};

template <detail::completion_tag Tag>
inline constexpr get_completion_scheduler_t<Tag> get_completion_scheduler{};

template <class Sch>
concept scheduler =
    std::derived_from<typename std::remove_cvref_t<Sch>::scheduler_concept,
                      scheduler_t> &&
    std::destructible<Sch> &&
    requires(Sch &&sch) {
      { schedule(std::forward<Sch>(sch)) } -> sender;
      {
        auto(get_completion_scheduler<set_value_t>(
            get_env(schedule(std::forward<Sch>(sch)))))
      } -> std::same_as<std::remove_cvref_t<Sch>>;
    } && std::equality_comparable<std::remove_cvref_t<Sch>> &&
    std::copy_constructible<std::remove_cvref_t<Sch>>;

template <detail::completion_tag Tag>
template <class Env>
  requires requires(const Env &env,
                    const get_completion_scheduler_t<Tag> &key) {
    { env.query(key) } noexcept;
  }
constexpr auto
get_completion_scheduler_t<Tag>::operator()(const Env &env) const noexcept
    -> decltype(env.query(std::declval<const get_completion_scheduler_t &>())) {
  // The scheduler concept inspects this return type without instantiating the
  // mandate below: a value-completion query commonly returns its own scheduler.
  static_assert(scheduler<decltype(env.query(get_completion_scheduler<Tag>))>,
                "get_completion_scheduler query must return a scheduler");
  return env.query(get_completion_scheduler<Tag>);
}

template <scheduler Sch>
using schedule_result_t = decltype(schedule(std::declval<Sch>()));

} // namespace sched_flow::execution

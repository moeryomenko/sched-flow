#pragma once

#include <sched-flow/execution.hpp>

#include <exception>
#include <functional>

namespace sched_flow::execution {

namespace detail {

template <class T>
concept sender_capture = std::move_constructible<std::decay_t<T>> &&
                         std::constructible_from<std::decay_t<T>, T> &&
                         !std::is_array_v<std::remove_reference_t<T>> &&
                         (execution_exceptions ||
                          std::is_nothrow_constructible_v<std::decay_t<T>, T>);

template <class Tag, class Data, class R> struct inline_operation {
  using operation_state_concept = operation_state_t;

  template <class D, class Receiver>
  constexpr inline_operation(D &&data, Receiver &&receiver) noexcept(
      std::is_nothrow_constructible_v<Data, D> &&
      std::is_nothrow_constructible_v<R, Receiver>)
      : data(std::forward<D>(data)),
        receiver(std::forward<Receiver>(receiver)) {}
  inline_operation(inline_operation &&) = delete;

  constexpr void start() & noexcept { Tag::complete(data, receiver); }

  [[no_unique_address]] Data data;
  [[no_unique_address]] R receiver;
};

template <class Tag> struct inline_factory_connect {
  using nonthrowing_connection = void;

  template <class S, class R>
    requires receiver_of<R, decltype(Tag::get_completion_signatures(
                                std::declval<S>(),
                                std::declval<env_of_t<R>>()))> &&
             sender_capture<decltype(std::declval<S>().template get<1>())>
  static constexpr auto connect(S &&source, R &&receiver) noexcept(
      std::is_nothrow_constructible_v<
          std::remove_cvref_t<decltype(source.template get<1>())>,
          decltype(std::forward<S>(source).template get<1>())> &&
      std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>) {
    using Data = std::remove_cvref_t<decltype(source.template get<1>())>;
    using Receiver = std::remove_cvref_t<R>;
    return inline_operation<Tag, Data, Receiver>{
        std::forward<S>(source).template get<1>(), std::forward<R>(receiver)};
  }
};

template <class Completion, class... Ts>
auto immediate_signatures(const std::tuple<Ts...> &)
    -> completion_signatures<Completion(Ts...)>;

template <class Tag, class Completion>
struct immediate_factory : inline_factory_connect<Tag> {
  template <sender_capture... Ts>
    requires requires {
      typename completion_signatures<Completion(std::decay_t<Ts>...)>;
    } && (execution_exceptions ||
          (std::is_nothrow_move_constructible_v<std::decay_t<Ts>> && ...))
  constexpr auto operator()(Ts &&...values) const
      noexcept((std::is_nothrow_constructible_v<std::decay_t<Ts>, Ts> && ...) &&
               (std::is_nothrow_move_constructible_v<std::decay_t<Ts>> &&
                ...)) {
    return make_sender(
        Tag{}, std::tuple<std::decay_t<Ts>...>{std::forward<Ts>(values)...});
  }

  template <class S, class Env>
  static constexpr auto get_completion_signatures(S &&source, Env &&) noexcept
      -> decltype(immediate_signatures<Completion>(source.template get<1>())) {
    return {};
  }

  template <class Data, class R>
  static constexpr void complete(Data &data, R &receiver) noexcept {
    std::apply(
        [&receiver](auto &&...values) noexcept {
          Completion{}(std::move(receiver), std::move(values)...);
        },
        std::move(data));
  }
};

// Keep the exception boundary outside the user expression. Completion CPOs
// and destruction of temporaries retained through delivery are nonthrowing.
template <class R, class Action>
constexpr void try_inline_completion(R &receiver, Action action) noexcept {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  if constexpr (!std::is_nothrow_invocable_v<Action &>) {
    try {
      action();
    } catch (...) {
      set_error(std::move(receiver), std::current_exception());
    }
  } else
#endif
  {
    static_cast<void>(receiver);
    action();
  }
}

template <class Result> struct result_signature {
  // Function parameter types discard top-level cv on objects. Keep the
  // qualification of an object that the completion CPO forwards as an xvalue.
  using type = set_value_t(
      std::conditional_t<std::is_const_v<Result> || std::is_volatile_v<Result>,
                         Result &&, Result>);
};

template <class Result>
  requires std::is_void_v<Result>
struct result_signature<Result> {
  using type = set_value_t();
};

template <class Result, bool NoThrow>
  requires(std::is_void_v<Result> || std::destructible<Result>) &&
              (execution_exceptions || NoThrow)
using inline_result_signatures = std::conditional_t<
    NoThrow, completion_signatures<typename result_signature<Result>::type>,
    completion_signatures<typename result_signature<Result>::type,
                          set_error_t(std::exception_ptr)>>;

// A by-value environment returned by get_env is a prvalue, not an xvalue.
template <class Env> auto environment_expression() noexcept -> Env;

template <class Query, class Env>
using read_signatures = inline_result_signatures<
    decltype(std::declval<Query &>()(environment_expression<Env>())),
    std::is_nothrow_constructible_v<Query, Query &> &&
        noexcept(std::declval<Query &>()(environment_expression<Env>()))>;

} // namespace detail

struct just_t : detail::immediate_factory<just_t, set_value_t> {};
struct just_error_t : detail::immediate_factory<just_error_t, set_error_t> {};
struct just_stopped_t
    : detail::immediate_factory<just_stopped_t, set_stopped_t> {};

inline constexpr just_t just{};
inline constexpr just_error_t just_error{};
inline constexpr just_stopped_t just_stopped{};

struct read_env_t : detail::inline_factory_connect<read_env_t> {
  template <detail::sender_capture Query>
    requires std::constructible_from<std::decay_t<Query>, std::decay_t<Query> &>
  constexpr auto operator()(Query &&query) const
      noexcept(noexcept(detail::make_sender(*this,
                                            std::forward<Query>(query)))) {
    return detail::make_sender(*this, std::forward<Query>(query));
  }

  template <class S, class Env>
  static constexpr auto get_completion_signatures(S &&source, Env &&) noexcept
      -> detail::read_signatures<
          std::remove_cvref_t<decltype(source.template get<1>())>, Env> {
    return {};
  }

  template <class Query, class R>
  static constexpr void complete(Query &query, R &receiver) noexcept {
    detail::try_inline_completion(
        receiver,
        [&]() noexcept(
            std::is_nothrow_constructible_v<Query, Query &> && noexcept(
                query(get_env(receiver)))) {
          Query copy(query);
          if constexpr (std::is_void_v<decltype(copy(get_env(receiver)))>) {
            copy(get_env(receiver));
            set_value(std::move(receiver));
          } else {
            set_value(std::move(receiver), copy(get_env(receiver)));
          }
        });
  }
};

inline constexpr read_env_t read_env{};

template <class Derived> struct sender_adaptor_closure {
  using sender_adaptor_closure_type = Derived;
};

namespace detail {

template <class T>
concept adaptor_closure = !sender<std::remove_cvref_t<T>> && requires {
  requires std::same_as<
      typename std::remove_cvref_t<T>::sender_adaptor_closure_type,
      std::remove_cvref_t<T>>;
  requires std::derived_from<std::remove_cvref_t<T>,
                             sender_adaptor_closure<std::remove_cvref_t<T>>>;
};

template <class First, class Second>
struct composed_closure
    : sender_adaptor_closure<composed_closure<First, Second>> {
  template <class L, class R>
  constexpr composed_closure(L &&left, R &&right) noexcept(
      std::is_nothrow_constructible_v<First, L> &&
      std::is_nothrow_constructible_v<Second, R>)
      : first(std::forward<L>(left)), second(std::forward<R>(right)) {}

  [[no_unique_address]] First first;
  [[no_unique_address]] Second second;

  template <class Self, sender S>
    requires requires(Self &&self, S &&source) {
      {
        std::forward_like<Self>(self.second)(
            std::forward_like<Self>(self.first)(std::forward<S>(source)))
      } -> sender;
    } && (execution_exceptions ||
          noexcept(std::forward_like<Self>(std::declval<Self>().second)(
              std::forward_like<Self>(std::declval<Self>().first)(
                  std::declval<S>()))))
  constexpr decltype(auto) operator()(this Self &&self, S &&source) noexcept(
      noexcept(std::forward_like<Self>(self.second)(
          std::forward_like<Self>(self.first)(std::forward<S>(source))))) {
    return std::forward_like<Self>(self.second)(
        std::forward_like<Self>(self.first)(std::forward<S>(source)));
  }
};

} // namespace detail

template <sender S, detail::adaptor_closure Closure>
  requires requires(Closure &&closure, S &&source) {
    { std::forward<Closure>(closure)(std::forward<S>(source)) } -> sender;
  } && (detail::execution_exceptions || std::is_nothrow_invocable_v<Closure, S>)
constexpr decltype(auto)
operator|(S &&source,
          Closure &&closure) noexcept(std::is_nothrow_invocable_v<Closure, S>) {
  return std::forward<Closure>(closure)(std::forward<S>(source));
}

template <detail::adaptor_closure First, detail::adaptor_closure Second>
  requires std::constructible_from<std::decay_t<First>, First> &&
           std::constructible_from<std::decay_t<Second>, Second> &&
           (detail::execution_exceptions ||
            (std::is_nothrow_constructible_v<std::decay_t<First>, First> &&
             std::is_nothrow_constructible_v<std::decay_t<Second>, Second>))
constexpr auto operator|(First &&first, Second &&second) noexcept(
    std::is_nothrow_constructible_v<std::decay_t<First>, First> &&
    std::is_nothrow_constructible_v<std::decay_t<Second>, Second>) {
  return detail::composed_closure<std::decay_t<First>, std::decay_t<Second>>{
      std::forward<First>(first), std::forward<Second>(second)};
}

namespace detail {

template <class Tag, class F>
struct bound_inline_adaptor
    : sender_adaptor_closure<bound_inline_adaptor<Tag, F>> {
  template <class Data>
    requires std::constructible_from<F, Data>
  constexpr explicit bound_inline_adaptor(Data &&data) noexcept(
      std::is_nothrow_constructible_v<F, Data>)
      : callable(std::forward<Data>(data)) {}

  [[no_unique_address]] F callable;

  template <class Self, sender S>
  constexpr auto operator()(this Self &&self, S &&source) noexcept(noexcept(
      Tag{}(std::forward<S>(source), std::forward_like<Self>(self.callable))))
      -> decltype(Tag{}(std::forward<S>(source),
                        std::forward_like<Self>(self.callable))) {
    return Tag{}(std::forward<S>(source),
                 std::forward_like<Self>(self.callable));
  }
};

template <class F, class... Args>
using invoked_signatures =
    inline_result_signatures<std::invoke_result_t<F, Args...>,
                             std::is_nothrow_invocable_v<F, Args...>>;

template <class Selected, class F, class Signature> struct mapped_signature;

template <class Selected, class F, class Channel, class... Args>
struct mapped_signature<Selected, F, Channel(Args...)> {
  using type = completion_signatures<Channel(Args...)>;
};

template <class Selected, class F, class... Args>
struct mapped_signature<Selected, F, Selected(Args...)> {};

template <class Selected, class F, class... Args>
  requires requires { typename invoked_signatures<F, Args...>; }
struct mapped_signature<Selected, F, Selected(Args...)> {
  using type = invoked_signatures<F, Args...>;
};

template <class Selected, class F, class Signatures> struct mapped_signatures;

template <class Selected, class F, class... Sigs>
  requires(requires { typename mapped_signature<Selected, F, Sigs>::type; } &&
           ...)
struct mapped_signatures<Selected, F, completion_signatures<Sigs...>>
    : merge_signatures<
          type_list<typename mapped_signature<Selected, F, Sigs>::type...>> {};

template <class Selected, class F, class R> struct mapped_receiver {
  using receiver_concept = receiver_t;

  F *callable;
  R *receiver;

  constexpr auto get_env() const noexcept {
    return forwarding_env{execution::get_env(*receiver)};
  }

  template <class Channel, class... Args>
  static constexpr bool accepts = std::same_as<Channel, Selected> ? requires {
    requires receiver_of<R, invoked_signatures<F, Args...>>;
  } : std::invocable<Channel, R, Args...>;

  template <class Channel, class... Args>
  constexpr void complete(Args &&...args) noexcept {
    if constexpr (std::same_as<Channel, Selected>) {
      try_inline_completion(
          *receiver, [&]() noexcept(std::is_nothrow_invocable_v<F, Args...>) {
            if constexpr (std::is_void_v<std::invoke_result_t<F, Args...>>) {
              std::invoke(std::move(*callable), std::forward<Args>(args)...);
              execution::set_value(std::move(*receiver));
            } else {
              execution::set_value(std::move(*receiver),
                                   std::invoke(std::move(*callable),
                                               std::forward<Args>(args)...));
            }
          });
    } else {
      Channel{}(std::move(*receiver), std::forward<Args>(args)...);
    }
  }

  template <class... Args>
    requires accepts<set_value_t, Args...>
  constexpr void set_value(Args &&...args) && noexcept {
    complete<set_value_t>(std::forward<Args>(args)...);
  }

  template <class Error>
    requires accepts<set_error_t, Error>
  constexpr void set_error(Error &&error) && noexcept {
    complete<set_error_t>(std::forward<Error>(error));
  }

  constexpr void set_stopped() && noexcept
    requires accepts<set_stopped_t>
  {
    complete<set_stopped_t>();
  }
};

template <class Selected, class Child, class F, class R>
struct mapped_operation {
  using operation_state_concept = operation_state_t;
  using ChildReceiver = mapped_receiver<Selected, F, R>;

  template <class Data, class Receiver>
  constexpr mapped_operation(
      Child &&child, Data &&data,
      Receiver &&
          receiver) noexcept(std::is_nothrow_constructible_v<F, Data> &&
                             std::is_nothrow_constructible_v<R, Receiver> &&
                             noexcept(execution::connect(
                                 std::forward<Child>(child), ChildReceiver{})))
      : callable(std::forward<Data>(data)),
        receiver(std::forward<Receiver>(receiver)),
        child(execution::connect(std::forward<Child>(child),
                                 ChildReceiver{&callable, &this->receiver})) {}
  mapped_operation(mapped_operation &&) = delete;

  constexpr void start() & noexcept { execution::start(child); }

  [[no_unique_address]] F callable;
  [[no_unique_address]] R receiver;
  connect_result_t<Child, ChildReceiver> child;
};

template <class S, std::size_t Index>
using sender_part_t = decltype(std::declval<S>().template get<Index>());

template <class Tag, class S, class F>
using early_inline_sender_t = std::decay_t<decltype(transform_sender(
    get_domain_early(std::declval<S>()),
    make_sender(Tag{}, std::declval<F>(), std::declval<S>())))>;

template <class Tag, class S, class F,
          class Result = early_inline_sender_t<Tag, S, F>>
constexpr auto make_inline_adaptor(S &&source, F &&callable) noexcept(noexcept(
    Result(transform_sender(get_domain_early(source),
                            make_sender(Tag{}, std::forward<F>(callable),
                                        std::forward<S>(source))))))
    -> decltype(Result(transform_sender(
        get_domain_early(source), make_sender(Tag{}, std::forward<F>(callable),
                                              std::forward<S>(source))))) {
  using Domain = decltype(get_domain_early(source));
  return Result(
      transform_sender(Domain{}, make_sender(Tag{}, std::forward<F>(callable),
                                             std::forward<S>(source))));
}

template <class Tag, class Selected> struct inline_adaptor {
  using nonthrowing_connection = void;

  template <sender S, sender_capture F>
    requires requires(S &&source, F &&callable) {
      make_inline_adaptor<Tag>(std::forward<S>(source),
                               std::forward<F>(callable));
    } && (execution_exceptions ||
          noexcept(make_inline_adaptor<Tag>(std::declval<S>(),
                                            std::declval<F>())))
  constexpr auto operator()(S &&source, F &&callable) const
      noexcept(noexcept(make_inline_adaptor<Tag>(std::forward<S>(source),
                                                 std::forward<F>(callable)))) {
    return make_inline_adaptor<Tag>(std::forward<S>(source),
                                    std::forward<F>(callable));
  }

  template <sender_capture F>
  constexpr auto operator()(F &&callable) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F>) {
    return bound_inline_adaptor<Tag, std::decay_t<F>>{
        std::forward<F>(callable)};
  }

  template <class S, class Env>
  static constexpr auto get_completion_signatures(S &&, Env &&) noexcept ->
      typename mapped_signatures<
          Selected, std::remove_cvref_t<sender_part_t<S, 1>>,
          completion_signatures_of_t<sender_part_t<S, 2>,
                                     forwarding_env<Env>>>::type {
    return {};
  }

  template <class S, class R>
    requires receiver_of<R, decltype(get_completion_signatures(
                                std::declval<S>(),
                                std::declval<env_of_t<R>>()))> &&
             sender_capture<sender_part_t<S, 1>> && requires {
               typename connect_result_t<
                   sender_part_t<S, 2>,
                   mapped_receiver<Selected,
                                   std::remove_cvref_t<sender_part_t<S, 1>>,
                                   std::remove_cvref_t<R>>>;
             }
  static constexpr auto connect(S &&source, R &&receiver) noexcept(
      noexcept(mapped_operation<Selected, sender_part_t<S, 2>,
                                std::remove_cvref_t<sender_part_t<S, 1>>,
                                std::remove_cvref_t<R>>(
          std::forward<S>(source).template get<2>(),
          std::forward<S>(source).template get<1>(),
          std::forward<R>(receiver)))) {
    return mapped_operation<Selected, sender_part_t<S, 2>,
                            std::remove_cvref_t<sender_part_t<S, 1>>,
                            std::remove_cvref_t<R>>(
        std::forward_like<S>(source.template get<2>()),
        std::forward_like<S>(source.template get<1>()),
        std::forward<R>(receiver));
  }
};

} // namespace detail

struct then_t : detail::inline_adaptor<then_t, set_value_t> {};
struct upon_error_t : detail::inline_adaptor<upon_error_t, set_error_t> {};
struct upon_stopped_t : detail::inline_adaptor<upon_stopped_t, set_stopped_t> {
};

inline constexpr then_t then{};
inline constexpr upon_error_t upon_error{};
inline constexpr upon_stopped_t upon_stopped{};

} // namespace sched_flow::execution

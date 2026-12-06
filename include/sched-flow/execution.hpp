#pragma once

#include <sched-flow/stop_token.hpp>

#include <concepts>
#include <cstddef>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow {

namespace detail {

template <class Query, class Env, class... Args>
concept has_query =
    requires(const Query &query, const Env &env, Args &&...args) {
      env.query(query, std::forward<Args>(args)...);
    };

template <class Query, class Env, class... Args>
concept has_nothrow_query =
    has_query<Query, Env, Args...> &&
    requires(const Query &query, const Env &env, Args &&...args) {
      { env.query(query, std::forward<Args>(args)...) } noexcept;
    };

template <class Alloc>
concept simple_allocator = requires(Alloc alloc, std::size_t n) {
  { *alloc.allocate(n) } -> std::same_as<typename Alloc::value_type &>;
  alloc.deallocate(alloc.allocate(n), n);
} && std::copy_constructible<Alloc> && std::equality_comparable<Alloc>;

} // namespace detail

struct get_allocator_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }

  template <class Env>
    requires detail::has_query<get_allocator_t, Env>
  constexpr decltype(auto) operator()(const Env &env) const noexcept {
    static_assert(noexcept(env.query(*this)),
                  "get_allocator query must be nonthrowing");

    static_assert(detail::simple_allocator<decltype(env.query(*this))>,
                  "get_allocator query must return an allocator");

    return env.query(*this);
  }
};

inline constexpr get_allocator_t get_allocator{};

} // namespace sched_flow

namespace sched_flow::execution {

struct receiver_t {};
struct sender_t {};
struct scheduler_t {};
struct operation_state_t {};

namespace detail {

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
inline constexpr bool execution_exceptions = true;
#else
inline constexpr bool execution_exceptions = false;
#endif

template <class T>
concept completion_receiver_expression =
    !std::is_lvalue_reference_v<T> &&
    !std::is_const_v<std::remove_reference_t<T>>;

template <class T>
concept has_environment =
    requires(T &&object) { std::as_const(object).get_env(); };

// Sender and receiver concepts reject malformed providers through their
// constraints. The CPO diagnoses a present malformed member when queried.
template <class T>
concept valid_environment_provider =
    !has_environment<T> || requires(T &&object) {
      { std::as_const(object).get_env() } noexcept -> std::destructible;
    };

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
    requires detail::has_environment<T>
  constexpr decltype(auto) operator()(T &&object) const noexcept {
    static_assert(noexcept(std::as_const(object).get_env()),
                  "get_env member must be nonthrowing");

    static_assert(std::destructible<decltype(std::as_const(object).get_env())>,
                  "get_env member must return a queryable environment");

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
    detail::valid_environment_provider<const std::remove_cvref_t<R> &> &&
    std::move_constructible<std::remove_cvref_t<R>> &&
    std::constructible_from<std::remove_cvref_t<R>, R>;

template <class S>
concept sender =
    std::derived_from<typename std::remove_cvref_t<S>::sender_concept,
                      sender_t> &&
    detail::valid_environment_provider<const std::remove_cvref_t<S> &> &&
    std::move_constructible<std::remove_cvref_t<S>> &&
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

} // namespace detail

template <class R, class Completions>
concept receiver_of =
    receiver<R> &&
    detail::accepts_completions<Completions, std::remove_cvref_t<R>>;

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
    requires sched_flow::detail::has_query<get_completion_scheduler_t, Env>
  constexpr decltype(auto) operator()(const Env &env) const noexcept;
};

template <detail::completion_tag Tag>
inline constexpr get_completion_scheduler_t<Tag> get_completion_scheduler{};

namespace detail {

template <class Sch>
using schedule_attributes_t =
    std::remove_reference_t<env_of_t<decltype(schedule(std::declval<Sch>()))>>;

template <class Sch>
using schedule_completion_scheduler_t =
    decltype(std::declval<const schedule_attributes_t<Sch> &>().query(
        get_completion_scheduler<set_value_t>));

template <class Sch>
concept scheduler_category =
    std::derived_from<typename std::remove_cvref_t<Sch>::scheduler_concept,
                      scheduler_t> &&
    std::destructible<Sch> &&
    requires(Sch &&sch) {
      { schedule(std::forward<Sch>(sch)) } -> sender;
      requires sched_flow::detail::has_nothrow_query<
          get_completion_scheduler_t<set_value_t>,
          detail::schedule_attributes_t<Sch>>;
      {
        auto(std::declval<const detail::schedule_attributes_t<Sch> &>().query(
            get_completion_scheduler<set_value_t>))
      } -> std::same_as<std::remove_cvref_t<Sch>>;
    } && std::equality_comparable<std::remove_cvref_t<Sch>> &&
    std::copy_constructible<std::remove_cvref_t<Sch>>;

template <class Sch, class... Checked>
consteval bool valid_scheduler_categories() {
  // The attribute can return the same scheduler category, or form a cycle
  // through other cv/ref categories of the same scheduler type. Close a
  // cycle only after checking every distinct category in it.
  if constexpr ((std::same_as<Sch, Checked> || ...)) {
    return true;
  } else if constexpr (scheduler_category<Sch>) {
    return valid_scheduler_categories<schedule_completion_scheduler_t<Sch>,
                                      Checked..., Sch>();
  } else {
    return false;
  }
}

} // namespace detail

template <class Sch>
concept scheduler = detail::valid_scheduler_categories<Sch>();

template <detail::completion_tag Tag>
template <class Env>
  requires sched_flow::detail::has_query<get_completion_scheduler_t<Tag>, Env>
constexpr decltype(auto)
get_completion_scheduler_t<Tag>::operator()(const Env &env) const noexcept {
  static_assert(noexcept(env.query(get_completion_scheduler<Tag>)),
                "get_completion_scheduler query must be nonthrowing");

  static_assert(scheduler<decltype(env.query(get_completion_scheduler<Tag>))>,
                "get_completion_scheduler query must return a scheduler");

  return env.query(get_completion_scheduler<Tag>);
}

template <scheduler Sch>
using schedule_result_t = decltype(schedule(std::declval<Sch>()));

struct get_domain_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }

  template <class Env>
    requires sched_flow::detail::has_query<get_domain_t, Env>
  constexpr decltype(auto) operator()(const Env &env) const noexcept {
    static_assert(noexcept(env.query(*this)),
                  "get_domain query must be nonthrowing");

    return env.query(*this);
  }
};

inline constexpr get_domain_t get_domain{};

struct get_scheduler_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }

  template <class Env>
    requires sched_flow::detail::has_query<get_scheduler_t, Env>
  constexpr decltype(auto) operator()(const Env &env) const noexcept {
    static_assert(noexcept(env.query(*this)),
                  "get_scheduler query must be nonthrowing");

    static_assert(scheduler<decltype(env.query(*this))>,
                  "get_scheduler query must return a scheduler");

    return env.query(*this);
  }
};

inline constexpr get_scheduler_t get_scheduler{};

struct get_delegation_scheduler_t {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }

  template <class Env>
    requires sched_flow::detail::has_query<get_delegation_scheduler_t, Env>
  constexpr decltype(auto) operator()(const Env &env) const noexcept {
    static_assert(noexcept(env.query(*this)),
                  "get_delegation_scheduler query must be nonthrowing");

    static_assert(scheduler<decltype(env.query(*this))>,
                  "get_delegation_scheduler query must return a scheduler");

    return env.query(*this);
  }
};

inline constexpr get_delegation_scheduler_t get_delegation_scheduler{};

enum class forward_progress_guarantee { concurrent, parallel, weakly_parallel };

struct get_forward_progress_guarantee_t {
  template <scheduler Sch>
  constexpr auto operator()(Sch &&scheduler) const noexcept {
    const auto &sch = scheduler;
    if constexpr (sched_flow::detail::has_query<
                      get_forward_progress_guarantee_t, Sch>) {
      static_assert(noexcept(sch.query(*this)),
                    "get_forward_progress_guarantee query must be nonthrowing");

      static_assert(
          std::same_as<decltype(sch.query(*this)), forward_progress_guarantee>,
          "get_forward_progress_guarantee query must return "
          "forward_progress_guarantee");

      return sch.query(*this);
    } else {
      return forward_progress_guarantee::weakly_parallel;
    }
  }
};

inline constexpr get_forward_progress_guarantee_t
    get_forward_progress_guarantee{};

template <class T> struct sender_decomposition {};

namespace detail {

using std::get;

template <class S>
concept has_explicit_decomposition = requires {
  typename std::integral_constant<
      std::size_t, sender_decomposition<std::remove_cvref_t<S>>::size>;
};

template <class S>
concept has_tuple_decomposition = requires {
  typename std::integral_constant<
      std::size_t, std::tuple_size<std::remove_cvref_t<S>>::value>;
};

template <class S>
  requires(has_explicit_decomposition<S> || has_tuple_decomposition<S>)
constexpr std::size_t decomposition_size = [] {
  using T = std::remove_cvref_t<S>;
  if constexpr (has_explicit_decomposition<S>) {
    return sender_decomposition<T>::size;
  } else {
    return std::tuple_size<T>::value;
  }
}();

template <std::size_t I, has_explicit_decomposition S>
constexpr auto decomposition_get(S &&s) noexcept(
    noexcept(sender_decomposition<std::remove_cvref_t<S>>::template get<I>(
        std::forward<S>(s))))
    -> decltype(sender_decomposition<std::remove_cvref_t<S>>::template get<I>(
        std::forward<S>(s))) {
  return sender_decomposition<std::remove_cvref_t<S>>::template get<I>(
      std::forward<S>(s));
}

template <std::size_t I, class S>
concept has_member_get =
    requires(S &&s) { std::forward<S>(s).template get<I>(); };

template <std::size_t I, has_tuple_decomposition S>
  requires(!has_explicit_decomposition<S> && has_member_get<I, S>)
constexpr auto decomposition_get(S &&s) noexcept(
    noexcept(std::forward<S>(s).template get<I>()))
    -> decltype(std::forward<S>(s).template get<I>()) {
  return std::forward<S>(s).template get<I>();
}

template <std::size_t I, has_tuple_decomposition S>
  requires(!has_explicit_decomposition<S> && !has_member_get<I, S>)
constexpr auto
decomposition_get(S &&s) noexcept(noexcept(get<I>(std::forward<S>(s))))
    -> decltype(get<I>(std::forward<S>(s))) {
  return get<I>(std::forward<S>(s));
}

template <class S, std::size_t... I>
constexpr bool has_decomposition_fields(std::index_sequence<I...>) {
  return (requires(S &&s) { decomposition_get<I>(std::forward<S>(s)); } && ...);
}

template <class S>
concept decomposable_sender =
    requires { requires decomposition_size<S> >= 2; } &&
    has_decomposition_fields<S>(
        std::make_index_sequence<decomposition_size<S>>{});

template <class S, class Fn, std::size_t... I>
constexpr auto decompose(S &&s, Fn &&fn, std::index_sequence<I...>) noexcept(
    noexcept(std::forward<Fn>(fn)(decomposition_get<I>(std::forward<S>(s))...)))
    -> decltype(std::forward<Fn>(fn)(
        decomposition_get<I>(std::forward<S>(s))...)) {
  return std::forward<Fn>(fn)(decomposition_get<I>(static_cast<S &&>(s))...);
}

} // namespace detail

template <detail::decomposable_sender S>
using tag_of_t =
    std::decay_t<decltype(detail::decomposition_get<0>(std::declval<S>()))>;

template <detail::decomposable_sender S, class Fn>
constexpr auto
decompose_sender(S &&s, Fn &&fn) noexcept(noexcept(detail::decompose(
    std::forward<S>(s), std::forward<Fn>(fn),
    std::make_index_sequence<detail::decomposition_size<S>>{})))
    -> decltype(detail::decompose(
        std::forward<S>(s), std::forward<Fn>(fn),
        std::make_index_sequence<detail::decomposition_size<S>>{})) {
  return detail::decompose(
      std::forward<S>(s), std::forward<Fn>(fn),
      std::make_index_sequence<detail::decomposition_size<S>>{});
}

namespace detail {

template <class Tag, class S, class... Env>
concept has_sender_transform = requires(Tag &tag, S &&s, const Env &...env) {
  tag.transform_sender(std::forward<S>(s), env...);
};

template <class Domain, class S, class Env>
concept has_env_transform = requires(Domain &dom, S &&s, Env &&env) {
  dom.transform_env(std::forward<S>(s), std::forward<Env>(env));
};

template <class S, class... Env>
concept has_tag_transform = requires(S &&s, const Env &...env) {
  tag_of_t<S>{}.transform_sender(std::forward<S>(s), env...);
};

} // namespace detail

struct default_domain {
  template <sender S, class... Env>
    requires(sizeof...(Env) <= 1 && (std::destructible<Env> && ...)) &&
            requires(S &&s, const Env &...env) {
              {
                tag_of_t<S>{}.transform_sender(std::forward<S>(s), env...)
              } -> sender;
            }
  static constexpr decltype(auto)
  transform_sender(S &&s, const Env &...env) noexcept(
      noexcept(tag_of_t<S>{}.transform_sender(std::forward<S>(s), env...))) {
    return tag_of_t<S>{}.transform_sender(std::forward<S>(s), env...);
  }

  template <sender S, class... Env>
    requires(sizeof...(Env) <= 1 && (std::destructible<Env> && ...)) &&
            (!detail::has_tag_transform<S, Env...>)
  static constexpr S &&transform_sender(S &&s, const Env &...) noexcept {
    return std::forward<S>(s);
  }

  template <sender S, std::destructible Env>
  static constexpr decltype(auto) transform_env(S &&s, Env &&env) noexcept {
    if constexpr (requires {
                    tag_of_t<S>{}.transform_env(std::forward<S>(s),
                                                std::forward<Env>(env));
                  }) {
      static_assert(noexcept(tag_of_t<S>{}.transform_env(
                        std::forward<S>(s), std::forward<Env>(env))),
                    "tag transform_env must be nonthrowing");

      static_assert(std::destructible<decltype(tag_of_t<S>{}.transform_env(
                        std::forward<S>(s), std::forward<Env>(env)))>,
                    "tag transform_env must return a queryable environment");

      return tag_of_t<S>{}.transform_env(std::forward<S>(s),
                                         std::forward<Env>(env));
    } else {
      static_assert(noexcept(static_cast<Env>(std::forward<Env>(env))),
                    "default transform_env must be nonthrowing");

      return static_cast<Env>(std::forward<Env>(env));
    }
  }

  template <class Tag, sender S, class... Args>
  static constexpr auto apply_sender(Tag, S &&s, Args &&...args) noexcept(
      noexcept(Tag{}.apply_sender(std::forward<S>(s),
                                  std::forward<Args>(args)...)))
      -> decltype(Tag{}.apply_sender(std::forward<S>(s),
                                     std::forward<Args>(args)...)) {
    return Tag{}.apply_sender(std::forward<S>(s), std::forward<Args>(args)...);
  }
};

namespace detail {

template <class...> struct type_list {};

template <class D, class S, class... Env>
  requires has_sender_transform<D, S, Env...>
constexpr decltype(auto)
transform_once(D &domain, S &&s, const Env &...env) noexcept(
    noexcept(domain.transform_sender(std::forward<S>(s), env...))) {
  return domain.transform_sender(std::forward<S>(s), env...);
}

template <class D, class S, class... Env>
  requires(!has_sender_transform<D, S, Env...>) &&
          requires(S &&s, const Env &...env) {
            default_domain::transform_sender(std::forward<S>(s), env...);
          }
constexpr decltype(auto) transform_once(D &, S &&s, const Env &...env) noexcept(
    noexcept(default_domain::transform_sender(std::forward<S>(s), env...))) {
  return default_domain::transform_sender(std::forward<S>(s), env...);
}

template <class Seen, class D, class S, class... Env> struct transform_plan {};

template <class D, class S, class... Env>
using transform_step_t = decltype(transform_once(
    std::declval<D &>(), std::declval<S>(), std::declval<const Env &>()...));

struct return_transformed_sender {};

template <class Result> struct own_transformed_sender {
  template <class D, class S, class... Env>
    requires std::constructible_from<Result, transform_step_t<D, S, Env...>>
  constexpr Result operator()(D &domain, S &&s, const Env &...env) const
      noexcept(noexcept(Result(transform_once(domain, std::forward<S>(s),
                                              env...)))) {
    return Result(transform_once(domain, std::forward<S>(s), env...));
  }
};

template <class... Seen, class D, sender S, class... Env>
  requires sender<transform_step_t<D, S, Env...>> &&
           std::same_as<std::remove_cvref_t<S>,
                        std::remove_cvref_t<transform_step_t<D, S, Env...>>>
struct transform_plan<type_list<Seen...>, D, S, Env...> {
  using result_type = transform_step_t<D, S, Env...>;
  static constexpr bool has_intermediate_value = false;

  static constexpr decltype(auto)
  run(D &domain, S &&s, return_transformed_sender, const Env &...env) noexcept(
      noexcept(transform_once(domain, std::forward<S>(s), env...))) {
    return transform_once(domain, std::forward<S>(s), env...);
  }

  template <class F>
    requires std::invocable<F, D &, S, const Env &...>
  static constexpr decltype(auto)
  run(D &domain, S &&s, F &&fn, const Env &...env) noexcept(
      noexcept(std::forward<F>(fn)(domain, std::forward<S>(s), env...))) {
    return std::forward<F>(fn)(domain, std::forward<S>(s), env...);
  }
};

template <class D, class Next, class S, class F, class... Env>
constexpr auto
continue_transform(D domain, S &&s, F &&fn, const Env &...env) noexcept(
    noexcept(Next::run(domain, std::forward<S>(s), std::forward<F>(fn),
                       env...)))
    -> decltype(Next::run(domain, std::forward<S>(s), std::forward<F>(fn),
                          env...)) {
  return Next::run(domain, std::forward<S>(s), std::forward<F>(fn), env...);
}

template <class... Seen, class D, sender S, class... Env>
  requires(!std::same_as<std::remove_cvref_t<S>,
                         std::remove_cvref_t<transform_step_t<D, S, Env...>>> &&
           sizeof...(Seen) < 64 &&
           (!std::same_as<std::remove_cvref_t<transform_step_t<D, S, Env...>>,
                          Seen> &&
            ...)) &&
          std::is_convertible_v<D &, D> && requires {
            typename transform_plan<type_list<Seen..., std::remove_cvref_t<S>>,
                                    D, transform_step_t<D, S, Env...>,
                                    Env...>::result_type;
          }
struct transform_plan<type_list<Seen...>, D, S, Env...> {
  using step = transform_step_t<D, S, Env...>;
  using next = transform_plan<type_list<Seen..., std::remove_cvref_t<S>>, D,
                              step, Env...>;
  using result_type = next::result_type;
  static constexpr bool has_intermediate_value =
      !std::is_reference_v<step> || next::has_intermediate_value;

  template <class F>
  static constexpr auto
  run(D &domain, S &&s, F &&fn, const Env &...env) noexcept(
      noexcept(continue_transform<D, next>(
          domain, transform_once(domain, std::forward<S>(s), env...),
          std::forward<F>(fn), env...)))
      -> decltype(continue_transform<D, next>(
          domain, transform_once(domain, std::forward<S>(s), env...),
          std::forward<F>(fn), env...)) {
    return continue_transform<D, next>(
        domain, transform_once(domain, std::forward<S>(s), env...),
        std::forward<F>(fn), env...);
  }
};

template <class D, class S, class... Env>
using transform_plan_t = transform_plan<type_list<>, D, S, Env...>;

// Only the public transform result can escape the current full-expression.
// If an intermediate was a value, a final reference may point into it.
template <class Plan>
using transform_result_policy_t = std::conditional_t<
    Plan::has_intermediate_value &&
        std::is_reference_v<typename Plan::result_type>,
    own_transformed_sender<std::remove_reference_t<typename Plan::result_type>>,
    return_transformed_sender>;

} // namespace detail

template <class Domain, sender S, class... Env>
  requires(sizeof...(Env) <= 1 && (std::destructible<Env> && ...)) &&
          requires(Domain &domain, S &&s, const Env &...env) {
            detail::transform_plan_t<Domain, S, Env...>::run(
                domain, std::forward<S>(s),
                detail::transform_result_policy_t<
                    detail::transform_plan_t<Domain, S, Env...>>{},
                env...);
          }
constexpr decltype(auto)
transform_sender(Domain domain, S &&s, const Env &...env) noexcept(
    noexcept(detail::transform_plan_t<Domain, S, Env...>::run(
        domain, std::forward<S>(s),
        detail::transform_result_policy_t<
            detail::transform_plan_t<Domain, S, Env...>>{},
        env...))) {
  using plan = detail::transform_plan_t<Domain, S, Env...>;

  return plan::run(domain, std::forward<S>(s),
                   detail::transform_result_policy_t<plan>{}, env...);
}

template <class Domain, sender S, std::destructible Env>
constexpr decltype(auto) transform_env(Domain domain, S &&s,
                                       Env &&env) noexcept {
  if constexpr (detail::has_env_transform<Domain, S, Env>) {
    static_assert(noexcept(domain.transform_env(std::forward<S>(s),
                                                std::forward<Env>(env))),
                  "domain transform_env must be nonthrowing");

    static_assert(std::destructible<decltype(domain.transform_env(
                      std::forward<S>(s), std::forward<Env>(env)))>,
                  "domain transform_env must return a queryable environment");

    return domain.transform_env(std::forward<S>(s), std::forward<Env>(env));
  } else {
    return default_domain::transform_env(std::forward<S>(s),
                                         std::forward<Env>(env));
  }
}

template <class Domain, class Tag, sender S, class... Args>
constexpr auto apply_sender(Domain domain, Tag, S &&s, Args &&...args) noexcept(
    noexcept(domain.apply_sender(Tag{}, std::forward<S>(s),
                                 std::forward<Args>(args)...)))
    -> decltype(domain.apply_sender(Tag{}, std::forward<S>(s),
                                    std::forward<Args>(args)...)) {
  return domain.apply_sender(Tag{}, std::forward<S>(s),
                             std::forward<Args>(args)...);
}

template <class Domain, class Tag, sender S, class... Args>
  requires(!requires(Domain &domain, S &&s, Args &&...args) {
    domain.apply_sender(Tag{}, std::forward<S>(s), std::forward<Args>(args)...);
  })
constexpr auto apply_sender(Domain, Tag, S &&s, Args &&...args) noexcept(
    noexcept(default_domain::apply_sender(Tag{}, std::forward<S>(s),
                                          std::forward<Args>(args)...)))
    -> decltype(default_domain::apply_sender(Tag{}, std::forward<S>(s),
                                             std::forward<Args>(args)...)) {
  return default_domain::apply_sender(Tag{}, std::forward<S>(s),
                                      std::forward<Args>(args)...);
}

struct continues_on_t;

namespace detail {

template <class... Lists> struct concatenate;

template <> struct concatenate<> {
  using type = type_list<>;
};

template <class... Ts> struct concatenate<type_list<Ts...>> {
  using type = type_list<Ts...>;
};

template <class... Ts, class... Us, class... Rest>
struct concatenate<type_list<Ts...>, type_list<Us...>, Rest...>
    : concatenate<type_list<Ts..., Us...>, Rest...> {};

template <class... Lists> using concatenate_t = concatenate<Lists...>::type;

template <class S, class Tag, class = void> struct completion_domain_for {
  using type = type_list<>;
};

template <class S, class Tag>
using completion_domain_query_t = decltype(get_domain(
    get_completion_scheduler<Tag>(get_env(std::declval<const S &>()))));

template <class S, class Tag>
struct completion_domain_for<S, Tag,
                             std::void_t<completion_domain_query_t<S, Tag>>> {
  using type = type_list<completion_domain_query_t<S, Tag>>;
};

template <class List> struct common_domain;

template <class... Domains>
struct common_domain<type_list<Domains...>> : std::common_type<Domains...> {};

template <class S>
using completion_domain_t = common_domain<concatenate_t<
    typename completion_domain_for<S, set_value_t>::type,
    typename completion_domain_for<S, set_error_t>::type,
    typename completion_domain_for<S, set_stopped_t>::type>>::type;

template <class T>
concept nonvoid = !std::is_void_v<T>;

template <class S> constexpr auto get_domain_early(const S &s) noexcept {
  if constexpr (requires { get_domain(get_env(s)); }) {
    return std::decay_t<decltype(get_domain(get_env(s)))>{};
  } else if constexpr (requires { typename completion_domain_t<S>; }) {
    return std::decay_t<completion_domain_t<S>>{};
  } else {
    return default_domain{};
  }
}

template <class S, class Env>
constexpr auto get_domain_late(const S &s, const Env &env) noexcept {
  if constexpr (requires {
                  requires std::same_as<tag_of_t<const S &>, continues_on_t>;
                }) {
    using Sch = decltype(decomposition_get<1>(s));
    if constexpr (requires { get_domain(std::declval<Sch>()); }) {
      return std::decay_t<decltype(get_domain(std::declval<Sch>()))>{};
    } else {
      return default_domain{};
    }
  } else if constexpr (requires {
                         { get_domain(get_env(s)) } -> nonvoid;
                       }) {
    return std::decay_t<decltype(get_domain(get_env(s)))>{};
  } else if constexpr (requires { requires nonvoid<completion_domain_t<S>>; }) {
    return std::decay_t<completion_domain_t<S>>{};
  } else if constexpr (requires {
                         { get_domain(env) } -> nonvoid;
                       }) {
    return std::decay_t<decltype(get_domain(env))>{};
  } else if constexpr (requires {
                         { get_domain(get_scheduler(env)) } -> nonvoid;
                       }) {
    return std::decay_t<decltype(get_domain(get_scheduler(env)))>{};
  } else {
    return default_domain{};
  }
}

template <class S, class Env>
using late_domain_t = decltype(get_domain_late(std::declval<const S &>(),
                                               std::declval<const Env &>()));

template <class S, class Env>
using late_transform_plan_t =
    transform_plan_t<late_domain_t<S, Env>, S,
                     std::remove_const_t<std::remove_reference_t<Env>>>;

template <class S, class Env, class F>
constexpr auto
with_late_transform(S &&s, const Env &env, F &&fn) noexcept(noexcept(
    continue_transform<late_domain_t<S, Env>, late_transform_plan_t<S, Env>>(
        late_domain_t<S, Env>{}, std::forward<S>(s), std::forward<F>(fn),
        env))) -> decltype(continue_transform<late_domain_t<S, Env>,
                                              late_transform_plan_t<S, Env>>(
    late_domain_t<S, Env>{}, std::forward<S>(s), std::forward<F>(fn), env)) {
  return continue_transform<late_domain_t<S, Env>,
                            late_transform_plan_t<S, Env>>(
      late_domain_t<S, Env>{}, std::forward<S>(s), std::forward<F>(fn), env);
}

template <class S, class Env>
using late_sender_t = late_transform_plan_t<S, Env>::result_type;

// Unlike declval, this preserves a prvalue result for a by-value object
// parameter. This function is only used in unevaluated operands.
template <class S, class Env>
auto late_sender_expression() -> late_sender_t<S, Env>;

template <class Tag, class Data, class... Children> struct sender_expression;

template <class S> inline constexpr bool uses_typed_signature_discovery = false;

template <class Tag, class Data, class... Children>
inline constexpr bool
    uses_typed_signature_discovery<sender_expression<Tag, Data, Children...>> =
        true;

// Library expressions that depend on the exact environment result type can
// query it without going through a second forwarding-reference deduction.
template <class S, class Env, class ExactEnv>
  requires uses_typed_signature_discovery<
      std::remove_cvref_t<late_sender_t<S, Env>>>
auto discover_signatures(int)
    -> decltype(late_sender_expression<S, Env>()
                    .template get_completion_signatures_for_env<ExactEnv>());

template <class S, class Env, class ExactEnv>
auto discover_signatures(long)
    -> decltype(late_sender_expression<S, Env>().get_completion_signatures(
        std::declval<Env>()));

template <class S, class Env, class ExactEnv>
auto discover_signatures(...) ->
    typename std::remove_cvref_t<late_sender_t<S, Env>>::completion_signatures;

template <class S, class Env, class ExactEnv = Env>
using discovered_signatures_t =
    decltype(discover_signatures<S, Env, ExactEnv>(0));

template <class R> struct connect_transformed_sender {
  R &&receiver;

  template <class D, class S, class... Env>
  constexpr auto operator()(D &domain, S &&s, const Env &...env) const
      noexcept(noexcept(transform_once(domain, std::forward<S>(s), env...)
                            .connect(std::forward<R>(receiver))))
          -> decltype(transform_once(domain, std::forward<S>(s), env...)
                          .connect(std::forward<R>(receiver))) {
    // Keep the terminal prvalue as the object expression; taking it as a
    // forwarding argument would add a move into a by-value object parameter.
    return transform_once(domain, std::forward<S>(s), env...)
        .connect(std::forward<R>(receiver));
  }
};

} // namespace detail

struct get_completion_signatures_t {
  template <sender S, class Env>
  constexpr auto operator()(S &&, Env &&) const
      noexcept(noexcept(detail::discovered_signatures_t<S, Env, Env &&>()))
          -> decltype(detail::discovered_signatures_t<S, Env, Env &&>()) {
    return detail::discovered_signatures_t<S, Env, Env &&>();
  }
};

inline constexpr get_completion_signatures_t get_completion_signatures{};

template <class S, class Env = empty_env>
concept sender_in = sender<S> && std::destructible<Env> && requires {
  requires detail::is_completion_signatures<
      detail::discovered_signatures_t<S, Env>>;
};

template <class S, class Env = empty_env>
  requires sender_in<S, Env>
using completion_signatures_of_t = detail::discovered_signatures_t<S, Env>;

struct connect_t {
  template <sender S, receiver R>
    requires requires(S &&s, R &&r) {
      {
        detail::with_late_transform(
            std::forward<S>(s), get_env(r),
            detail::connect_transformed_sender<R>{std::forward<R>(r)})
      } -> operation_state;
    } && (detail::execution_exceptions ||
          !requires { typename tag_of_t<S>::nonthrowing_connection; } ||
          noexcept(detail::with_late_transform(
              std::declval<S>(), get_env(std::declval<R &>()),
              detail::connect_transformed_sender<R>{std::declval<R>()})))
  constexpr decltype(auto) operator()(S && s, R && r) const
      noexcept(noexcept(detail::with_late_transform(
          std::forward<S>(s), get_env(r),
          detail::connect_transformed_sender<R>{std::forward<R>(r)}))) {
    return detail::with_late_transform(
        std::forward<S>(s), get_env(r),
        detail::connect_transformed_sender<R>{std::forward<R>(r)});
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

namespace detail {

template <class List, class... Ts> struct unique_types;

template <class... Found> struct unique_types<type_list<Found...>> {
  using type = type_list<Found...>;
};

template <class... Found, class T, class... Ts>
struct unique_types<type_list<Found...>, T, Ts...>
    : unique_types<
          std::conditional_t<(std::same_as<T, Found> || ...),
                             type_list<Found...>, type_list<Found..., T>>,
          Ts...> {};

template <template <class...> class To, class List> struct rebind {};

template <template <class...> class To, class... Ts>
  requires requires { typename To<Ts...>; }
struct rebind<To, type_list<Ts...>> {
  using type = To<Ts...>;
};

template <class... Ts> using decayed_tuple = std::tuple<std::decay_t<Ts>...>;

struct empty_variant {
  empty_variant() = delete;
};

template <class... Ts>
using variant_or_empty = std::conditional_t<
    sizeof...(Ts) == 0, empty_variant,
    typename rebind<
        std::variant,
        typename unique_types<type_list<>, std::decay_t<Ts>...>::type>::type>;

template <class Tag, template <class...> class Convert, class Sig>
struct select_signature {};

template <class Tag, template <class...> class Convert, class Other,
          class... Args>
  requires(!std::same_as<Tag, Other>)
struct select_signature<Tag, Convert, Other(Args...)> {
  using type = type_list<>;
};

template <class Tag, template <class...> class Convert, class... Args>
  requires requires { typename Convert<Args...>; }
struct select_signature<Tag, Convert, Tag(Args...)> {
  using type = type_list<Convert<Args...>>;
};

template <class Tag, class Signatures, template <class...> class Convert>
struct gather {};

template <class Tag, class... Sigs, template <class...> class Convert>
  requires(requires { typename select_signature<Tag, Convert, Sigs>::type; } &&
           ...)
struct gather<Tag, completion_signatures<Sigs...>, Convert> {
  using type =
      concatenate_t<typename select_signature<Tag, Convert, Sigs>::type...>;
};

template <class Tag, class Signatures, template <class...> class Convert,
          template <class...> class Output = type_list>
using gather_t =
    rebind<Output, typename gather<Tag, Signatures, Convert>::type>::type;

template <class Signatures>
inline constexpr bool has_stopped =
    !std::same_as<gather_t<set_stopped_t, Signatures, type_list>, type_list<>>;

template <class... Values>
using default_set_value = completion_signatures<set_value_t(Values...)>;

template <class Error>
using default_set_error = completion_signatures<set_error_t(Error)>;

template <class Signatures> struct signatures_as_list;

template <class... Sigs>
struct signatures_as_list<completion_signatures<Sigs...>> {
  using type = type_list<Sigs...>;
};

template <class... Sigs>
using unique_signatures =
    rebind<completion_signatures,
           typename unique_types<type_list<>, Sigs...>::type>::type;

template <class List> struct merge_signatures {};

template <class... Sets>
  requires(is_completion_signatures<Sets> && ...)
struct merge_signatures<type_list<Sets...>> {
  using type =
      rebind<unique_signatures,
             concatenate_t<typename signatures_as_list<Sets>::type...>>::type;
};

} // namespace detail

template <class S, class Env = empty_env,
          template <class...> class Tuple = detail::decayed_tuple,
          template <class...> class Variant = detail::variant_or_empty>
  requires sender_in<S, Env>
using value_types_of_t =
    detail::gather_t<set_value_t, completion_signatures_of_t<S, Env>, Tuple,
                     Variant>;

template <class S, class Env = empty_env,
          template <class...> class Variant = detail::variant_or_empty>
  requires sender_in<S, Env>
using error_types_of_t =
    detail::gather_t<set_error_t, completion_signatures_of_t<S, Env>,
                     std::type_identity_t, Variant>;

template <class S, class Env = empty_env>
  requires sender_in<S, Env>
inline constexpr bool sends_stopped =
    detail::has_stopped<completion_signatures_of_t<S, Env>>;

template <class Input, class Additional = completion_signatures<>,
          template <class...> class SetValue = detail::default_set_value,
          template <class> class SetError = detail::default_set_error,
          class SetStopped = completion_signatures<set_stopped_t()>>
  requires detail::is_completion_signatures<Input> &&
               detail::is_completion_signatures<Additional> &&
               detail::is_completion_signatures<SetStopped>
using transform_completion_signatures = detail::merge_signatures<
    detail::concatenate_t<detail::type_list<Additional>,
                          detail::gather_t<set_value_t, Input, SetValue>,
                          detail::gather_t<set_error_t, Input, SetError>,
                          detail::type_list<std::conditional_t<
                              detail::has_stopped<Input>, SetStopped,
                              completion_signatures<>>>>>::type;

template <class S, class Env = empty_env,
          class Additional = completion_signatures<>,
          template <class...> class SetValue = detail::default_set_value,
          template <class> class SetError = detail::default_set_error,
          class SetStopped = completion_signatures<set_stopped_t()>>
  requires sender_in<S, Env>
using transform_completion_signatures_of =
    transform_completion_signatures<completion_signatures_of_t<S, Env>,
                                    Additional, SetValue, SetError, SetStopped>;

namespace detail {

// A type-based classification doesn't need a constructed key. C++23 permits
// the unknown reference in a constant expression that doesn't read its state.
template <class Query>
concept forwarding_query_type = requires {
  typename std::enable_if_t<sched_flow::forwarding_query(Query{})>;
} || requires(const Query &key) {
  typename std::enable_if_t<sched_flow::forwarding_query(key)>;
};

// Prvalue environments are owned. Reference results borrow from their
// original owner, typically the enclosing operation state.
template <class Env> struct forwarding_env {
  Env env;

  template <forwarding_query_type Query, class... Args>
    requires sched_flow::detail::has_query<Query, std::remove_reference_t<Env>,
                                           Args...>
  constexpr decltype(auto) query(const Query &key, Args &&...args) const
      noexcept(noexcept(
          std::as_const(env).query(key, std::forward<Args>(args)...))) {
    return std::as_const(env).query(key, std::forward<Args>(args)...);
  }
};

template <class Env> forwarding_env(Env &&) -> forwarding_env<Env>;

// Current scope dependencies follow the downstream receiver, even when a
// local property environment was copied from work in another scope.
struct enclosing_scope_query {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }
};

template <class Local, class Parent> struct joined_env {
  Local local;
  Parent parent;

  template <class Query, class... Args>
    requires(!std::same_as<Query, enclosing_scope_query>) &&
            sched_flow::detail::has_query<Query, std::remove_reference_t<Local>,
                                          Args...>
  constexpr decltype(auto) query(const Query &key, Args &&...args) const
      noexcept(noexcept(
          std::as_const(local).query(key, std::forward<Args>(args)...))) {
    return std::as_const(local).query(key, std::forward<Args>(args)...);
  }

  template <class Query, class... Args>
    requires(std::same_as<Query, enclosing_scope_query> ||
             !sched_flow::detail::has_query<
                 Query, std::remove_reference_t<Local>, Args...>) &&
            sched_flow::detail::has_query<
                Query, std::remove_reference_t<Parent>, Args...>
  constexpr decltype(auto) query(const Query &key, Args &&...args) const
      noexcept(noexcept(
          std::as_const(parent).query(key, std::forward<Args>(args)...))) {
    return std::as_const(parent).query(key, std::forward<Args>(args)...);
  }
};

template <class Local, class Parent>
joined_env(Local &&, Parent &&) -> joined_env<Local, Parent>;

template <class Tag, class Data, class... Children> struct sender_expression {
  using sender_concept = sender_t;
  std::tuple<Tag, Data, Children...> parts;

  template <std::size_t I, class Self>
  constexpr decltype(auto) get(this Self &&self) noexcept {
    return std::get<I>(std::forward<Self>(self).parts);
  }

  constexpr decltype(auto) get_env() const noexcept {
    return std::apply(
        [](const Tag &, const Data &data,
           const Children &...children) noexcept -> decltype(auto) {
          if constexpr (requires { Tag::get_attrs(data, children...); }) {
            static_assert(noexcept(Tag::get_attrs(data, children...)),
                          "get_attrs must be nonthrowing");

            return Tag::get_attrs(data, children...);
          } else if constexpr (sizeof...(Children) == 1) {
            return (forwarding_env<env_of_t<Children>>{execution::get_env(
                        children)},
                    ...);
          } else {
            return empty_env{};
          }
        },
        parts);
  }

  template <class Self, class Env, class Hook = Tag>
  constexpr auto
  get_completion_signatures(this Self &&self, Env &&env) noexcept(
      noexcept(Hook::get_completion_signatures(std::forward<Self>(self),
                                               std::forward<Env>(env))))
      -> decltype(Hook::get_completion_signatures(std::forward<Self>(self),
                                                  std::forward<Env>(env))) {
    return Hook::get_completion_signatures(std::forward<Self>(self),
                                           std::forward<Env>(env));
  }

  template <class Env, class Self, class Hook = Tag>
  auto get_completion_signatures_for_env(this Self &&) ->
      typename Hook::template signatures_for_env<Self, Env>;

  template <class Self, receiver R, class Hook = Tag>
  constexpr auto connect(this Self &&self, R &&receiver) noexcept(noexcept(
      Hook::connect(std::forward<Self>(self), std::forward<R>(receiver))))
      -> decltype(Hook::connect(std::forward<Self>(self),
                                std::forward<R>(receiver))) {
    return Hook::connect(std::forward<Self>(self), std::forward<R>(receiver));
  }
};

template <std::semiregular Tag, class Data, sender... Children>
  requires std::constructible_from<std::decay_t<Data>, Data>
constexpr auto
make_sender(Tag tag, Data &&data, Children &&...children) noexcept(
    std::is_nothrow_constructible_v<
        std::tuple<Tag, std::decay_t<Data>, std::decay_t<Children>...>, Tag,
        Data, Children...>) {
  return sender_expression<Tag, std::decay_t<Data>, std::decay_t<Children>...>{
      {std::move(tag), std::forward<Data>(data),
       std::forward<Children>(children)...}};
}

} // namespace detail

template <class Tag, class Data, class... Children>
struct sender_decomposition<detail::sender_expression<Tag, Data, Children...>> {
  static constexpr std::size_t size = 2 + sizeof...(Children);

  template <std::size_t I, class S>
  static constexpr decltype(auto) get(S &&s) noexcept {
    return std::forward<S>(s).template get<I>();
  }
};

} // namespace sched_flow::execution

#include <sched-flow/detail/dependent-operations.hpp>
#include <sched-flow/detail/execution-transitions.hpp>
#include <sched-flow/detail/fan-in.hpp>
#include <sched-flow/detail/inline-senders.hpp>
#include <sched-flow/detail/split.hpp>

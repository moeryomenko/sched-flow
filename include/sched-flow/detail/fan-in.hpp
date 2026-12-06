#pragma once

#include <sched-flow/detail/dependent-operations.hpp>
#include <sched-flow/detail/normalization.hpp>

#include <cassert>
#include <cstdint>

namespace sched_flow::execution {

namespace detail {

struct child_stop_env {
  inplace_stop_token token;
  inplace_stop_token query(get_stop_token_t) const noexcept { return token; }
};

struct request_child_stop {
  void *state;
  void (*request)(void *) noexcept;
  void operator()() const noexcept { request(state); }
};

template <class Env> using fan_stop_env = joined_env<child_stop_env, Env>;
template <class Env> using fan_env = child_scope_env<fan_stop_env<Env>, Env>;

template <class... Args> using fan_value = std::tuple<std::decay_t<Args>...>;

template <class List> struct single_fan_value {};
template <> struct single_fan_value<type_list<>> : std::type_identity<void> {};
template <class Tuple>
struct single_fan_value<type_list<Tuple>> : std::type_identity<Tuple> {};

template <class... Args>
using fan_value_signature = completion_signatures<set_value_t(Args...)>;

template <class Tuple> struct fan_value_types;
template <> struct fan_value_types<void> : std::type_identity<type_list<>> {};
template <class... Args>
struct fan_value_types<std::tuple<Args...>>
    : std::type_identity<type_list<Args...>> {};

template <class Sig> struct fan_capture;

template <class Channel, class... Args> struct fan_capture<Channel(Args...)> {
  static constexpr bool valid =
      (std::constructible_from<std::decay_t<Args>, Args> && ...);
  static constexpr bool nothrow =
      (std::is_nothrow_constructible_v<std::decay_t<Args>, Args> && ...);
};

template <bool Static, class Signatures> struct fan_input {};

template <bool Static, class... Sigs>
  requires((fan_capture<Sigs>::valid && ...)) &&
          (!Static || (fan_capture<Sigs>::nothrow && ...))
struct fan_input<Static, completion_signatures<Sigs...>>
    : single_fan_value<
          gather_t<set_value_t, unique_signatures<Sigs...>, fan_value>> {
  using errors =
      gather_t<set_error_t, completion_signatures<Sigs...>, std::decay_t>;
  static constexpr bool nothrow = (fan_capture<Sigs>::nothrow && ...);
};

struct no_fan_error {};
template <class... Errors>
using fan_error_storage = unique_variant<no_fan_error, Errors...>;

template <class... Errors>
using fan_error_signatures = completion_signatures<set_error_t(Errors)...>;

template <class Env, class... Children>
  requires(routed_sender<Children, fan_env<Env>> && ...) &&
          ((!static_storage_env<Env> ||
            nothrow_routed_sender<Children, fan_env<Env>>) &&
           ...) &&
          (requires {
            typename fan_input<
                static_storage_env<Env>,
                completion_signatures_of_t<Children, fan_env<Env>>>::type;
          } && ...)
struct fan_plan {
  template <class Child>
  using Input = fan_input<static_storage_env<Env>,
                          completion_signatures_of_t<Child, fan_env<Env>>>;

  static constexpr bool has_value =
      (!std::is_void_v<typename Input<Children>::type> && ...);
  static constexpr bool nothrow = (Input<Children>::nothrow && ...);

  using Errors = concatenate_t<
      typename Input<Children>::errors...,
      std::conditional_t<nothrow, type_list<>, type_list<std::exception_ptr>>>;
  using ErrorStorage = typename rebind<fan_error_storage, Errors>::type;
  using ValueSignature =
      typename rebind<fan_value_signature,
                      concatenate_t<typename fan_value_types<
                          typename Input<Children>::type>::type...>>::type;
  using Signatures = typename merge_signatures<type_list<
      std::conditional_t<has_value, ValueSignature, completion_signatures<>>,
      typename rebind<fan_error_signatures, Errors>::type,
      completion_signatures<set_stopped_t()>>>::type;
};

template <class S, class Env, std::size_t... I>
auto plan_fan(std::index_sequence<I...>)
    -> fan_plan<Env, sender_part_t<S, I + 2>...>;

template <class S>
using fan_indices = std::make_index_sequence<decomposition_size<S> - 2>;

template <class S, class Env>
using fan_plan_t = decltype(plan_fan<S, Env>(fan_indices<S>{}));

template <class State, std::size_t Index> struct fan_route {
  State *state;

  auto input_env() const noexcept { return state->input_env(); }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    state->template complete<Index, Channel>(std::forward<Args>(args)...);
  }
};

template <class F> struct fan_initializer {
  F construct;
  operator std::invoke_result_t<F>() && noexcept(
      std::is_nothrow_invocable_v<F>) {
    return std::move(construct)();
  }
};

template <class T> T &engaged_fan_slot(std::optional<T> &slot) noexcept {
  assert(slot.has_value());
  return *slot;
}

template <class S, class R, class Indices> struct fan_control;

template <class S, class R, std::size_t... I>
struct fan_control<S, R, std::index_sequence<I...>>
    : child_control_lifetime<fan_control<S, R, std::index_sequence<I...>>,
                             static_storage_env<env_of_t<R>>> {
  using Env = fan_env<env_of_t<R>>;
  using Plan = fan_plan_t<S, env_of_t<R>>;

  template <std::size_t J> using Child = sender_part_t<S, J + 2>;
  template <std::size_t J> using Input = input_receiver_t<Child<J>, Env>;
  template <std::size_t J>
  using Operation = connect_result_t<Child<J>, Input<J>>;
  using Token =
      decltype(get_stop_token(execution::get_env(std::declval<R &>())));
  using Callback = stop_callback_for_t<Token, request_child_stop>;

  static constexpr auto nested_storage = [] {
    static_storage_requirements total{0, 1};
    ((total = add_storage(total, operation_storage<Operation<I>>::value)), ...);

    return total;
  }();

  template <class Receiver>
  explicit fan_control(S &&source, Receiver &&receiver) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      (nothrow_routed_sender<Child<I>, Env> && ...))
      : scope_retirement(hold_child_retirement(receiver)),
        receiver(std::forward<Receiver>(receiver)),
        routes{fan_route<fan_control, I>{this}...} {
    (std::get<I>(children).emplace(
         fan_initializer{[&]() noexcept(nothrow_routed_sender<Child<I>, Env>) {
           return execution::connect(
               std::forward<S>(source).template get<I + 2>(),
               Input<I>{
                   &std::get<I>(routes),
                   &Input<I>::template routes_for<fan_route<fan_control, I>,
                                                  true>});
         }}),
     ...);
    this->register_retirement(execution::get_env(this->receiver));
  }

  Env input_env() const noexcept {
    return with_held_scopes(
        scope_retirement, [&]() noexcept -> fan_stop_env<env_of_t<R>> {
          return {{stop.get_token()}, execution::get_env(receiver)};
        });
  }

  void start() noexcept {
    callback.emplace(
        get_stop_token(execution::get_env(receiver)),
        request_child_stop{this, [](void *state) noexcept {
                             auto &control = *static_cast<fan_control *>(state);
                             [[maybe_unused]] auto active = control.pin();
                             control.stop.request_stop();
                           }});
    if (stop.stop_requested()) {
      callback.reset();
      execution::set_stopped(std::move(receiver));

      return;
    }

    (execution::start(engaged_fan_slot(std::get<I>(children))), ...);
    arrive(); // Retire the separate start obligation after every start returns.
  }

  template <std::size_t J, class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, set_error_t>) {
      record_error(std::forward<Args>(args)...);
    } else if constexpr (std::same_as<Channel, set_stopped_t>) {
      auto expected = Outcome::value;
      if (outcome.compare_exchange_strong(expected, Outcome::stopped)) {
        stop.request_stop();
      }
    } else if constexpr (Plan::has_value) {
      if (outcome.load() == Outcome::value) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        if constexpr (!(std::is_nothrow_constructible_v<std::decay_t<Args>,
                                                        Args> &&
                        ...)) {
          try {
            std::get<J>(values).emplace(std::forward<Args>(args)...);
          } catch (...) {
            record_error(std::current_exception());
          }
        } else
#endif
        {
          std::get<J>(values).emplace(std::forward<Args>(args)...);
        }
      }
    }

    arrive();
  }

  template <class Error> void record_error(Error &&error) noexcept {
    if (outcome.exchange(Outcome::error) != Outcome::error) {
      auto capture =
          [&]() noexcept(
              std::is_nothrow_constructible_v<std::decay_t<Error>, Error>) {
            errors.template emplace<std::decay_t<Error>>(
                std::forward<Error>(error));
          };
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
      if constexpr (!noexcept(capture())) {
        try {
          capture();
        } catch (...) {
          errors.template emplace<std::exception_ptr>(std::current_exception());
        }
      } else
#endif
      {
        capture();
      }

      stop.request_stop();
    }
  }

  void arrive() noexcept {
    if (remaining.fetch_sub(1, std::memory_order_acq_rel) != 1) {
      return;
    }

    callback.reset();
    switch (outcome.load(std::memory_order_relaxed)) {
    case Outcome::error:
      std::visit(
          [&](auto &error) noexcept {
            if constexpr (!std::same_as<std::remove_cvref_t<decltype(error)>,
                                        no_fan_error>) {
              execution::set_error(std::move(receiver), std::move(error));
            }
          },
          errors);

      return;
    case Outcome::stopped:
      execution::set_stopped(std::move(receiver));

      return;
    case Outcome::value:
      if constexpr (Plan::has_value) {
        std::apply(
            [&](auto &...args) noexcept {
              execution::set_value(std::move(receiver), std::move(args)...);
            },
            std::tuple_cat(std::apply(
                [](auto &...args) noexcept { return std::tie(args...); },
                engaged_fan_slot(std::get<I>(values)))...));
      }

      return;
    }
  }

  enum class Outcome : std::uint8_t { value, stopped, error };
  [[no_unique_address]] child_retirement_t<env_of_t<R>> scope_retirement;
  R receiver;
  inplace_stop_source stop;
  std::atomic<std::size_t> remaining{sizeof...(I) + 1};
  std::atomic<Outcome> outcome{Outcome::value};
  typename Plan::ErrorStorage errors;
  std::tuple<std::optional<std::conditional_t<
      Plan::has_value, typename Plan::template Input<Child<I>>::type,
      std::tuple<>>>...>
      values;
  std::optional<Callback> callback;
  std::tuple<fan_route<fan_control, I>...> routes;
  std::tuple<std::optional<Operation<I>>...> children;
};

template <class... S>
using fan_domain = std::common_type_t<decltype(get_domain_early(
    std::declval<const std::remove_reference_t<S> &>()))...>;

template <class Tag, class... S>
using fan_expression = std::decay_t<decltype(transform_sender(
    fan_domain<S...>{},
    make_sender(Tag{}, empty_env{}, std::declval<S>()...)))>;

template <class Tag, class... S, class Result = fan_expression<Tag, S...>>
constexpr Result
make_fan(S &&...children) noexcept(noexcept(Result(transform_sender(
    fan_domain<S...>{},
    make_sender(Tag{}, empty_env{}, std::forward<S>(children)...))))) {
  return Result(transform_sender(
      fan_domain<S...>{},
      make_sender(Tag{}, empty_env{}, std::forward<S>(children)...)));
}

template <class Tag> struct fan_factory {
private:
  friend Tag;
  constexpr fan_factory() = default;

public:
  template <sender... S>
    requires(sizeof...(S) > 0) && (sender_capture<S> && ...) &&
            requires { make_fan<Tag>(std::declval<S>()...); } &&
            (execution_exceptions ||
             noexcept(make_fan<Tag>(std::declval<S>()...)))
  constexpr auto operator()(S &&...children) const
      noexcept(noexcept(make_fan<Tag>(std::forward<S>(children)...))) {
    return make_fan<Tag>(std::forward<S>(children)...);
  }

  template <class... Children>
  static constexpr auto get_attrs(empty_env, const Children &...) noexcept {
    using Domain = fan_domain<Children...>;
    if constexpr (std::same_as<Domain, default_domain>) {
      return empty_env{};
    } else {
      return domain_environment<Domain>{};
    }
  }
};

template <class R>
concept nothrow_fan_callback =
    std::is_nothrow_constructible_v<
        stop_callback_for_t<decltype(get_stop_token(
                                execution::get_env(std::declval<R &>()))),
                            request_child_stop>,
        decltype(get_stop_token(execution::get_env(std::declval<R &>()))),
        request_child_stop> &&
    std::destructible<stop_callback_for_t<
        decltype(get_stop_token(execution::get_env(std::declval<R &>()))),
        request_child_stop>>;

template <class Policy, class Child, class Data, class R>
struct operation_storage<normalization_operation<Policy, Child, Data, R>>
    : operation_storage<
          connect_result_t<Child, typename normalization_operation<
                                      Policy, Child, Data, R>::ChildReceiver>> {
};

} // namespace detail

struct when_all_t : detail::fan_factory<when_all_t> {
  constexpr when_all_t() = default;
  using nonthrowing_connection = void;

  template <class S, class Env>
    requires(detail::execution_exceptions || detail::static_storage_env<Env>)
  using signatures_for_env = typename detail::fan_plan_t<S, Env>::Signatures;

  template <class S, class R>
    requires receiver_of<R, signatures_for_env<S, env_of_t<R>>> &&
             detail::nothrow_fan_callback<R> &&
             (!detail::static_storage_env<env_of_t<R>> ||
              std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
  static auto
  connect(S &&source,
          R &&receiver) noexcept(detail::static_storage_env<env_of_t<R>>) {
    using Control =
        detail::fan_control<S, std::remove_cvref_t<R>, detail::fan_indices<S>>;
    if constexpr (detail::static_storage_env<env_of_t<R>>) {
      auto &storage = detail::get_static_storage(execution::get_env(receiver));

      return detail::static_state_operation<Control>(
          storage.template construct<Control>(false, std::forward<S>(source),
                                              std::forward<R>(receiver)));
    } else {
      return detail::retained_operation<Control>(std::forward<S>(source),
                                                 std::forward<R>(receiver));
    }
  }
};

inline constexpr when_all_t when_all{};

struct when_all_with_variant_t : detail::fan_factory<when_all_with_variant_t> {
  constexpr when_all_with_variant_t() = default;
  using nonthrowing_connection = void;

private:
  template <class S, std::size_t... I>
  static constexpr auto
  normalize(S &&source, std::index_sequence<I...>) noexcept(noexcept(
      when_all(into_variant(std::forward<S>(source).template get<I + 2>())...)))
      -> decltype(when_all(
          into_variant(std::forward<S>(source).template get<I + 2>())...)) {
    return when_all(
        into_variant(std::forward_like<S>(source.template get<I + 2>()))...);
  }

public:
  template <class S, class Env>
  static constexpr auto transform_sender(S &&source, const Env &) noexcept(
      noexcept(normalize(std::forward<S>(source), detail::fan_indices<S>{})))
      -> decltype(normalize(std::forward<S>(source),
                            detail::fan_indices<S>{})) {
    return normalize(std::forward<S>(source), detail::fan_indices<S>{});
  }
};

inline constexpr when_all_with_variant_t when_all_with_variant{};

} // namespace sched_flow::execution

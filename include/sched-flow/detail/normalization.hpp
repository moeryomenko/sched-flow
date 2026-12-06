#pragma once

#include <sched-flow/detail/inline-senders.hpp>
#include <sched-flow/detail/static-operation-storage.hpp>

#include <optional>

namespace sched_flow::execution {

namespace detail {

template <class... Args>
  requires(std::constructible_from<std::decay_t<Args>, Args> && ...)
using owned_tuple = std::tuple<std::decay_t<Args>...>;

template <class...> struct optional_value;

template <class T> struct optional_value<T> {
  using type = std::decay_t<T>;
};

template <class T, class U, class... Ts> struct optional_value<T, U, Ts...> {
  using type = owned_tuple<T, U, Ts...>;
};

template <class T>
concept optional_payload =
    !std::same_as<T, std::in_place_t> && !std::same_as<T, std::nullopt_t>;

template <class... Args>
  requires requires { typename owned_tuple<Args...>; } &&
               optional_payload<typename optional_value<Args...>::type>
using optional_value_t = typename optional_value<Args...>::type;

struct passthrough_normalization {
  template <class... Args> using value_signatures = default_set_value<Args...>;
  using stopped_signatures = completion_signatures<set_stopped_t()>;

  template <class R, class Data, class... Args>
  static constexpr void value(R &receiver, Data &, Args &&...args) noexcept {
    execution::set_value(std::move(receiver), std::forward<Args>(args)...);
  }

  template <class R, class Data>
  static constexpr void stopped(R &receiver, Data &) noexcept {
    execution::set_stopped(std::move(receiver));
  }
};

template <class Variant, bool Static>
struct variant_normalization : passthrough_normalization {
  template <class... Args>
    requires std::constructible_from<Variant,
                                     std::in_place_type_t<owned_tuple<Args...>>,
                                     Args...> &&
                 (!Static ||
                  std::is_nothrow_constructible_v<owned_tuple<Args...>,
                                                  Args...>)
  using value_signatures = inline_result_signatures<
      Variant, std::is_nothrow_constructible_v<owned_tuple<Args...>, Args...>>;

  template <class R, class Data, class... Args>
  static constexpr void value(R &receiver, Data &, Args &&...args) noexcept {
    using Tuple = owned_tuple<Args...>;
    try_inline_completion(
        receiver,
        [&]() noexcept(std::is_nothrow_constructible_v<Tuple, Args...>) {
          execution::set_value(
              std::move(receiver),
              Variant(std::in_place_type<Tuple>, std::forward<Args>(args)...));
        });
  }
};

template <class Value>
struct optional_normalization : passthrough_normalization {
  using Result = std::optional<Value>;
  using stopped_signatures = default_set_value<Result>;

  template <class... Args>
    requires std::constructible_from<Value, Args...>
  using value_signatures =
      inline_result_signatures<Result,
                               std::is_nothrow_constructible_v<Value, Args...>>;

  template <class R, class Data, class... Args>
  static constexpr void value(R &receiver, Data &, Args &&...args) noexcept {
    try_inline_completion(
        receiver,
        [&]() noexcept(std::is_nothrow_constructible_v<Value, Args...>) {
          execution::set_value(
              std::move(receiver),
              Result(std::in_place, std::forward<Args>(args)...));
        });
  }

  template <class R, class Data>
  static constexpr void stopped(R &receiver, Data &) noexcept {
    execution::set_value(std::move(receiver), Result{});
  }
};

template <class Error> struct error_normalization : passthrough_normalization {
  using stopped_signatures = std::conditional_t<
      std::is_nothrow_move_constructible_v<Error>, default_set_error<Error>,
      completion_signatures<set_error_t(Error),
                            set_error_t(std::exception_ptr)>>;

  template <class R>
  static constexpr void stopped(R &receiver, Error &error) noexcept {
    try_inline_completion(
        receiver, [&]() noexcept(std::is_nothrow_move_constructible_v<Error>) {
          execution::set_error(std::move(receiver), Error(std::move(error)));
        });
  }
};

template <class Shape, class F, bool Static>
struct bulk_policy : passthrough_normalization {
  template <class... Args>
    requires requires(F &f, Args &...args) {
      f(Shape{}, args...);
    } && ((!Static && execution_exceptions) ||
          noexcept(std::declval<F &>()(Shape{}, std::declval<Args &>()...)))
  using value_signatures = std::conditional_t<
      noexcept(std::declval<F &>()(Shape{}, std::declval<Args &>()...)),
      default_set_value<Args...>,
      completion_signatures<set_value_t(Args...),
                            set_error_t(std::exception_ptr)>>;

  template <class R, class... Args>
  static constexpr void value(R &receiver, std::tuple<Shape, F> &data,
                              Args &&...args) noexcept {
    auto &[shape, f] = data;
    try_inline_completion(receiver, [&]() noexcept(
                                        noexcept(f(Shape{}, args...))) {
      for (Shape i{}; i < shape; i = static_cast<Shape>(i + 1)) {
        f(Shape(i), args...);
      }

      execution::set_value(std::move(receiver), std::forward<Args>(args)...);
    });
  }
};

template <class Data, class Env> struct select_bulk_policy;
template <class Shape, class F, class Env>
struct select_bulk_policy<std::tuple<Shape, F>, Env> {
  using type = bulk_policy<Shape, F, static_storage_env<Env>>;
};

template <class Tag, class Shape, class F>
struct bound_bulk : sender_adaptor_closure<bound_bulk<Tag, Shape, F>> {
  template <class Fn>
  constexpr bound_bulk(Shape shape,
                       Fn &&fn) noexcept(std::is_nothrow_constructible_v<F, Fn>)
      : shape(shape), function(std::forward<Fn>(fn)) {}

  template <class Self, sender S>
  constexpr auto operator()(this Self &&self, S &&source) noexcept(
      noexcept(Tag{}(std::forward<S>(source), self.shape,
                     std::forward_like<Self>(self.function))))
      -> decltype(Tag{}(std::forward<S>(source), self.shape,
                        std::forward_like<Self>(self.function))) {
    return Tag{}(std::forward<S>(source), self.shape,
                 std::forward_like<Self>(self.function));
  }

  Shape shape;
  [[no_unique_address]] F function;
};

template <class Policy, class Data, class R> struct normalization_receiver {
  using receiver_concept = receiver_t;

  Data *data;
  R *receiver;

  constexpr auto get_env() const noexcept {
    return forwarding_env<env_of_t<R>>{execution::get_env(*receiver)};
  }

  template <class... Args>
    requires receiver_of<R, typename Policy::template value_signatures<Args...>>
  constexpr void set_value(Args &&...args) && noexcept {
    Policy::value(*receiver, *data, std::forward<Args>(args)...);
  }

  template <class E>
    requires std::invocable<set_error_t, R, E>
  constexpr void set_error(E &&error) && noexcept {
    execution::set_error(std::move(*receiver), std::forward<E>(error));
  }

  constexpr void set_stopped() && noexcept
    requires receiver_of<R, typename Policy::stopped_signatures>
  {
    Policy::stopped(*receiver, *data);
  }
};

template <class Policy, class Child, class Data, class R>
struct normalization_operation {
  using operation_state_concept = operation_state_t;
  using ChildReceiver = normalization_receiver<Policy, Data, R>;

  template <class D, class Receiver>
  constexpr normalization_operation(
      Child &&child, D &&data,
      Receiver &&
          receiver) noexcept(std::is_nothrow_constructible_v<Data, D> &&
                             std::is_nothrow_constructible_v<R, Receiver> &&
                             noexcept(execution::connect(
                                 std::forward<Child>(child), ChildReceiver{})))
      : data(std::forward<D>(data)), receiver(std::forward<Receiver>(receiver)),
        child(execution::connect(std::forward<Child>(child),
                                 ChildReceiver{&this->data, &this->receiver})) {
  }

  normalization_operation(normalization_operation &&) = delete;

  constexpr void start() & noexcept { execution::start(child); }

  [[no_unique_address]] Data data;
  [[no_unique_address]] R receiver;
  connect_result_t<Child, ChildReceiver> child;
};

template <class Tag, class S, class Env>
using normalization_policy =
    typename Tag::template policy<sender_part_t<S, 2>, forwarding_env<Env>,
                                  std::remove_cvref_t<sender_part_t<S, 1>>>;

template <class Tag, class S, class R>
using normalization_child_receiver =
    normalization_receiver<normalization_policy<Tag, S, env_of_t<R>>,
                           std::remove_cvref_t<sender_part_t<S, 1>>,
                           std::remove_cvref_t<R>>;

template <class Tag> struct normalization_adaptor {
  using nonthrowing_connection = void;

  template <class S, class Env, class Hook = Tag,
            class Policy = normalization_policy<Hook, S, Env>>
  using signatures_for_env = transform_completion_signatures_of<
      sender_part_t<S, 2>, forwarding_env<Env>, completion_signatures<>,
      Policy::template value_signatures, default_set_error,
      typename Policy::stopped_signatures>;

  template <class S, class R>
    requires receiver_of<R, signatures_for_env<S, env_of_t<R>>> &&
             sender_capture<sender_part_t<S, 1>> &&
             sender_to<sender_part_t<S, 2>,
                       normalization_child_receiver<Tag, S, R>>
  static constexpr auto connect(S &&source, R &&receiver) noexcept(noexcept(
      normalization_operation<
          normalization_policy<Tag, S, env_of_t<R>>, sender_part_t<S, 2>,
          std::remove_cvref_t<sender_part_t<S, 1>>, std::remove_cvref_t<R>>(
          std::forward<S>(source).template get<2>(),
          std::forward<S>(source).template get<1>(),
          std::forward<R>(receiver)))) {
    return normalization_operation<
        normalization_policy<Tag, S, env_of_t<R>>, sender_part_t<S, 2>,
        std::remove_cvref_t<sender_part_t<S, 1>>, std::remove_cvref_t<R>>(
        std::forward_like<S>(source.template get<2>()),
        std::forward_like<S>(source.template get<1>()),
        std::forward<R>(receiver));
  }

private:
  friend Tag;
  template <class> friend struct unary_normalization_adaptor;
  constexpr normalization_adaptor() = default;

protected:
  template <sender S, sender_capture Data>
    requires requires {
      make_inline_adaptor<Tag>(std::declval<S>(), std::declval<Data>());
    } && (execution_exceptions ||
          noexcept(make_inline_adaptor<Tag>(std::declval<S>(),
                                            std::declval<Data>())))
  static constexpr auto adapt(S &&source, Data &&data) noexcept(
      noexcept(make_inline_adaptor<Tag>(std::forward<S>(source),
                                        std::forward<Data>(data)))) {
    return make_inline_adaptor<Tag>(std::forward<S>(source),
                                    std::forward<Data>(data));
  }
};

template <class Tag>
struct unary_normalization_adaptor : normalization_adaptor<Tag>,
                                     sender_adaptor_closure<Tag> {
private:
  friend Tag;
  constexpr unary_normalization_adaptor() = default;

public:
  template <sender S>
  constexpr auto operator()(S &&source) const
      noexcept(noexcept(this->adapt(std::forward<S>(source), empty_env{})))
          -> decltype(this->adapt(std::forward<S>(source), empty_env{})) {
    return this->adapt(std::forward<S>(source), empty_env{});
  }
};

} // namespace detail

struct into_variant_t : detail::unary_normalization_adaptor<into_variant_t> {
  constexpr into_variant_t() = default;

  template <class Child, class Env, class Data>
  using policy = detail::variant_normalization<
      value_types_of_t<Child, Env, detail::owned_tuple>,
      detail::static_storage_env<Env>>;
};

struct stopped_as_optional_t
    : detail::unary_normalization_adaptor<stopped_as_optional_t> {
  constexpr stopped_as_optional_t() = default;

  template <class Child, class Env, class Data>
  using policy = detail::optional_normalization<value_types_of_t<
      Child, Env, detail::optional_value_t, std::type_identity_t>>;
};

struct stopped_as_error_t : detail::normalization_adaptor<stopped_as_error_t> {
  constexpr stopped_as_error_t() = default;

  template <class Child, class Env, class Data>
  using policy = detail::error_normalization<Data>;

  template <sender S, detail::sender_capture E>
    requires(detail::execution_exceptions ||
             std::is_nothrow_move_constructible_v<std::decay_t<E>>)
  constexpr auto operator()(S &&source, E &&error) const
      noexcept(noexcept(adapt(std::forward<S>(source), std::forward<E>(error))))
          -> decltype(adapt(std::forward<S>(source), std::forward<E>(error))) {
    return adapt(std::forward<S>(source), std::forward<E>(error));
  }

  template <detail::sender_capture E>
    requires(detail::execution_exceptions ||
             std::is_nothrow_move_constructible_v<std::decay_t<E>>)
  constexpr auto operator()(E &&error) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<E>, E>) {
    return detail::bound_inline_adaptor<stopped_as_error_t, std::decay_t<E>>{
        std::forward<E>(error)};
  }
};

inline constexpr into_variant_t into_variant{};
inline constexpr stopped_as_optional_t stopped_as_optional{};
inline constexpr stopped_as_error_t stopped_as_error{};

struct bulk_t : detail::normalization_adaptor<bulk_t> {
  constexpr bulk_t() = default;

  template <class Child, class Env, class Data>
  using policy = typename detail::select_bulk_policy<Data, Env>::type;

  template <std::integral Shape, detail::sender_capture F>
    requires(detail::execution_exceptions ||
             std::is_nothrow_move_constructible_v<std::decay_t<F>>)
  constexpr auto operator()(Shape shape, F &&f) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F>) {
    return detail::bound_bulk<bulk_t, Shape, std::decay_t<F>>{
        shape, std::forward<F>(f)};
  }

  template <sender S, std::integral Shape, detail::sender_capture F>
    requires requires {
      adapt(std::declval<S>(),
            std::declval<std::tuple<Shape, std::decay_t<F>>>());
    }
  constexpr auto operator()(S &&source, Shape shape, F &&f) const
      noexcept(noexcept(adapt(
          std::forward<S>(source),
          std::tuple<Shape, std::decay_t<F>>(shape, std::forward<F>(f))))) {
    return adapt(std::forward<S>(source),
                 std::tuple<Shape, std::decay_t<F>>(shape, std::forward<F>(f)));
  }
};

inline constexpr bulk_t bulk{};

} // namespace sched_flow::execution

#pragma once

#include <sched-flow/execution.hpp>

#include <concepts>
#include <cstdint>
#include <exception>
#include <execution>
#include <functional>
#include <limits>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>

namespace sched_flow::ext {

enum class bulk_shape_error : std::uint8_t { negative };

namespace detail {

namespace ex = sched_flow::execution;
namespace core = ex::detail;

enum class bulk_form : std::uint8_t { indexed, chunked, unchunked };

template <class P>
concept bulk_policy =
    std::same_as<P, std::execution::sequenced_policy> ||
    std::same_as<P, std::execution::unsequenced_policy> ||
    std::same_as<P, std::execution::parallel_policy> ||
    std::same_as<P, std::execution::parallel_unsequenced_policy>;

template <class F>
concept bulk_callable =
    core::sender_capture<F> && std::copy_constructible<std::decay_t<F>>;

template <bulk_form Form, class Shape, class F, class... Args>
using bulk_invocation =
    std::conditional_t<Form == bulk_form::chunked,
                       std::is_invocable<F &, Shape, Shape, Args &...>,
                       std::is_invocable<F &, Shape, Args &...>>;

template <bulk_form Form, class Shape, class F, class... Args>
inline constexpr bool nothrow_bulk_invocation =
    Form == bulk_form::chunked
        ? std::is_nothrow_invocable_v<F &, Shape, Shape, Args &...>
        : std::is_nothrow_invocable_v<F &, Shape, Args &...>;

template <bool When, class Signature>
using optional_bulk_signature =
    std::conditional_t<When, ex::completion_signatures<Signature>,
                       ex::completion_signatures<>>;

template <bulk_form Form, class Shape, class F, class Env, class Signature>
struct bulk_signature {
  using type = ex::completion_signatures<Signature>;
};

template <bulk_form Form, class Shape, class F, class Env, class... Args>
struct bulk_signature<Form, Shape, F, Env, ex::set_value_t(Args...)> {};

template <bulk_form Form, class Shape, class F, class Env, class... Args>
  requires bulk_invocation<Form, Shape, F, Args...>::value &&
           ((core::execution_exceptions && !core::static_storage_env<Env>) ||
            nothrow_bulk_invocation<Form, Shape, F, Args...>)
struct bulk_signature<Form, Shape, F, Env, ex::set_value_t(Args...)> {
  using type = typename core::merge_signatures<core::type_list<
      ex::completion_signatures<ex::set_value_t(Args...)>,
      optional_bulk_signature<std::is_signed_v<Shape>,
                              ex::set_error_t(bulk_shape_error)>,
      optional_bulk_signature<!nothrow_bulk_invocation<Form, Shape, F, Args...>,
                              ex::set_error_t(std::exception_ptr)>,
      optional_bulk_signature<!unstoppable_token<stop_token_of_t<Env>>,
                              ex::set_stopped_t()>>>::type;
};

template <bulk_form Form, class Data, class Env, class Signatures>
struct bulk_signatures {};

template <bulk_form Form, class Policy, class Shape, class F, class Env,
          class... Sigs>
  requires(requires {
    typename bulk_signature<Form, Shape, F, Env, Sigs>::type;
  } && ...)
struct bulk_signatures<Form, std::tuple<Policy, Shape, F>, Env,
                       ex::completion_signatures<Sigs...>>
    : core::merge_signatures<core::type_list<
          typename bulk_signature<Form, Shape, F, Env, Sigs>::type...>> {};

template <bulk_form Form, class Data, class R> struct bulk_receiver;

template <bulk_form Form, class Policy, class Shape, class F, class R>
struct bulk_receiver<Form, std::tuple<Policy, Shape, F>, R> {
  using receiver_concept = ex::receiver_t;
  using Env = ex::env_of_t<R>;

  const Shape *shape;
  F *callable;
  R *receiver;

  constexpr auto get_env() const noexcept {
    return core::forwarding_env<Env>{ex::get_env(*receiver)};
  }

  template <class... Args>
    requires requires {
      requires ex::receiver_of<
          R, typename bulk_signature<Form, Shape, F, Env,
                                     ex::set_value_t(Args...)>::type>;
    }
  constexpr void set_value(Args &&...args) && noexcept {
    if constexpr (std::is_signed_v<Shape>) {
      if (*shape < 0) {
        ex::set_error(std::move(*receiver), bulk_shape_error::negative);
        return;
      }
    }

    core::try_inline_completion(
        *receiver,
        [&]() noexcept(nothrow_bulk_invocation<Form, Shape, F, Args...>) {
          if constexpr (!unstoppable_token<stop_token_of_t<Env>>) {
            if (!run_chunks(args...)) {
              ex::set_stopped(std::move(*receiver));
              return;
            }
          } else {
            run_chunks(args...);
          }

          ex::set_value(std::move(*receiver), std::forward<Args>(args)...);
        });
  }

  template <class Error>
    requires std::invocable<ex::set_error_t, R, Error>
  constexpr void set_error(Error &&error) && noexcept {
    ex::set_error(std::move(*receiver), std::forward<Error>(error));
  }

  constexpr void set_stopped() && noexcept
    requires std::invocable<ex::set_stopped_t, R>
  {
    ex::set_stopped(std::move(*receiver));
  }

private:
  constexpr bool stop_requested() const noexcept {
    if constexpr (unstoppable_token<stop_token_of_t<Env>>) {
      return false;
    } else {
      const auto &token = get_stop_token(ex::get_env(*receiver));
      return token.stop_requested();
    }
  }

  static constexpr Shape next_boundary(Shape first, Shape size) noexcept {
    // Called only for first < size, so neither the successor nor the
    // capped addition can exceed the original shape's representable range.
    if constexpr (Form == bulk_form::unchunked) {
      return static_cast<Shape>(first + 1);
    } else if constexpr (std::numeric_limits<Shape>::digits > 8) {
      constexpr auto width = static_cast<Shape>(256);
      if (size - first > width) {
        return static_cast<Shape>(first + width);
      }
    }

    return size;
  }

  template <class... Args>
  constexpr bool run_chunks(Args &...args) noexcept(
      nothrow_bulk_invocation<Form, Shape, F, Args...>) {
    if (stop_requested()) {
      return false;
    }

    const Shape size = *shape;
    if constexpr (Form == bulk_form::chunked) {
      if (size == 0) {
        std::invoke(*callable, Shape{}, Shape{}, args...);
        return !stop_requested();
      }
    }

    for (Shape first{}; first != size;) {
      const Shape last = next_boundary(first, size);
      if constexpr (Form == bulk_form::chunked) {
        std::invoke(*callable, Shape(first), Shape(last), args...);
      } else {
        for (auto index = first; index != last;
             index = static_cast<Shape>(index + 1)) {
          std::invoke(*callable, Shape(index), args...);
        }
      }
      if (stop_requested()) {
        return false;
      }

      first = last;
    }

    return true;
  }
};

template <bulk_form Form, class Child, class Data, class R>
struct bulk_operation {
  using operation_state_concept = ex::operation_state_t;
  using ChildReceiver = bulk_receiver<Form, Data, R>;
  using Predecessor = ex::connect_result_t<Child, ChildReceiver>;

  template <class D, class Receiver>
  constexpr bulk_operation(
      Child &&source, D &&data,
      Receiver
          &&receiver) noexcept(std::is_nothrow_constructible_v<Data, D> &&
                               std::is_nothrow_constructible_v<R, Receiver> &&
                               noexcept(
                                   ex::connect(std::declval<Child>(),
                                               std::declval<ChildReceiver>())))
      : data(std::forward<D>(data)), receiver(std::forward<Receiver>(receiver)),
        child(ex::connect(std::forward<Child>(source),
                          ChildReceiver{&std::get<1>(this->data),
                                        std::addressof(std::get<2>(this->data)),
                                        std::addressof(this->receiver)})) {}
  bulk_operation(bulk_operation &&) = delete;

  constexpr void start() & noexcept { ex::start(child); }

  Data data;
  [[no_unique_address]] R receiver;
  Predecessor child;
};

template <class Tag, class Data>
struct bulk_closure : ex::sender_adaptor_closure<bulk_closure<Tag, Data>> {
  Data data;

  template <class Self, ex::sender S>
  constexpr auto operator()(this Self &&self, S &&source) noexcept(
      noexcept(Tag{}(std::forward<S>(source), std::get<0>(self.data),
                     std::get<1>(self.data),
                     std::forward_like<Self>(std::get<2>(self.data)))))
      -> decltype(Tag{}(std::forward<S>(source), std::get<0>(self.data),
                        std::get<1>(self.data),
                        std::forward_like<Self>(std::get<2>(self.data)))) {
    return Tag{}(std::forward<S>(source), std::get<0>(self.data),
                 std::get<1>(self.data),
                 std::forward_like<Self>(std::get<2>(self.data)));
  }
};

template <class Tag, bulk_form Form> struct bulk_adaptor {
private:
  friend Tag;
  bulk_adaptor() = default;

public:
  using nonthrowing_connection = void;

  template <ex::sender S, bulk_policy P, std::integral Shape, bulk_callable F,
            class Data = std::tuple<P, Shape, std::decay_t<F>>>
    requires requires {
      core::make_inline_adaptor<Tag>(std::declval<S>(), std::declval<Data>());
    } && (core::execution_exceptions ||
          noexcept(core::make_inline_adaptor<Tag>(
              std::declval<S>(), Data{P{}, Shape{}, std::declval<F>()})))
  constexpr auto operator()(S && source, P policy, Shape shape,
                            F && callable) const
      noexcept(noexcept(core::make_inline_adaptor<Tag>(
          std::forward<S>(source),
          Data{policy, shape, std::forward<F>(callable)}))) {
    return core::make_inline_adaptor<Tag>(
        std::forward<S>(source),
        Data{policy, shape, std::forward<F>(callable)});
  }

  template <bulk_policy P, std::integral Shape, bulk_callable F>
  constexpr auto operator()(P policy, Shape shape, F &&callable) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F>) {
    using Data = std::tuple<P, Shape, std::decay_t<F>>;

    return bulk_closure<Tag, Data>{{},
                                   {policy, shape, std::forward<F>(callable)}};
  }

  template <class S, class Env>
  using signatures_for_env = typename bulk_signatures<
      Form, std::remove_cvref_t<core::sender_part_t<S, 1>>, Env,
      ex::completion_signatures_of_t<core::sender_part_t<S, 2>,
                                     core::forwarding_env<Env>>>::type;

  template <class Data, class Child>
  static constexpr auto get_attrs(const Data &, const Child &child) noexcept {
    // Error or stop can now originate on the predecessor's value scheduler.
    return core::transition_attrs<ex::env_of_t<Child>, true>{
        {ex::get_env(child)}};
  }

  template <class S, class R, class Child = core::sender_part_t<S, 2>,
            class Captured = core::sender_part_t<S, 1>,
            class Data = std::remove_cvref_t<Captured>,
            class Receiver = std::remove_cvref_t<R>>
    requires ex::receiver_of<R, signatures_for_env<S, ex::env_of_t<R>>> &&
             core::sender_capture<Captured> &&
             requires {
               typename ex::connect_result_t<
                   Child, bulk_receiver<Form, Data, Receiver>>;
             } &&
             (!core::static_storage_env<ex::env_of_t<R>> ||
              std::is_nothrow_constructible_v<
                  bulk_operation<Form, Child, Data, Receiver>, Child, Captured,
                  R>)
  static constexpr auto connect(S &&source, R &&receiver) noexcept(
      std::is_nothrow_constructible_v<
          bulk_operation<Form, Child, Data, Receiver>, Child, Captured, R>) {
    return bulk_operation<Form, Child, Data, Receiver>{
        std::forward_like<S>(source.template get<2>()),
        std::forward_like<S>(source.template get<1>()),
        std::forward<R>(receiver)};
  }
};

} // namespace detail

struct bulk_t : detail::bulk_adaptor<bulk_t, detail::bulk_form::indexed> {
  bulk_t() = default;
};
struct bulk_chunked_t
    : detail::bulk_adaptor<bulk_chunked_t, detail::bulk_form::chunked> {
  bulk_chunked_t() = default;
};
struct bulk_unchunked_t
    : detail::bulk_adaptor<bulk_unchunked_t, detail::bulk_form::unchunked> {
  bulk_unchunked_t() = default;
};

inline constexpr bulk_t bulk{};
inline constexpr bulk_chunked_t bulk_chunked{};
inline constexpr bulk_unchunked_t bulk_unchunked{};

} // namespace sched_flow::ext

namespace sched_flow::execution::detail {

template <ext::detail::bulk_form Form, class Child, class Data, class R>
struct operation_storage<ext::detail::bulk_operation<Form, Child, Data, R>>
    : operation_storage<typename ext::detail::bulk_operation<Form, Child, Data,
                                                             R>::Predecessor> {
};

} // namespace sched_flow::execution::detail

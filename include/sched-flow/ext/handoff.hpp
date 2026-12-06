#pragma once

#include <sched-flow/execution.hpp>

#include <array>
#include <exception>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow::ext {

namespace handoff_detail {
template <class S, class R> struct control;
}

template <class Packet, class Cause> class delivery_error {
public:
  using source_packet_type = Packet;
  using delivery_cause_type = Cause;

  delivery_error(delivery_error &&) noexcept = default;
  delivery_error &operator=(delivery_error &&) noexcept = default;

  [[nodiscard]] Packet &source_outcome() & noexcept {
    if (!owned_ || !owned_->source) {
      std::terminate();
    }

    return *owned_->source;
  }
  [[nodiscard]] const Packet &source_outcome() const & noexcept {
    if (!owned_ || !owned_->source) {
      std::terminate();
    }

    return *owned_->source;
  }
  const Packet &source_outcome() const && = delete;

  [[nodiscard]] Cause &cause() & noexcept {
    if (!owned_ || !owned_->cause) {
      std::terminate();
    }

    return *owned_->cause;
  }
  [[nodiscard]] const Cause &cause() const & noexcept {
    if (!owned_ || !owned_->cause) {
      std::terminate();
    }

    return *owned_->cause;
  }
  const Cause &cause() const && = delete;

private:
  template <class S, class R> friend struct handoff_detail::control;

  struct storage {
    std::optional<Packet> source;
    std::optional<Cause> cause;
  };

  explicit delivery_error(std::unique_ptr<storage> owned) noexcept
      : owned_(std::move(owned)) {}

  std::unique_ptr<storage> owned_;
};

namespace handoff_detail {

namespace ex = execution;
namespace detail = execution::detail;

template <class T>
struct owning_payload
    : std::bool_constant<!std::is_reference_v<T> && !std::is_pointer_v<T> &&
                         !std::is_array_v<T> &&
                         !std::ranges::borrowed_range<T>> {};

template <class T>
struct owning_payload<std::reference_wrapper<T>> : std::false_type {};

template <class T>
struct owning_payload<std::initializer_list<T>> : std::false_type {};

template <class T>
inline constexpr bool owns_payload = owning_payload<std::remove_cv_t<T>>::value;

template <class... Ts>
struct owning_payload<std::tuple<Ts...>>
    : std::bool_constant<(owns_payload<Ts> && ...)> {};

template <class A, class B>
struct owning_payload<std::pair<A, B>>
    : std::bool_constant<owns_payload<A> && owns_payload<B>> {};

template <class... Ts>
struct owning_payload<std::variant<Ts...>>
    : std::bool_constant<(owns_payload<Ts> && ...)> {};

template <class T>
struct owning_payload<std::optional<T>> : std::bool_constant<owns_payload<T>> {
};

template <class T, std::size_t N>
struct owning_payload<std::array<T, N>> : std::bool_constant<owns_payload<T>> {
};

template <class Env> using source_env = detail::scoped_forwarding_env<Env>;

struct masked_stop {
  constexpr never_stop_token query(get_stop_token_t) const noexcept {
    return {};
  }
};

template <class Env>
using target_env = detail::joined_env<masked_stop, source_env<Env>>;

template <class Sig> struct source_case {};

template <class Channel, class... Args>
  requires(owns_payload<Args> && ...) && requires {
    requires detail::transfer_case<Channel(Args...)>::nothrow;
  }
struct source_case<Channel(Args...)> : detail::transfer_case<Channel(Args...)> {
};

template <class Sig> struct cause_case {};

template <> struct cause_case<ex::set_value_t()> {
  // The slot also represents an exception constructing a typed cause.
  using type = std::exception_ptr;
};

template <> struct cause_case<ex::set_stopped_t()> {
  using type = std::tuple<ex::set_stopped_t>;
};

template <class E>
  requires owns_payload<std::decay_t<E>> &&
           std::constructible_from<std::tuple<ex::set_error_t, std::decay_t<E>>,
                                   ex::set_error_t, E>
struct cause_case<ex::set_error_t(E)> {
  using type = std::tuple<ex::set_error_t, std::decay_t<E>>;
};

template <class Source, class Target> struct plan {};

template <class... Source, class... Target>
  requires((std::same_as<Target, ex::set_value_t()> || ...)) &&
          (requires { typename source_case<Source>::signatures; } && ...) &&
          (requires { typename cause_case<Target>::type; } && ...)
struct plan<ex::completion_signatures<Source...>,
            ex::completion_signatures<Target...>> {
  using error = delivery_error<
      detail::unique_variant<std::monostate,
                             typename source_case<Source>::packet...>,
      detail::unique_variant<typename cause_case<Target>::type...>>;
  using signatures = typename detail::merge_signatures<detail::type_list<
      typename source_case<Source>::signatures...,
      ex::completion_signatures<ex::set_error_t(error)>>>::type;
};

template <class S, class Env>
  requires detail::execution_exceptions && (!detail::static_storage_env<Env>) &&
               detail::routed_sender<detail::sender_part_t<S, 2>,
                                     source_env<Env>> &&
               detail::routed_sender<detail::scheduling_sender_t<S>,
                                     target_env<Env>>
using plan_for =
    plan<ex::completion_signatures_of_t<detail::sender_part_t<S, 2>,
                                        source_env<Env>>,
         ex::completion_signatures_of_t<detail::scheduling_sender_t<S>,
                                        target_env<Env>>>;

template <class S, class R>
struct control : detail::child_control_lifetime<control<S, R>, false> {
  using Env = ex::env_of_t<R>;
  using Source = detail::sender_part_t<S, 2>;
  using Schedule = detail::scheduling_sender_t<S>;
  using Input = detail::input_receiver_t<Source, source_env<Env>>;
  using Target = detail::input_receiver_t<Schedule, target_env<Env>>;
  using Error = typename plan_for<S, Env>::error;

  template <class Receiver>
  control(S &&sender, Receiver &&downstream)
      : retirement(detail::hold_child_retirement(downstream)),
        receiver(std::forward<Receiver>(downstream)),
        packet(std::make_unique<typename Error::storage>()),
        target(
            ex::connect(ex::schedule(sender.template get<1>()),
                        Target{this, &Target::template routes_for<control>})),
        source(ex::connect(
            std::forward<S>(sender).template get<2>(),
            Input{this, &Input::template routes_for<control, true>})) {
    this->register_retirement(ex::get_env(receiver));
  }

  auto input_env() const noexcept -> source_env<Env> {
    return detail::forward_with_held_scopes(receiver, retirement);
  }

  auto child_env() const noexcept -> target_env<Env> {
    return {{}, input_env()};
  }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();

    using Packet = typename detail::transfer_case<Channel(Args && ...)>::packet;

    packet->source.emplace(std::in_place_type<Packet>, Channel{},
                           std::forward<Args>(args)...);
    deliver_source = [](R &receiver,
                        typename Error::source_packet_type &source) noexcept {
      std::apply(
          [&receiver](Channel channel, auto &...payloads) noexcept {
            channel(std::move(receiver), std::move(payloads)...);
          },
          *std::get_if<Packet>(&source));
    };
    ex::start(target);
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    auto owned = std::move(packet);
    if constexpr (std::same_as<Channel, ex::set_value_t>) {
      if (!owned->source) {
        std::terminate();
      }

      deliver_source(receiver, *owned->source);
    } else {
      using Cause = std::tuple<Channel, std::decay_t<Args>...>;
      if constexpr (std::is_nothrow_constructible_v<Cause, Channel, Args...>) {
        owned->cause.emplace(std::in_place_type<Cause>, Channel{},
                             std::forward<Args>(args)...);
      } else {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
          owned->cause.emplace(std::in_place_type<Cause>, Channel{},
                               std::forward<Args>(args)...);
        } catch (...) {
          owned->cause.emplace(std::in_place_type<std::exception_ptr>,
                               std::current_exception());
        }
#endif
      }

      ex::set_error(std::move(receiver), Error(std::move(owned)));
    }
  }

  void start() noexcept { ex::start(source); }

  [[no_unique_address]] detail::child_retirement_t<Env> retirement;
  R receiver;
  std::unique_ptr<typename Error::storage> packet;
  void (*deliver_source)(R &, typename Error::source_packet_type &) noexcept =
      nullptr;
  ex::connect_result_t<Schedule, Target> target;
  ex::connect_result_t<Source, Input> source;
};

template <class Sch> struct value_scheduler_attrs {
  const Sch &scheduler;

  constexpr Sch
  query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept
    requires std::is_nothrow_copy_constructible_v<Sch>
  {
    return scheduler;
  }
};

} // namespace handoff_detail

struct deliver_on_preserving_t {
  template <execution::sender S, execution::scheduler Sch>
    requires requires {
      execution::detail::make_inline_adaptor<deliver_on_preserving_t>(
          std::declval<S>(), std::declval<Sch>());
    }
  constexpr auto operator()(S &&source, Sch &&scheduler) const noexcept(
      noexcept(execution::detail::make_inline_adaptor<deliver_on_preserving_t>(
          std::forward<S>(source), std::forward<Sch>(scheduler)))) {
    return execution::detail::make_inline_adaptor<deliver_on_preserving_t>(
        std::forward<S>(source), std::forward<Sch>(scheduler));
  }

  template <class Sch, class Child>
  static constexpr auto get_attrs(const Sch &scheduler,
                                  const Child &child) noexcept {
    return execution::detail::joined_env{
        handoff_detail::value_scheduler_attrs<Sch>{scheduler},
        execution::detail::transition_attrs<execution::env_of_t<Child>>{
            {execution::get_env(child)}}};
  }

  template <class S, class Env>
  using signatures_for_env =
      typename handoff_detail::plan_for<S, Env>::signatures;

  template <class S, class R>
    requires execution::receiver_of<
                 R, signatures_for_env<S, execution::env_of_t<R>>> &&
             std::constructible_from<std::remove_cvref_t<R>, R>
  static auto connect(S &&sender, R &&receiver) {
    using Control = handoff_detail::control<S, std::remove_cvref_t<R>>;

    return execution::detail::retained_operation<Control>(
        std::forward<S>(sender), std::forward<R>(receiver));
  }
};

inline constexpr deliver_on_preserving_t deliver_on_preserving{};

} // namespace sched_flow::ext

#pragma once

#include <sched-flow/execution.hpp>

#include <atomic>
#include <exception>
#include <functional>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow::ext {

namespace detail {

namespace ex = execution;
namespace core = execution::detail;

struct stop_override {
  constexpr never_stop_token query(get_stop_token_t) const noexcept {
    return {};
  }
};

template <class Sig> struct cleanup_channel : std::true_type {};

template <class... Args>
struct cleanup_channel<ex::set_value_t(Args...)>
    : std::bool_constant<sizeof...(Args) == 0> {};

template <class Sigs> struct cleanup_signatures;

template <class... Sigs>
struct cleanup_signatures<ex::completion_signatures<Sigs...>> {
  static constexpr bool valid = (cleanup_channel<Sigs>::value && ...);
  static constexpr bool release =
      valid && sizeof...(Sigs) != 0 &&
      (!std::same_as<Sigs, ex::set_stopped_t()> && ...);
  using failures =
      typename core::merge_signatures<core::type_list<std::conditional_t<
          std::same_as<Sigs, ex::set_value_t()>, ex::completion_signatures<>,
          ex::completion_signatures<Sigs>>...>>::type;
};

template <class S, class Env>
concept empty_cleanup =
    ex::sender_in<S, Env> &&
    cleanup_signatures<ex::completion_signatures_of_t<S, Env>>::valid;

template <class Sigs> struct owned_outcomes {};

template <class... Sigs>
  requires(requires { typename core::transfer_case<Sigs>::packet; } && ...)
struct owned_outcomes<ex::completion_signatures<Sigs...>> {
  static constexpr bool nothrow = (core::transfer_case<Sigs>::nothrow && ...);
  using signatures = typename core::merge_signatures<
      core::type_list<typename core::transfer_case<Sigs>::signatures...>>::type;
  using storage =
      core::unique_variant<std::monostate,
                           typename core::transfer_case<Sigs>::packet...>;
};

template <class Outcomes, class R> class outcome_slot {
  using Storage = typename Outcomes::storage;

public:
  template <class Channel, class... Args>
  bool capture(Args &&...args) noexcept {
    using Case = core::transfer_case<Channel(Args && ...)>;

    using Packet = typename Case::packet;

    const auto store = [&]() noexcept(Case::nothrow) {
      result_.emplace(std::in_place_type<Packet>, Channel{},
                      std::forward<Args>(args)...);
    };
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    if constexpr (!Case::nothrow) {
      try {
        store();
      } catch (...) {
        capture_failure(std::current_exception());
        return false;
      }
    } else
#endif
    {
      store();
    }

    forward_ = [](Storage &result, R &receiver) noexcept {
      std::apply(
          [&receiver](auto channel, auto &...values) noexcept {
            channel(std::move(receiver), std::move(values)...);
          },
          *std::get_if<Packet>(&result));
    };

    return true;
  }

  void capture_failure(std::exception_ptr error) noexcept {
    error_ = std::move(error);
  }

  template <bool MayFail> void deliver(R &receiver) noexcept {
    if constexpr (MayFail) {
      if (error_) {
        ex::set_error(std::move(receiver), std::move(error_));
        return;
      }
    }
    if (!result_) {
      std::terminate();
    }

    forward_(*result_, receiver);
  }

private:
  std::optional<Storage> result_;
  void (*forward_)(Storage &, R &) noexcept = nullptr;
  std::exception_ptr error_;
};

template <class Child, class Env>
using outcomes_of = owned_outcomes<ex::completion_signatures_of_t<Child, Env>>;

template <class S, std::size_t Index>
using part_t = core::sender_part_t<S, Index>;

template <class Child, class Env>
concept cleanup_input =
    core::routed_sender<Child, Env> &&
    (!core::static_storage_env<Env> || core::nothrow_routed_sender<Child, Env>);

template <class Primary, class Cleanup, class Env>
  requires cleanup_input<Primary, Env> && cleanup_input<Cleanup, Env> &&
           empty_cleanup<Cleanup, Env> &&
           requires { outcomes_of<Primary, Env>::nothrow; } &&
           (!core::static_storage_env<Env> ||
            outcomes_of<Primary, Env>::nothrow)
struct finally_plan {
  using Outcomes = outcomes_of<Primary, Env>;
  using signatures = typename core::merge_signatures<core::type_list<
      typename Outcomes::signatures,
      typename cleanup_signatures<
          ex::completion_signatures_of_t<Cleanup, Env>>::failures>>::type;
};

template <class S, class Env>
using finally_plan_t =
    finally_plan<part_t<S, 2>, part_t<S, 3>, core::scoped_forwarding_env<Env>>;

template <bool Always, class S, class R>
struct finally_control
    : core::child_control_lifetime<finally_control<Always, S, R>,
                                   core::static_storage_env<ex::env_of_t<R>>> {
  using Env = core::scoped_forwarding_env<ex::env_of_t<R>>;
  using Primary = part_t<S, 2>;
  using Cleanup = part_t<S, 3>;
  using PrimaryReceiver = core::input_receiver_t<Primary, Env>;
  using CleanupReceiver = core::input_receiver_t<Cleanup, Env>;
  using PrimaryOperation = ex::connect_result_t<Primary, PrimaryReceiver>;
  using CleanupOperation = ex::connect_result_t<Cleanup, CleanupReceiver>;
  using Outcomes = typename finally_plan_t<S, ex::env_of_t<R>>::Outcomes;
  static constexpr auto nested_storage =
      core::add_storage(core::operation_storage<CleanupOperation>::value,
                        core::operation_storage<PrimaryOperation>::value);

  template <class Receiver>
  finally_control(S &&source, Receiver &&downstream) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      core::nothrow_routed_sender<Primary, Env> &&
      core::nothrow_routed_sender<Cleanup, Env>)
      : scope_retirement(core::hold_child_retirement(downstream)),
        receiver(std::forward<Receiver>(downstream)),
        cleanup(ex::connect(
            std::forward_like<S>(source.template get<3>()),
            CleanupReceiver{
                this, &CleanupReceiver::template routes_for<finally_control>})),
        primary(ex::connect(
            std::forward_like<S>(source.template get<2>()),
            PrimaryReceiver{this, &PrimaryReceiver::template routes_for<
                                      finally_control, true>})) {
    this->register_retirement(ex::get_env(receiver));
  }

  Env input_env() const noexcept {
    return core::forward_with_held_scopes(receiver, scope_retirement);
  }
  Env child_env() const noexcept { return input_env(); }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    [[maybe_unused]] const bool captured =
        outcome.template capture<Channel>(std::forward<Args>(args)...);
    if constexpr (!Always && !Outcomes::nothrow) {
      if (!captured) {
        outcome.template deliver<true>(receiver);
        return;
      }
    }

    ex::start(cleanup);
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, ex::set_value_t>) {
      outcome.template deliver<Always && !Outcomes::nothrow>(receiver);
    } else {
      Channel{}(std::move(receiver), std::forward<Args>(args)...);
    }
  }

  void start() noexcept { ex::start(primary); }

  [[no_unique_address]] core::child_retirement_t<ex::env_of_t<R>>
      scope_retirement;
  R receiver;
  outcome_slot<Outcomes, R> outcome;
  CleanupOperation cleanup;
  PrimaryOperation primary;
};

template <class Control, class S, class R>
auto connect_control(S &&source, R &&receiver) noexcept(
    core::static_storage_env<ex::env_of_t<R>>) {
  if constexpr (core::static_storage_env<ex::env_of_t<R>>) {
    auto &storage = core::get_static_storage(ex::get_env(receiver));

    return core::static_state_operation<Control>(
        storage.template construct<Control>(false, std::forward<S>(source),
                                            std::forward<R>(receiver)));
  } else {
    return core::retained_operation<Control>(std::forward<S>(source),
                                             std::forward<R>(receiver));
  }
}

template <class S, class Env>
using written_env =
    core::written_environment<std::remove_cvref_t<part_t<S, 1>>, Env>;

template <class S, class Env>
using overridden_env = core::child_scope_env<written_env<S, Env>, Env>;

template <class S, class R>
struct write_env_control
    : core::child_control_lifetime<write_env_control<S, R>,
                                   core::static_storage_env<ex::env_of_t<R>>> {
  using Env = overridden_env<S, ex::env_of_t<R>>;
  using Local = std::remove_cvref_t<part_t<S, 1>>;
  using Child = part_t<S, 2>;
  using Output = core::input_receiver_t<Child, Env>;
  using Operation = ex::connect_result_t<Child, Output>;
  static constexpr auto nested_storage =
      core::operation_storage<Operation>::value;

  template <class Receiver>
  write_env_control(S &&source, Receiver &&downstream) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      std::is_nothrow_constructible_v<Local, part_t<S, 1>> &&
      core::nothrow_routed_sender<Child, Env>)
      : scope_retirement(core::hold_child_retirement(downstream)),
        receiver(std::forward<Receiver>(downstream)),
        local(std::forward_like<S>(source.template get<1>())),
        child(ex::connect(
            std::forward_like<S>(source.template get<2>()),
            Output{this, &Output::template routes_for<write_env_control>})) {
    this->register_retirement(ex::get_env(receiver));
  }

  Env child_env() const noexcept {
    return core::with_held_scopes(
        scope_retirement, [&]() noexcept -> written_env<S, ex::env_of_t<R>> {
          return {local, ex::get_env(receiver)};
        });
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    Channel{}(std::move(receiver), std::forward<Args>(args)...);
  }

  void start() noexcept { ex::start(child); }

  [[no_unique_address]] core::child_retirement_t<ex::env_of_t<R>>
      scope_retirement;
  R receiver;
  Local local;
  Operation child;
};

template <class Tag, bool Always> struct finally_adaptor {
private:
  friend Tag;
  finally_adaptor() = default;

public:
  using nonthrowing_connection = void;

  template <ex::sender S, ex::sender Cleanup>
    requires core::sender_capture<S> && core::sender_capture<Cleanup> &&
             (!ex::sender_in<Cleanup> || empty_cleanup<Cleanup, ex::empty_env>)
  constexpr auto operator()(S &&source, Cleanup &&cleanup) const
      noexcept(noexcept(core::make_sender(Tag{}, ex::empty_env{},
                                          std::forward<S>(source),
                                          std::forward<Cleanup>(cleanup)))) {
    return core::make_sender(Tag{}, ex::empty_env{}, std::forward<S>(source),
                             std::forward<Cleanup>(cleanup));
  }

  template <class S, class Env>
    requires(core::execution_exceptions || core::static_storage_env<Env>)
  using signatures_for_env = typename finally_plan_t<S, Env>::signatures;

  template <class S, class R>
    requires ex::receiver_of<R, signatures_for_env<S, ex::env_of_t<R>>> &&
             (!core::static_storage_env<ex::env_of_t<R>> ||
              std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
  static auto
  connect(S &&source,
          R &&receiver) noexcept(core::static_storage_env<ex::env_of_t<R>>) {
    using Control = finally_control<Always, S, std::remove_cvref_t<R>>;

    return connect_control<Control>(std::forward<S>(source),
                                    std::forward<R>(receiver));
  }
};

struct retirement_property {
  core::child_retirement &retirement;
  core::child_retirement &query(core::child_retirement_query) const noexcept {
    return retirement;
  }
};

template <class Env>
using resource_use_env = core::joined_env<retirement_property, Env>;

template <class Env>
using resource_release_env = core::joined_env<stop_override, Env>;

template <class T>
  requires std::same_as<std::remove_reference_t<T>, std::decay_t<T>> &&
               (!std::is_lvalue_reference_v<T>) &&
               std::is_nothrow_move_constructible_v<std::decay_t<T>>
using transferable_handle = std::decay_t<T>;

template <class... Ts>
  requires(sizeof...(Ts) == 1)
using single_handle = std::tuple_element_t<0, std::tuple<Ts...>>;

template <class S, class Env>
using resource_handle = typename core::rebind<
    single_handle, typename ex::value_types_of_t<S, Env, transferable_handle,
                                                 core::type_list>>::type;

template <class...> using discard_success = ex::completion_signatures<>;

template <class Factory, class Handle>
using resource_sender = std::invoke_result_t<Factory &, Handle &>;

template <class Factory, class Handle, class Env>
concept resource_factory =
    core::routed_sender<resource_sender<Factory, Handle>, Env>;

template <class Factory, class Handle, class Env>
  requires resource_factory<Factory, Handle, Env>
struct resource_child {
  using Sender = resource_sender<Factory, Handle>;
  using Receiver = core::input_receiver_t<Sender, Env>;
  using Operation = ex::connect_result_t<Sender, Receiver>;
  static constexpr bool nothrow = noexcept(ex::connect(
      std::invoke(std::declval<Factory &>(), std::declval<Handle &>()),
      std::declval<Receiver>()));

  resource_child(Factory &factory, Handle &handle,
                 Receiver receiver) noexcept(nothrow)
      : operation(
            ex::connect(std::invoke(factory, handle), std::move(receiver))) {}

  Operation operation;
};

template <class Acquire, class Use, class Release, class Env,
          class Handle = resource_handle<Acquire, Env>>
  requires cleanup_input<Acquire, Env> &&
           resource_factory<Use, Handle, resource_use_env<Env>> &&
           resource_factory<Release, Handle, resource_release_env<Env>> &&
           resource_child<Release, Handle,
                          resource_release_env<Env>>::nothrow &&
           cleanup_signatures<ex::completion_signatures_of_t<
               resource_sender<Release, Handle>,
               resource_release_env<Env>>>::release &&
           requires {
             outcomes_of<resource_sender<Use, Handle>,
                         resource_use_env<Env>>::nothrow;
           } &&
           (!core::static_storage_env<Env> ||
            (resource_child<Use, Handle, resource_use_env<Env>>::nothrow &&
             outcomes_of<resource_sender<Use, Handle>,
                         resource_use_env<Env>>::nothrow))
struct resource_plan {
  using Resource = Handle;
  using UseChild = resource_child<Use, Handle, resource_use_env<Env>>;
  using ReleaseChild =
      resource_child<Release, Handle, resource_release_env<Env>>;
  using Outcomes =
      outcomes_of<typename UseChild::Sender, resource_use_env<Env>>;
  static constexpr bool nothrow = UseChild::nothrow && Outcomes::nothrow;
  using signatures = core::with_capture_error<
      typename core::merge_signatures<core::type_list<
          ex::transform_completion_signatures_of<
              Acquire, Env, ex::completion_signatures<>, discard_success>,
          typename Outcomes::signatures,
          typename cleanup_signatures<ex::completion_signatures_of_t<
              typename ReleaseChild::Sender,
              resource_release_env<Env>>>::failures>>::type,
      nothrow>;
};

template <class S, class Env>
using resource_plan_t =
    resource_plan<part_t<S, 2>,
                  typename std::remove_cvref_t<part_t<S, 1>>::first_type,
                  typename std::remove_cvref_t<part_t<S, 1>>::second_type,
                  core::scoped_forwarding_env<Env>>;

template <class S, class R>
struct resource_control
    : core::child_control_lifetime<resource_control<S, R>,
                                   core::static_storage_env<ex::env_of_t<R>>> {
  using Env = core::scoped_forwarding_env<ex::env_of_t<R>>;
  using Plan = resource_plan_t<S, ex::env_of_t<R>>;
  using Acquire = part_t<S, 2>;
  using AcquireReceiver = core::input_receiver_t<Acquire, Env>;
  using AcquireOperation = ex::connect_result_t<Acquire, AcquireReceiver>;
  using UseChild = typename Plan::UseChild;
  using ReleaseChild = typename Plan::ReleaseChild;
  using UseReceiver = typename UseChild::Receiver;
  using ReleaseReceiver = typename ReleaseChild::Receiver;
  using Factories = std::remove_cvref_t<part_t<S, 1>>;
  static constexpr auto nested_storage = core::add_storage(
      core::operation_storage<AcquireOperation>::value,
      core::add_storage(
          core::operation_storage<typename UseChild::Operation>::value,
          core::operation_storage<typename ReleaseChild::Operation>::value));

  struct use_port {
    resource_control &state;

    auto child_env() const noexcept -> resource_use_env<Env> {
      return {{state.retirement}, state.input_env()};
    }

    template <class Channel, class... Args>
    void finish(Args &&...args) noexcept {
      state.template use_finished<Channel>(std::forward<Args>(args)...);
    }
  };

  template <class Receiver>
  resource_control(S &&source, Receiver &&downstream) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      std::is_nothrow_constructible_v<Factories, part_t<S, 1>> &&
      core::nothrow_routed_sender<Acquire, Env>)
      : scope_retirement(core::hold_child_retirement(downstream)),
        receiver(std::forward<Receiver>(downstream)),
        factories(std::forward_like<S>(source.template get<1>())),
        acquire(ex::connect(
            std::forward_like<S>(source.template get<2>()),
            AcquireReceiver{this, &AcquireReceiver::template routes_for<
                                      resource_control, true>})) {
    this->register_retirement(ex::get_env(receiver));
  }

  Env input_env() const noexcept {
    return core::forward_with_held_scopes(receiver, scope_retirement);
  }

  auto child_env() const noexcept -> resource_release_env<Env> {
    return {{}, input_env()};
  }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, ex::set_value_t>) {
      auto &resource = handle.emplace(std::forward<Args>(args)...);
      release_work.emplace(
          factories.second, resource,
          ReleaseReceiver{
              this, &ReleaseReceiver::template routes_for<resource_control>});
      const auto connect_use = [&]() noexcept(UseChild::nothrow) {
        return &use.emplace(
            factories.first, resource,
            UseReceiver{&port, &UseReceiver::template routes_for<use_port>});
      };
      UseChild *connected = nullptr;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
      if constexpr (!UseChild::nothrow) {
        try {
          connected = connect_use();
        } catch (...) {
          outcome.capture_failure(std::current_exception());
          retirement.release();

          return;
        }
      } else
#endif
      {
        connected = connect_use();
      }

      ex::start(connected->operation);
      retire_use();
    } else {
      Channel{}(std::move(receiver), std::forward<Args>(args)...);
    }
  }

  template <class Channel, class... Args>
  void use_finished(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    outcome.template capture<Channel>(std::forward<Args>(args)...);
    retire_use();
  }

  void retire_use() noexcept {
    // Both the start call and terminal result capture must be through.
    // The second arrival owns destruction and publishes completion to release.
    if (use_arrived.exchange(true, std::memory_order_acq_rel)) {
      use.reset();
      retirement.release();
    }
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, ex::set_value_t>) {
      outcome.template deliver<!Plan::nothrow>(receiver);
    } else {
      Channel{}(std::move(receiver), std::forward<Args>(args)...);
    }
  }

  void start() noexcept { ex::start(acquire); }

  [[no_unique_address]] core::child_retirement_t<ex::env_of_t<R>>
      scope_retirement;
  R receiver;
  Factories factories;
  std::optional<typename Plan::Resource> handle;
  outcome_slot<typename Plan::Outcomes, R> outcome;
  core::child_retirement retirement{
      this, [](void *state) noexcept {
        auto &self = *static_cast<resource_control *>(state);
        [[maybe_unused]] auto active = self.pin();
        ex::start(self.release_work->operation);
      }};
  use_port port{*this};
  std::atomic<bool> use_arrived{false};
  std::optional<ReleaseChild> release_work;
  std::optional<UseChild> use;
  AcquireOperation acquire;
};

} // namespace detail

struct write_env_t {
  using nonthrowing_connection = void;

  template <execution::sender S, detail::core::sender_capture Env>
    requires detail::core::sender_capture<S>
  constexpr auto operator()(S &&source, Env &&env) const
      noexcept(noexcept(detail::core::make_sender(*this, std::forward<Env>(env),
                                                  std::forward<S>(source)))) {
    return detail::core::make_sender(*this, std::forward<Env>(env),
                                     std::forward<S>(source));
  }

  template <class S, class Env>
    requires(detail::core::execution_exceptions ||
             detail::core::static_storage_env<Env>) &&
                detail::cleanup_input<detail::part_t<S, 2>,
                                      detail::overridden_env<S, Env>>
  using signatures_for_env =
      execution::completion_signatures_of_t<detail::part_t<S, 2>,
                                            detail::overridden_env<S, Env>>;

  template <class S, class R>
    requires execution::receiver_of<
                 R, signatures_for_env<S, execution::env_of_t<R>>> &&
             detail::core::sender_capture<detail::part_t<S, 1>> &&
             (!detail::core::static_storage_env<execution::env_of_t<R>> ||
              (std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
               std::is_nothrow_constructible_v<
                   std::remove_cvref_t<detail::part_t<S, 1>>,
                   detail::part_t<S, 1>>))
  static auto connect(S &&source, R &&receiver) noexcept(
      detail::core::static_storage_env<execution::env_of_t<R>>) {
    using Control = detail::write_env_control<S, std::remove_cvref_t<R>>;

    return detail::connect_control<Control>(std::forward<S>(source),
                                            std::forward<R>(receiver));
  }
};

inline constexpr write_env_t write_env{};

struct unstoppable_t {
  template <execution::sender S>
  constexpr auto operator()(S &&source) const noexcept(
      noexcept(write_env(std::forward<S>(source), detail::stop_override{})))
      -> decltype(write_env(std::forward<S>(source), detail::stop_override{})) {
    return write_env(std::forward<S>(source), detail::stop_override{});
  }
};

inline constexpr unstoppable_t unstoppable{};

struct finally_t : detail::finally_adaptor<finally_t, false> {
  finally_t() = default;
};
struct finally_always_t : detail::finally_adaptor<finally_always_t, true> {
  finally_always_t() = default;
};

inline constexpr finally_t finally{};
inline constexpr finally_always_t finally_always{};

struct with_resource_t {
  using nonthrowing_connection = void;

  template <execution::sender Acquire, detail::core::sender_capture Use,
            detail::core::sender_capture Release>
    requires detail::core::sender_capture<Acquire>
  constexpr auto operator()(Acquire &&acquire, Use &&use,
                            Release &&release) const
      noexcept(noexcept(detail::core::make_sender(
          *this,
          std::pair<std::decay_t<Use>, std::decay_t<Release>>{
              std::forward<Use>(use), std::forward<Release>(release)},
          std::forward<Acquire>(acquire)))) {
    return detail::core::make_sender(
        *this,
        std::pair<std::decay_t<Use>, std::decay_t<Release>>{
            std::forward<Use>(use), std::forward<Release>(release)},
        std::forward<Acquire>(acquire));
  }

  template <class S, class Env>
    requires(detail::core::execution_exceptions ||
             detail::core::static_storage_env<Env>)
  using signatures_for_env =
      typename detail::resource_plan_t<S, Env>::signatures;

  template <class S, class R>
    requires execution::receiver_of<
                 R, signatures_for_env<S, execution::env_of_t<R>>> &&
             std::constructible_from<std::remove_cvref_t<detail::part_t<S, 1>>,
                                     detail::part_t<S, 1>> &&
             (!detail::core::static_storage_env<execution::env_of_t<R>> ||
              (std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
               std::is_nothrow_constructible_v<
                   std::remove_cvref_t<detail::part_t<S, 1>>,
                   detail::part_t<S, 1>>))
  static auto connect(S &&source, R &&receiver) noexcept(
      detail::core::static_storage_env<execution::env_of_t<R>>) {
    using Control = detail::resource_control<S, std::remove_cvref_t<R>>;

    return detail::connect_control<Control>(std::forward<S>(source),
                                            std::forward<R>(receiver));
  }
};

inline constexpr with_resource_t with_resource{};

} // namespace sched_flow::ext

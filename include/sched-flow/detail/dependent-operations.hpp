#pragma once

#include <sched-flow/detail/inline-senders.hpp>
#include <sched-flow/detail/static-operation-storage.hpp>

#include <memory>
#include <optional>
#include <variant>

namespace sched_flow::execution {

namespace detail {

template <class Sch> struct scheduler_environment {
  Sch scheduler;

  constexpr Sch query(get_scheduler_t) const noexcept { return scheduler; }

  constexpr decltype(auto) query(get_domain_t) const noexcept
    requires requires { get_domain(scheduler); }
  {
    return get_domain(scheduler);
  }
};

template <class Domain> struct domain_environment {
  Domain domain;

  constexpr const Domain &query(get_domain_t) const noexcept { return domain; }
};

template <class Channel, class Child>
concept let_has_scheduler = requires(const Child &child) {
  get_completion_scheduler<Channel>(execution::get_env(child));
};

template <class Child>
concept let_has_domain =
    requires(const Child &child) { get_domain(execution::get_env(child)); };

template <class Channel, class Child>
  requires let_has_scheduler<Channel, Child>
constexpr auto let_environment(const Child &child) noexcept {
  return scheduler_environment{
      get_completion_scheduler<Channel>(execution::get_env(child))};
}

template <class Channel, class Child>
  requires(!let_has_scheduler<Channel, Child> && let_has_domain<Child>)
constexpr auto let_environment(const Child &child) noexcept(
    noexcept(domain_environment{get_domain(execution::get_env(child))})) {
  return domain_environment{get_domain(execution::get_env(child))};
}

template <class Channel, class Child>
  requires(!let_has_scheduler<Channel, Child> && !let_has_domain<Child>)
constexpr auto let_environment(const Child &) noexcept {
  return empty_env{};
}

// The facade can be destroyed by a terminal receiver. The independent
// control remains owned across start and across each terminal callback.
template <class State> class retained_operation {
public:
  using operation_state_concept = operation_state_t;

  template <class... Args>
    requires std::constructible_from<State, Args...>
  explicit retained_operation(Args &&...args)
      : state_(std::make_shared<State>(std::forward<Args>(args)...)) {}
  retained_operation(retained_operation &&) = delete;

  void start() & noexcept {
    auto active = state_;
    active->start();
  }

private:
  std::shared_ptr<State> state_;
};

template <class... Ts>
using unique_variant =
    typename rebind<std::variant,
                    typename unique_types<type_list<>, Ts...>::type>::type;

// Normalize to the actual arguments crossing the completion CPO. A declared
// object and an explicitly declared rvalue reference have the same route.
template <class Signature> struct forwarded_completion;

template <class Channel, class... Args>
struct forwarded_completion<Channel(Args...)> {
  using type = Channel(Args &&...);
};

template <class Signature> struct completion_route;

template <class Channel, class... Args>
struct completion_route<Channel(Args...)> {
  void (*deliver)(void *, Args...) noexcept;

  template <class State, bool Input>
  static void dispatch(void *pointer, Args... args) noexcept {
    auto &state = *static_cast<State *>(pointer);
    if constexpr (Input) {
      state.template complete<Channel>(std::forward<Args>(args)...);
    } else {
      state.template finish<Channel>(std::forward<Args>(args)...);
    }
  }
};

// The exact child receiver type is a function of its environment and
// completions, so signature discovery can test the actual connect expression.
template <class Env, class Signatures> struct child_output_receiver;

template <class Env, class... Sigs>
struct child_output_receiver<Env, completion_signatures<Sigs...>> {
  using receiver_concept = receiver_t;

  struct routes : completion_route<Sigs>... {
    Env (*environment)(const void *) noexcept;
  };

  void *state;
  const routes *table;

  template <class State, bool Input = false>
  static constexpr routes routes_for{
      {&completion_route<Sigs>::template dispatch<State, Input>}...,
      [](const void *pointer) noexcept -> Env {
        const auto &state = *static_cast<const State *>(pointer);
        if constexpr (Input) {
          return state.input_env();
        } else {
          return state.child_env();
        }
      }};

  Env get_env() const noexcept { return table->environment(state); }

  template <class Channel, class... Args>
    requires(std::same_as<Channel(Args &&...), Sigs> || ...)
  void complete(Args &&...args) noexcept {
    static_cast<const completion_route<Channel(Args && ...)> &>(*table).deliver(
        state, std::forward<Args>(args)...);
  }

  template <class... Args>
    requires(std::same_as<set_value_t(Args &&...), Sigs> || ...)
  void set_value(Args &&...args) && noexcept {
    complete<set_value_t>(std::forward<Args>(args)...);
  }

  template <class Error>
    requires(std::same_as<set_error_t(Error &&), Sigs> || ...)
  void set_error(Error &&error) && noexcept {
    complete<set_error_t>(std::forward<Error>(error));
  }

  void set_stopped() && noexcept
    requires(std::same_as<set_stopped_t(), Sigs> || ...)
  {
    complete<set_stopped_t>();
  }
};

template <class Env, class Signatures> struct child_output;

template <class Env, class... Sigs>
struct child_output<Env, completion_signatures<Sigs...>> {
  using type = child_output_receiver<
      Env, unique_signatures<typename forwarded_completion<Sigs>::type...>>;
};

template <class Child, class Env>
using input_receiver_t =
    typename child_output<Env, completion_signatures_of_t<Child, Env>>::type;

template <class Child, class Env>
concept routed_sender = requires {
  typename connect_result_t<Child, input_receiver_t<Child, Env>>;
};

template <class Child, class Env>
concept nothrow_routed_sender = requires {
  {
    execution::connect(std::declval<Child>(),
                       std::declval<input_receiver_t<Child, Env>>())
  } noexcept;
};

template <class F, class... Args>
using let_sender_t = std::invoke_result_t<F, std::decay_t<Args> &...>;

template <class F, class Env, class... Args>
using let_receiver_t = input_receiver_t<let_sender_t<F, Args...>, Env>;

using exception_completion =
    completion_signatures<set_error_t(std::exception_ptr)>;

template <class Signatures, bool NoThrow>
using with_capture_error = typename merge_signatures<
    type_list<Signatures, std::conditional_t<NoThrow, completion_signatures<>,
                                             exception_completion>>>::type;

template <class F, class Env, class... Args> struct let_branch {
  using Arguments = std::tuple<std::decay_t<Args>...>;
  using Receiver = let_receiver_t<F, Env, Args...>;
  using Operation = connect_result_t<let_sender_t<F, Args...>, Receiver>;
  static constexpr bool nothrow =
      std::is_nothrow_constructible_v<Arguments, Args...> &&
      noexcept(execution::connect(
          std::invoke(std::declval<F>(),
                      std::declval<std::decay_t<Args> &>()...),
          std::declval<Receiver>()));

  let_branch(F &callable, Receiver receiver, Args... args) noexcept(nothrow)
      : arguments(std::forward<Args>(args)...),
        operation(execution::connect(std::apply(std::move(callable), arguments),
                                     std::move(receiver))) {}

  Arguments arguments;
  Operation operation;
};

template <class Selected, class F, class Env, class Sig> struct let_case;

template <class Selected, class F, class Env, class Channel, class... Args>
struct let_case<Selected, F, Env, Channel(Args...)> {
  using signatures = completion_signatures<Channel(Args...)>;
  using branches = type_list<>;
};

template <class Selected, class F, class Env, class... Args>
struct let_case<Selected, F, Env, Selected(Args...)> {};

template <class Selected, class F, class Env, class... Args>
  requires std::constructible_from<std::tuple<std::decay_t<Args>...>,
                                   Args...> &&
           routed_sender<let_sender_t<F, Args...>, Env> &&
           (!static_storage_env<Env> || let_branch<F, Env, Args &&...>::nothrow)
struct let_case<Selected, F, Env, Selected(Args...)> {
  using Branch = let_branch<F, Env, Args &&...>;
  using signatures = with_capture_error<
      completion_signatures_of_t<let_sender_t<F, Args...>, Env>,
      Branch::nothrow>;
  using branches = type_list<Branch>;
};

template <class... Branches>
using let_storage = unique_variant<std::monostate, Branches...>;

template <class Selected, class F, class Env, class Sigs> struct let_plan {};

template <class Selected, class F, class Env, class... Sigs>
  requires(requires {
    typename let_case<Selected, F, Env, Sigs>::signatures;
  } && ...)
struct let_plan<Selected, F, Env, completion_signatures<Sigs...>> {
  using signatures = typename merge_signatures<type_list<
      typename let_case<Selected, F, Env, Sigs>::signatures...>>::type;
  using storage = typename rebind<
      let_storage, concatenate_t<typename let_case<Selected, F, Env,
                                                   Sigs>::branches...>>::type;
};

template <class Selected, class Child>
using let_local_t = decltype(let_environment<Selected>(
    std::declval<const std::remove_reference_t<Child> &>()));

template <class Selected, class Child, class F, class Env>
  requires routed_sender<Child, scoped_forwarding_env<Env>> &&
               (!static_storage_env<Env> ||
                nothrow_routed_sender<Child, scoped_forwarding_env<Env>>)
using let_plan_t =
    let_plan<Selected, F,
             joined_env<const let_local_t<Selected, Child> &,
                        scoped_forwarding_env<Env>>,
             completion_signatures_of_t<Child, scoped_forwarding_env<Env>>>;

template <class... Branches>
constexpr static_storage_requirements
let_branch_storage(const std::variant<Branches...> *) noexcept {
  static_storage_requirements result{0, 1};
  (
      [&] {
        if constexpr (!std::same_as<Branches, std::monostate>) {
          result = either_storage(
              result, operation_storage<typename Branches::Operation>::value);
        }
      }(),
      ...);
  return result;
}

template <class Selected, class Child, class F, class R>
struct let_control : child_control_lifetime<let_control<Selected, Child, F, R>,
                                            static_storage_env<env_of_t<R>>> {
  using InputEnv = scoped_forwarding_env<env_of_t<R>>;
  using Input = input_receiver_t<Child, InputEnv>;
  using Local = let_local_t<Selected, Child>;
  using ChildEnv = joined_env<const Local &, InputEnv>;
  using Predecessor = connect_result_t<Child, Input>;
  using Branches =
      typename let_plan_t<Selected, Child, F, env_of_t<R>>::storage;
  static constexpr auto nested_storage =
      add_storage(operation_storage<Predecessor>::value,
                  let_branch_storage(static_cast<const Branches *>(nullptr)));

  template <class Data, class Receiver>
  let_control(Child &&source, Data &&function, Receiver &&downstream) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      std::is_nothrow_constructible_v<F, Data> &&
      noexcept(let_environment<Selected>(source)) &&
      nothrow_routed_sender<Child, InputEnv>)
      : retirement(hold_child_retirement(downstream)),
        receiver(std::forward<Receiver>(downstream)),
        callable(std::forward<Data>(function)),
        local(let_environment<Selected>(source)),
        predecessor(execution::connect(
            std::forward<Child>(source),
            Input{this, &Input::template routes_for<let_control, true>})) {
    this->register_retirement(execution::get_env(receiver));
  }

  auto input_env() const noexcept -> InputEnv {
    return forward_with_held_scopes(receiver, retirement);
  }

  auto child_env() const noexcept -> ChildEnv { return {local, input_env()}; }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    Channel{}(std::move(receiver), std::forward<Args>(args)...);
  }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    if constexpr (std::same_as<Channel, Selected>) {
      [[maybe_unused]] auto active = this->pin();

      using Branch = let_branch<F, ChildEnv, Args &&...>;

      using Output = typename Branch::Receiver;

      try_inline_completion(receiver, [&]() noexcept(Branch::nothrow) {
        auto &branches = child.emplace(
            std::in_place_type<Branch>, callable,
            Output{this, &Output::template routes_for<let_control>},
            std::forward<Args>(args)...);
        execution::start(std::get_if<Branch>(&branches)->operation);
      });
    } else {
      finish<Channel>(std::forward<Args>(args)...);
    }
  }

  void start() noexcept { execution::start(predecessor); }

  [[no_unique_address]] child_retirement_t<env_of_t<R>> retirement;
  R receiver;
  F callable;
  Local local;
  Predecessor predecessor;
  std::optional<Branches> child;
};

template <class Tag, class Selected> struct let_adaptor {
private:
  friend Tag;
  let_adaptor() = default;

public:
  using nonthrowing_connection = void;

  template <sender S, sender_capture F>
    requires(!std::same_as<Selected, set_stopped_t> ||
             std::invocable<std::decay_t<F>>) &&
            requires {
              make_inline_adaptor<Tag>(std::declval<S>(), std::declval<F>());
            } &&
            (execution_exceptions ||
             noexcept(make_inline_adaptor<Tag>(std::declval<S>(),
                                               std::declval<F>())))
  constexpr auto operator()(S &&source, F &&callable) const
      noexcept(noexcept(make_inline_adaptor<Tag>(std::forward<S>(source),
                                                 std::forward<F>(callable)))) {
    return make_inline_adaptor<Tag>(std::forward<S>(source),
                                    std::forward<F>(callable));
  }

  template <sender_capture F>
    requires(!std::same_as<Selected, set_stopped_t> ||
             std::invocable<std::decay_t<F>>)
  constexpr auto operator()(F &&callable) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<F>, F>) {
    return bound_inline_adaptor<Tag, std::decay_t<F>>{
        std::forward<F>(callable)};
  }

  template <class S, class Env>
    requires(execution_exceptions || static_storage_env<Env>)
  using signatures_for_env =
      typename let_plan_t<Selected, sender_part_t<S, 2>,
                          std::remove_cvref_t<sender_part_t<S, 1>>,
                          Env>::signatures;

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, Tag> &&
             (noexcept(let_environment<Selected>(
                 std::declval<S>().template get<2>())))
  static constexpr auto transform_env(S &&source, Env &&env) noexcept {
    return joined_env<let_local_t<Selected, sender_part_t<S, 2>>,
                      forwarding_env<Env>>{
        let_environment<Selected>(source.template get<2>()),
        {std::forward<Env>(env)}};
  }

  template <class S, class R>
    requires receiver_of<R, signatures_for_env<S, env_of_t<R>>> &&
             sender_capture<sender_part_t<S, 1>> &&
             (!static_storage_env<env_of_t<R>> ||
              (std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
               std::is_nothrow_constructible_v<
                   std::remove_cvref_t<sender_part_t<S, 1>>,
                   sender_part_t<S, 1>> &&
               noexcept(let_environment<Selected>(
                   std::declval<S>().template get<2>()))))
  static auto connect(S &&source,
                      R &&receiver) noexcept(static_storage_env<env_of_t<R>>) {
    using Control = let_control<Selected, sender_part_t<S, 2>,
                                std::remove_cvref_t<sender_part_t<S, 1>>,
                                std::remove_cvref_t<R>>;
    if constexpr (static_storage_env<env_of_t<R>>) {
      auto &storage = get_static_storage(execution::get_env(receiver));

      return static_state_operation<Control>(
          storage.template construct<Control>(
              false, std::forward_like<S>(source.template get<2>()),
              std::forward_like<S>(source.template get<1>()),
              std::forward<R>(receiver)));
    } else {
      return retained_operation<Control>(
          std::forward_like<S>(source.template get<2>()),
          std::forward_like<S>(source.template get<1>()),
          std::forward<R>(receiver));
    }
  }
};

} // namespace detail

struct let_value_t : detail::let_adaptor<let_value_t, set_value_t> {
  let_value_t() = default;
};
struct let_error_t : detail::let_adaptor<let_error_t, set_error_t> {
  let_error_t() = default;
};
struct let_stopped_t : detail::let_adaptor<let_stopped_t, set_stopped_t> {
  let_stopped_t() = default;
};

inline constexpr let_value_t let_value{};
inline constexpr let_error_t let_error{};
inline constexpr let_stopped_t let_stopped{};

} // namespace sched_flow::execution

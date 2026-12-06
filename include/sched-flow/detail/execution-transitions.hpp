#pragma once

#include <sched-flow/detail/dependent-operations.hpp>

namespace sched_flow::execution {

struct on_t;

namespace detail {

template <class Sch>
  requires requires(const Sch &scheduler) { get_domain(scheduler); }
constexpr auto scheduler_domain(const Sch &scheduler) noexcept(noexcept(
    std::decay_t<decltype(get_domain(scheduler))>(get_domain(scheduler)))) {
  return get_domain(scheduler);
}

template <class Sch>
  requires(!requires(const Sch &scheduler) { get_domain(scheduler); })
constexpr default_domain scheduler_domain(const Sch &) noexcept {
  return {};
}

template <class Tag, class Sch, class S>
using scheduler_adaptor_t = std::decay_t<decltype(transform_sender(
    std::declval<decltype(scheduler_domain(std::declval<Sch &>()))>(),
    make_sender(Tag{}, std::declval<Sch>(), std::declval<S>())))>;

template <class Tag, class Sch, class S,
          class Result = scheduler_adaptor_t<Tag, Sch, S>>
constexpr Result make_scheduler_adaptor(Sch &&scheduler, S &&source) noexcept(
    noexcept(scheduler_domain(scheduler)) &&
    noexcept(Result(
        transform_sender(std::declval<decltype(scheduler_domain(scheduler))>(),
                         make_sender(Tag{}, std::forward<Sch>(scheduler),
                                     std::forward<S>(source)))))) {
  auto domain = scheduler_domain(scheduler);

  return Result(transform_sender(
      std::move(domain), make_sender(Tag{}, std::forward<Sch>(scheduler),
                                     std::forward<S>(source))));
}

template <class Tag> struct scheduler_adaptor {
private:
  friend Tag;
  scheduler_adaptor() = default;

public:
  using nonthrowing_connection = void;

  template <scheduler Sch, sender S>
    requires requires {
      make_scheduler_adaptor<Tag>(std::declval<Sch>(), std::declval<S>());
    } && (execution_exceptions ||
          noexcept(make_scheduler_adaptor<Tag>(std::declval<Sch>(),
                                               std::declval<S>())))
  constexpr auto operator()(Sch &&scheduler, S &&source) const
      noexcept(noexcept(make_scheduler_adaptor<Tag>(
          std::forward<Sch>(scheduler), std::forward<S>(source)))) {
    return make_scheduler_adaptor<Tag>(std::forward<Sch>(scheduler),
                                       std::forward<S>(source));
  }
};

template <class S>
using scheduling_part_t = sender_part_t<std::remove_reference_t<S> &, 1>;

template <class S>
using scheduling_sender_t = schedule_result_t<scheduling_part_t<S>>;

template <class Sch, class Env>
  requires(execution_exceptions ||
           std::is_nothrow_copy_constructible_v<std::decay_t<Sch>>)
constexpr auto with_scheduler_environment(Sch &&scheduler, Env &&env) noexcept {
  return joined_env<scheduler_environment<std::decay_t<Sch>>,
                    forwarding_env<Env>>{{scheduler}, {std::forward<Env>(env)}};
}

template <class Child> struct start_child {
  Child child;

  Child operator()() && noexcept(std::is_nothrow_move_constructible_v<Child>) {
    return std::move(child);
  }
};

template <class T> inline constexpr bool completion_scheduler_query = false;

template <completion_tag Tag>
inline constexpr bool
    completion_scheduler_query<get_completion_scheduler_t<Tag>> = true;

template <class Env, bool ForwardValue = false>
struct transition_attrs : forwarding_env<Env> {
  template <class Query, class... Args>
    requires(!completion_scheduler_query<Query> ||
             (ForwardValue &&
              std::same_as<Query, get_completion_scheduler_t<set_value_t>>)) &&
            requires(const forwarding_env<Env> &env, const Query &key,
                     Args &&...args) {
              env.query(key, std::forward<Args>(args)...);
            }
  constexpr decltype(auto) query(const Query &key, Args &&...args) const
      noexcept(noexcept(std::declval<const forwarding_env<Env> &>().query(
          key, std::forward<Args>(args)...))) {
    return forwarding_env<Env>::query(key, std::forward<Args>(args)...);
  }
};

template <class Sch>
concept stopped_on_scheduler = requires(const schedule_result_t<Sch> &work) {
  get_completion_scheduler<set_stopped_t>(execution::get_env(work));
};

template <class Sch> struct transfer_scheduler_attrs {
  const Sch &scheduler;

  constexpr Sch query(get_completion_scheduler_t<set_value_t>) const noexcept {
    return scheduler;
  }

  // A scheduler may reject admission with stopped before reaching its
  // resource. In that case the transfer cannot promise stopped placement.
  constexpr Sch query(get_completion_scheduler_t<set_stopped_t>) const noexcept
    requires stopped_on_scheduler<Sch &> && stopped_on_scheduler<const Sch &>
  {
    return scheduler;
  }

  constexpr decltype(auto) query(get_domain_t) const noexcept
    requires requires { get_domain(scheduler); }
  {
    return get_domain(scheduler);
  }
};

struct transfer_attrs {
  template <class Sch, class Child>
  static constexpr auto get_attrs(const Sch &scheduler,
                                  const Child &child) noexcept {
    return joined_env{
        transfer_scheduler_attrs<Sch>{scheduler},
        transition_attrs<env_of_t<Child>>{{execution::get_env(child)}}};
  }
};

template <class Sig> struct transfer_case {};

template <class Channel, class... Args>
  requires std::constructible_from<std::tuple<Channel, std::decay_t<Args>...>,
                                   Channel, Args...>
struct transfer_case<Channel(Args...)> {
  using packet = std::tuple<Channel, std::decay_t<Args>...>;
  static constexpr bool nothrow =
      std::is_nothrow_constructible_v<packet, Channel, Args...>;
  using signatures =
      with_capture_error<completion_signatures<Channel(std::decay_t<Args>...)>,
                         nothrow>;
};

template <class Sig> struct schedule_failure {
  using signatures = completion_signatures<Sig>;
};

template <> struct schedule_failure<set_value_t()> {
  using signatures = completion_signatures<>;
};

template <class... Args> struct schedule_failure<set_value_t(Args...)> {};

template <bool Static, class Input, class Target> struct transfer_plan {};

template <bool Static, class... Input, class... Target>
  requires((std::same_as<Target, set_value_t()> || ...)) &&
          (requires { typename transfer_case<Input>::signatures; } && ...) &&
          (!Static || (transfer_case<Input>::nothrow && ...)) &&
          (requires { typename schedule_failure<Target>::signatures; } && ...)
struct transfer_plan<Static, completion_signatures<Input...>,
                     completion_signatures<Target...>> {
  using signatures = typename merge_signatures<
      type_list<typename transfer_case<Input>::signatures...,
                typename schedule_failure<Target>::signatures...>>::type;
  using storage =
      unique_variant<std::monostate, typename transfer_case<Input>::packet...>;
};

template <class S, class Env>
  requires routed_sender<sender_part_t<S, 2>, scoped_forwarding_env<Env>> &&
               routed_sender<scheduling_sender_t<S>,
                             scoped_forwarding_env<Env>> &&
               (!static_storage_env<Env> ||
                (nothrow_routed_sender<sender_part_t<S, 2>,
                                       scoped_forwarding_env<Env>> &&
                 nothrow_routed_sender<scheduling_sender_t<S>,
                                       scoped_forwarding_env<Env>> &&
                 noexcept(schedule(std::declval<scheduling_part_t<S>>()))))
using transfer_plan_t = transfer_plan<
    static_storage_env<Env>,
    completion_signatures_of_t<sender_part_t<S, 2>, scoped_forwarding_env<Env>>,
    completion_signatures_of_t<scheduling_sender_t<S>,
                               scoped_forwarding_env<Env>>>;

template <class S, class R>
struct transfer_control
    : child_control_lifetime<transfer_control<S, R>,
                             static_storage_env<env_of_t<R>>> {
  using Env = scoped_forwarding_env<env_of_t<R>>;
  using Source = sender_part_t<S, 2>;
  using Schedule = scheduling_sender_t<S>;
  using Input = input_receiver_t<Source, Env>;
  using Target = input_receiver_t<Schedule, Env>;
  using TargetOp = connect_result_t<Schedule, Target>;
  using Predecessor = connect_result_t<Source, Input>;
  static constexpr auto nested_storage =
      add_storage(operation_storage<TargetOp>::value,
                  operation_storage<Predecessor>::value);

  template <class Receiver>
  transfer_control(S &&source, Receiver &&downstream) noexcept(
      std::is_nothrow_constructible_v<R, Receiver> &&
      nothrow_routed_sender<Source, Env> &&
      nothrow_routed_sender<Schedule, Env> &&
      noexcept(schedule(source.template get<1>())))
      : retirement(hold_child_retirement(downstream)),
        receiver(std::forward<Receiver>(downstream)),
        target(execution::connect(
            schedule(source.template get<1>()),
            Target{this, &Target::template routes_for<transfer_control>})),
        predecessor(execution::connect(
            std::forward<S>(source).template get<2>(),
            Input{this, &Input::template routes_for<transfer_control, true>})) {
    this->register_retirement(execution::get_env(receiver));
  }

  auto input_env() const noexcept -> Env {
    return forward_with_held_scopes(receiver, retirement);
  }
  auto child_env() const noexcept -> Env { return input_env(); }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();

    using Packet = typename transfer_case<Channel(Args && ...)>::packet;

    try_inline_completion(
        receiver,
        [&]() noexcept(
            std::is_nothrow_constructible_v<Packet, Channel, Args...>) {
          result.emplace(std::in_place_type<Packet>, Channel{},
                         std::forward<Args>(args)...);
          deliver_result = [](transfer_control &state) noexcept {
            std::apply(
                [&state](auto channel, auto &&...values) noexcept {
                  channel(std::move(state.receiver), std::move(values)...);
                },
                std::move(*std::get_if<Packet>(&*state.result)));
          };
          execution::start(target);
        });
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();
    if constexpr (std::same_as<Channel, set_value_t>) {
      deliver_result(*this);
    } else {
      Channel{}(std::move(receiver), std::forward<Args>(args)...);
    }
  }

  void start() noexcept { execution::start(predecessor); }

  [[no_unique_address]] child_retirement_t<env_of_t<R>> retirement;
  R receiver;
  std::optional<typename transfer_plan_t<S, env_of_t<R>>::storage> result;
  void (*deliver_result)(transfer_control &) noexcept = nullptr;
  TargetOp target;
  Predecessor predecessor;
};

} // namespace detail

struct starts_on_t : detail::scheduler_adaptor<starts_on_t> {
  starts_on_t() = default;

  template <class Sch, class Child>
  static constexpr auto get_attrs(const Sch &, const Child &child) noexcept {
    return detail::transition_attrs<env_of_t<Child>, true>{
        {execution::get_env(child)}};
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, starts_on_t>
  static constexpr auto transform_env(S &&source, Env &&env) noexcept
      -> decltype(detail::with_scheduler_environment(source.template get<1>(),
                                                     std::forward<Env>(env))) {
    return detail::with_scheduler_environment(source.template get<1>(),
                                              std::forward<Env>(env));
  }

  template <class S, class Env,
            class Child = std::decay_t<detail::sender_part_t<S, 2>>>
    requires std::same_as<tag_of_t<S>, starts_on_t>
  static constexpr auto
  transform_sender(S &&source, const Env &) noexcept(noexcept(let_value(
      schedule(source.template get<1>()),
      detail::start_child<Child>{std::forward<S>(source).template get<2>()})))
      -> decltype(let_value(schedule(source.template get<1>()),
                            detail::start_child<Child>{
                                std::forward<S>(source).template get<2>()})) {
    return let_value(
        schedule(source.template get<1>()),
        detail::start_child<Child>{std::forward<S>(source).template get<2>()});
  }
};

inline constexpr starts_on_t starts_on{};

struct schedule_from_t : detail::scheduler_adaptor<schedule_from_t>,
                         detail::transfer_attrs {
  schedule_from_t() = default;

  template <class S, class Env>
    requires(detail::execution_exceptions || detail::static_storage_env<Env>)
  using signatures_for_env =
      typename detail::transfer_plan_t<S, Env>::signatures;

  template <class S, class R>
    requires receiver_of<R, signatures_for_env<S, env_of_t<R>>> &&
             (!detail::static_storage_env<env_of_t<R>> ||
              std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
  static auto
  connect(S &&source,
          R &&receiver) noexcept(detail::static_storage_env<env_of_t<R>>) {
    using Control = detail::transfer_control<S, std::remove_cvref_t<R>>;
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

inline constexpr schedule_from_t schedule_from{};

struct continues_on_t : detail::transfer_attrs {
  using nonthrowing_connection = void;

  template <sender S, scheduler Sch>
    requires requires {
      detail::make_inline_adaptor<continues_on_t>(std::declval<S>(),
                                                  std::declval<Sch>());
    } && (detail::execution_exceptions ||
          noexcept(detail::make_inline_adaptor<continues_on_t>(
              std::declval<S>(), std::declval<Sch>())))
  constexpr auto operator()(S &&source, Sch &&scheduler) const
      noexcept(noexcept(detail::make_inline_adaptor<continues_on_t>(
          std::forward<S>(source), std::forward<Sch>(scheduler)))) {
    return detail::make_inline_adaptor<continues_on_t>(
        std::forward<S>(source), std::forward<Sch>(scheduler));
  }

  template <scheduler Sch>
    requires detail::sender_capture<Sch>
  constexpr auto operator()(Sch &&scheduler) const
      noexcept(std::is_nothrow_constructible_v<std::decay_t<Sch>, Sch>) {
    return detail::bound_inline_adaptor<continues_on_t, std::decay_t<Sch>>{
        std::forward<Sch>(scheduler)};
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, continues_on_t>
  static constexpr auto transform_sender(S &&source, const Env &) noexcept(
      noexcept(schedule_from(std::forward<S>(source).template get<1>(),
                             std::forward<S>(source).template get<2>())))
      -> decltype(schedule_from(std::forward<S>(source).template get<1>(),
                                std::forward<S>(source).template get<2>())) {
    return schedule_from(std::forward_like<S>(source.template get<1>()),
                         std::forward_like<S>(source.template get<2>()));
  }
};

inline constexpr continues_on_t continues_on{};

namespace detail {

template <class Local, class Env>
using written_environment = joined_env<const Local &, Env>;

template <class Local, class R> struct write_receiver {
  using receiver_concept = receiver_t;

  Local local;
  R receiver;

  auto get_env() const noexcept -> written_environment<Local, env_of_t<R>> {
    return {local, execution::get_env(receiver)};
  }

  template <class... Args>
    requires std::invocable<set_value_t, R, Args...>
  void set_value(Args &&...args) && noexcept {
    execution::set_value(std::move(receiver), std::forward<Args>(args)...);
  }

  template <class Error>
    requires std::invocable<set_error_t, R, Error>
  void set_error(Error &&error) && noexcept {
    execution::set_error(std::move(receiver), std::forward<Error>(error));
  }

  void set_stopped() && noexcept
    requires std::invocable<set_stopped_t, R>
  {
    execution::set_stopped(std::move(receiver));
  }
};

struct write_env_t {
  using nonthrowing_connection = void;

  template <class S, class Env>
  using signatures_for_env = completion_signatures_of_t<
      sender_part_t<S, 2>,
      written_environment<std::remove_cvref_t<sender_part_t<S, 1>>, Env>>;

  template <
      class S, class R,
      class ChildR = write_receiver<std::remove_cvref_t<sender_part_t<S, 1>>,
                                    std::remove_cvref_t<R>>>
  static auto connect(S &&source, R &&receiver) noexcept(noexcept(
      execution::connect(std::forward<S>(source).template get<2>(),
                         ChildR{std::forward<S>(source).template get<1>(),
                                std::forward<R>(receiver)})))
      -> decltype(execution::connect(
          std::forward<S>(source).template get<2>(),
          ChildR{std::forward<S>(source).template get<1>(),
                 std::forward<R>(receiver)})) {
    return execution::connect(
        std::forward_like<S>(source.template get<2>()),
        ChildR{std::forward_like<S>(source.template get<1>()),
               std::forward<R>(receiver)});
  }
};

template <class S, class Sch>
constexpr auto write_scheduler(S &&source, const Sch &scheduler) noexcept(
    noexcept(make_sender(write_env_t{}, scheduler_environment<Sch>{scheduler},
                         std::forward<S>(source))))
    -> decltype(make_sender(write_env_t{},
                            scheduler_environment<Sch>{scheduler},
                            std::forward<S>(source))) {
  return make_sender(write_env_t{}, scheduler_environment<Sch>{scheduler},
                     std::forward<S>(source));
}

template <class Child, class Env>
concept has_origin = requires(const Child &child) {
  get_completion_scheduler<set_value_t>(execution::get_env(child));
} || requires(const Env &env) { get_scheduler(env); };

template <class Child, class Env>
  requires has_origin<Child, Env>
constexpr auto origin_scheduler(const Child &child, const Env &env) noexcept {
  if constexpr (requires {
                  get_completion_scheduler<set_value_t>(
                      execution::get_env(child));
                }) {
    return get_completion_scheduler<set_value_t>(execution::get_env(child));
  } else {
    return get_scheduler(env);
  }
}

template <class Child, class Sch, class Closure, class Origin>
constexpr auto scoped_closure_transition(
    Child &&child, const Sch &target, Closure &&closure,
    const Origin &
        origin) noexcept(noexcept(write_scheduler(continues_on(std::
                                                                   forward<
                                                                       Closure>(
                                                                       closure)(continues_on(
                                                                       write_scheduler(
                                                                           std::forward<
                                                                               Child>(
                                                                               child),
                                                                           origin),
                                                                       target)),
                                                               origin),
                                                  target)))
    -> decltype(write_scheduler(
        continues_on(std::forward<Closure>(closure)(continues_on(
                         write_scheduler(std::forward<Child>(child), origin),
                         target)),
                     origin),
        target)) {
  return write_scheduler(
      continues_on(
          std::forward<Closure>(closure)(continues_on(
              write_scheduler(std::forward<Child>(child), origin), target)),
          origin),
      target);
}

struct missing_origin_scheduler {
  using sender_concept = sender_t;
};

template <class Sch, class Closure>
struct bound_on : sender_adaptor_closure<bound_on<Sch, Closure>> {
  Sch scheduler;
  Closure closure;

  template <class Self, sender S, class Tag = on_t>
  constexpr auto operator()(this Self &&self, S &&source) noexcept(noexcept(
      Tag{}(std::forward<S>(source), std::forward_like<Self>(self.scheduler),
            std::forward_like<Self>(self.closure))))
      -> decltype(Tag{}(std::forward<S>(source),
                        std::forward_like<Self>(self.scheduler),
                        std::forward_like<Self>(self.closure))) {
    return Tag{}(std::forward<S>(source),
                 std::forward_like<Self>(self.scheduler),
                 std::forward_like<Self>(self.closure));
  }
};

} // namespace detail

struct on_t : detail::scheduler_adaptor<on_t> {
  on_t() = default;

  using detail::scheduler_adaptor<on_t>::operator();

  template <class Data, class Child>
  static constexpr auto get_attrs(const Data &, const Child &child) noexcept {
    return detail::transition_attrs<env_of_t<Child>>{
        {execution::get_env(child)}};
  }

  template <scheduler Sch, detail::adaptor_closure Closure>
    requires detail::sender_capture<Sch> && detail::sender_capture<Closure>
  constexpr auto operator()(Sch &&scheduler, Closure &&closure) const noexcept(
      std::is_nothrow_constructible_v<std::decay_t<Sch>, Sch> &&
      std::is_nothrow_constructible_v<std::decay_t<Closure>, Closure>) {
    return detail::bound_on<std::decay_t<Sch>, std::decay_t<Closure>>{
        {}, std::forward<Sch>(scheduler), std::forward<Closure>(closure)};
  }

  template <sender S, scheduler Sch, detail::adaptor_closure Closure>
    requires detail::sender_capture<Sch> && detail::sender_capture<Closure> &&
             requires(S &&source, Sch &&scheduler, Closure &&closure) {
               detail::make_inline_adaptor<on_t>(
                   std::forward<S>(source),
                   std::pair<std::decay_t<Sch>, std::decay_t<Closure>>{
                       std::forward<Sch>(scheduler),
                       std::forward<Closure>(closure)});
             } &&
             (detail::execution_exceptions ||
              noexcept(detail::make_inline_adaptor<on_t>(
                  std::declval<S>(),
                  std::pair<std::decay_t<Sch>, std::decay_t<Closure>>{
                      std::declval<Sch>(), std::declval<Closure>()})))
  constexpr auto operator()(S && source, Sch && scheduler,
                            Closure && closure) const
      noexcept(noexcept(detail::make_inline_adaptor<on_t>(
          std::forward<S>(source),
          std::pair<std::decay_t<Sch>, std::decay_t<Closure>>{
              std::forward<Sch>(scheduler), std::forward<Closure>(closure)}))) {
    return detail::make_inline_adaptor<on_t>(
        std::forward<S>(source),
        std::pair<std::decay_t<Sch>, std::decay_t<Closure>>{
            std::forward<Sch>(scheduler), std::forward<Closure>(closure)});
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, on_t> &&
             scheduler<detail::sender_part_t<S, 1>>
  static constexpr auto transform_env(S &&source, Env &&env) noexcept
      -> decltype(detail::with_scheduler_environment(source.template get<1>(),
                                                     std::forward<Env>(env))) {
    return detail::with_scheduler_environment(source.template get<1>(),
                                              std::forward<Env>(env));
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, on_t> &&
             (!scheduler<detail::sender_part_t<S, 1>>)
  static constexpr Env &&transform_env(S &&, Env &&env) noexcept {
    return std::forward<Env>(env);
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, on_t> &&
             scheduler<detail::sender_part_t<S, 1>>
  static constexpr auto
  transform_sender(S &&source, const Env &env) noexcept(noexcept(
      continues_on(starts_on(std::forward<S>(source).template get<1>(),
                             std::forward<S>(source).template get<2>()),
                   get_scheduler(env))))
      -> decltype(continues_on(
          starts_on(std::forward<S>(source).template get<1>(),
                    std::forward<S>(source).template get<2>()),
          get_scheduler(env))) {
    return continues_on(
        starts_on(std::forward_like<S>(source.template get<1>()),
                  std::forward_like<S>(source.template get<2>())),
        get_scheduler(env));
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, on_t> &&
             (!scheduler<detail::sender_part_t<S, 1>>)
  static constexpr auto transform_sender(S &&source, const Env &env) noexcept(
      noexcept(detail::scoped_closure_transition(
          std::forward<S>(source).template get<2>(),
          source.template get<1>().first,
          std::forward<S>(source).template get<1>().second,
          detail::origin_scheduler(source.template get<2>(), env))))
      -> decltype(detail::scoped_closure_transition(
          std::forward<S>(source).template get<2>(),
          source.template get<1>().first,
          std::forward<S>(source).template get<1>().second,
          detail::origin_scheduler(source.template get<2>(), env))) {
    auto origin = detail::origin_scheduler(source.template get<2>(), env);

    return detail::scoped_closure_transition(
        std::forward_like<S>(source.template get<2>()),
        source.template get<1>().first,
        std::forward_like<S>(source.template get<1>().second), origin);
  }

  template <class S, class Env>
    requires std::same_as<tag_of_t<S>, on_t> &&
             ((scheduler<detail::sender_part_t<S, 1>> &&
               !requires(const Env &env) { get_scheduler(env); }) ||
              (!scheduler<detail::sender_part_t<S, 1>> &&
               !detail::has_origin<detail::sender_part_t<S, 2>, Env>))
  static constexpr detail::missing_origin_scheduler
  transform_sender(S &&, const Env &) noexcept {
    return {};
  }
};

inline constexpr on_t on{};

} // namespace sched_flow::execution

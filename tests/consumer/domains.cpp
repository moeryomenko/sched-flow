#include <sched-flow/execution.hpp>

#include <exception>
#include <memory>
#include <tuple>
#include <type_traits>
#include <variant>

namespace ex = sched_flow::execution;

struct source_tag {};
struct intermediate_tag {};
struct typed_error {};
struct unavailable {};

struct local_env;

struct domain {
  template <int Stage> struct node;

  auto transform_sender(node<0>, const local_env &) const noexcept -> node<1>;
  auto transform_sender(node<1>, const local_env &) const noexcept -> node<2>;
};

struct local_env {
  int *transforms;
  auto query(ex::get_domain_t) const noexcept -> domain {
    std::terminate(); // Selection uses the type only.
  }
};

struct target {
  using receiver_concept = ex::receiver_t;

  int *output;
  local_env env;
  auto get_env() const noexcept -> const local_env & { return env; }
  void set_value(int input) && noexcept { *output = input; }
};

struct state {
  using operation_state_concept = ex::operation_state_t;

  explicit state(target receiver, int value) noexcept
      : receiver(receiver), value(value) {}
  state(state &&) = delete;

  void start() & noexcept {
    ex::set_value(static_cast<target &&>(receiver), value);
  }

  target receiver;
  int value;
};

template <int Stage> struct domain::node {
  using sender_concept = ex::sender_t;
  int value;
};

template <> struct domain::node<2> {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_stopped_t()>;

  int value;
  auto get_completion_signatures(const local_env &) && noexcept
      -> ex::completion_signatures<ex::set_value_t(int)> {
    std::terminate();
  }
  auto connect(target receiver) && noexcept -> state {
    return state(receiver, value);
  }
};

auto domain::transform_sender(node<0> sender,
                              const local_env &env) const noexcept -> node<1> {
  ++*env.transforms;
  return {sender.value + 1};
}

auto domain::transform_sender(node<1> sender,
                              const local_env &env) const noexcept -> node<2> {
  ++*env.transforms;
  return {sender.value + 1};
}

struct tagged_leaf {
  using sender_concept = ex::sender_t;
  source_tag tag;
  int data;
};

template <> struct ex::sender_decomposition<tagged_leaf> {
  static constexpr std::size_t size = 2;

  template <std::size_t I> static constexpr decltype(auto) get(auto &&sender) {
    if constexpr (I == 0) {
      return (std::forward<decltype(sender)>(sender).tag);
    } else {
      return (std::forward<decltype(sender)>(sender).data);
    }
  }
};

struct tagged_tuple : std::tuple<intermediate_tag, int> {
  using sender_concept = ex::sender_t;
  using tuple::tuple;
};

template <>
struct std::tuple_size<tagged_tuple>
    : tuple_size<tuple<intermediate_tag, int>> {};
template <std::size_t I>
struct std::tuple_element<I, tagged_tuple>
    : tuple_element<I, tuple<intermediate_tag, int>> {};

struct apply_tag {
  constexpr int apply_sender(tagged_leaf sender, int extra) const noexcept {
    return sender.data + extra;
  }
};

struct override_domain {
  constexpr int apply_sender(apply_tag, tagged_leaf sender, int extra) const {
    return sender.data - extra;
  }

  constexpr int transform_env(tagged_leaf sender,
                              ex::empty_env) const noexcept {
    return sender.data;
  }
};

struct terminal_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t(int)>;

  int value;

  auto connect(target receiver) && noexcept -> state {
    return state(receiver, value);
  }
};

struct reference_source;

struct reference_domain {
  struct leaf {
    using sender_concept = ex::sender_t;

    explicit leaf(int value) noexcept : value(value) {}
    leaf(const leaf &);
    leaf(leaf &&) noexcept;

    auto get_completion_signatures(const local_env &) & noexcept
        -> ex::completion_signatures<ex::set_value_t(int)> {
      return {};
    }

    auto connect(target receiver) & noexcept -> state {
      return state(receiver, value);
    }

    int value;
  };

  auto transform_sender(reference_source, const local_env &) const noexcept
      -> leaf;

  static auto transform_sender(leaf &&sender, const local_env &) noexcept
      -> leaf & {
    return static_cast<leaf &>(sender);
  }
};

struct reference_source {
  using sender_concept = ex::sender_t;

  struct attributes {
    auto query(ex::get_domain_t) const noexcept -> reference_domain {
      std::terminate();
    }
  };

  auto get_env() const noexcept -> attributes { return {}; }
};

auto reference_domain::transform_sender(reference_source,
                                        const local_env &) const noexcept
    -> leaf {
  return leaf(8);
}

struct prvalue_source;

struct prvalue_leaf {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_stopped_t()>;

  int *moves;
  int *steps;

  prvalue_leaf(int *moves, int *steps) noexcept : moves(moves), steps(steps) {}
  prvalue_leaf(prvalue_leaf &&other) noexcept(false)
      : moves(other.moves), steps(other.steps) {
    ++*moves;
  }

  auto get_completion_signatures(this prvalue_leaf, const local_env &) noexcept
      -> ex::completion_signatures<ex::set_value_t(int)> {
    std::terminate();
  }

  auto connect(this prvalue_leaf, target receiver) noexcept -> state {
    return state(receiver, 9);
  }
};

struct prvalue_domain {
  auto transform_sender(prvalue_source, const local_env &) const noexcept
      -> prvalue_leaf;

  auto transform_sender(prvalue_leaf &&previous,
                        const local_env &) const noexcept -> prvalue_leaf {
    ++*previous.steps;
    return {previous.moves, previous.steps};
  }
};

struct prvalue_source {
  using sender_concept = ex::sender_t;
  int *moves;
  int *steps;

  struct attributes {
    auto query(ex::get_domain_t) const noexcept -> prvalue_domain {
      std::terminate();
    }
  };
  auto get_env() const noexcept -> attributes { return {}; }
};

auto prvalue_domain::transform_sender(prvalue_source source,
                                      const local_env &) const noexcept
    -> prvalue_leaf {
  ++*source.steps;
  return {source.moves, source.steps};
}

static_assert(ex::sender_to<prvalue_source, target>);
static_assert(noexcept(ex::connect(prvalue_source{}, std::declval<target>())));

struct select_domain {};

template <int Value> struct selected_domain {
  template <class S, class... Env>
    requires std::derived_from<std::remove_cvref_t<S>, select_domain>
  constexpr terminal_sender transform_sender(S &&,
                                             const Env &...) const noexcept {
    return {Value};
  }
};

template <class Sch> struct schedule_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = ex::completion_signatures<ex::set_value_t()>;

  struct attributes {
    constexpr Sch
    query(ex::get_completion_scheduler_t<ex::set_value_t>) const noexcept {
      return {};
    }
  };

  constexpr attributes get_env() const noexcept { return {}; }
};

template <int Value> struct sch {
  using scheduler_concept = ex::scheduler_t;

  constexpr schedule_sender<sch> schedule() const noexcept { return {}; }
  constexpr selected_domain<Value> query(ex::get_domain_t) const noexcept {
    return {};
  }
  constexpr auto query(ex::get_forward_progress_guarantee_t) const noexcept
    requires(Value == 1)
  {
    return ex::forward_progress_guarantee::parallel;
  }
  bool operator==(const sch &) const = default;
};

struct scheduler_env {
  constexpr sch<1> query(ex::get_scheduler_t) const noexcept { return {}; }
  constexpr sch<0> query(ex::get_delegation_scheduler_t) const noexcept {
    return {};
  }
};

template <bool OwnDomain, bool Conflicting>
struct multi_channel : select_domain {
  using sender_concept = ex::sender_t;

  struct attributes {
    constexpr selected_domain<4> query(ex::get_domain_t) const noexcept
      requires(OwnDomain)
    {
      return {};
    }
    constexpr sch<2>
    query(ex::get_completion_scheduler_t<ex::set_error_t>) const noexcept {
      return {};
    }
    constexpr sch<Conflicting ? 3 : 2>
    query(ex::get_completion_scheduler_t<ex::set_stopped_t>) const noexcept {
      return {};
    }
  };

  constexpr attributes get_env() const noexcept { return {}; }
};

struct receiver_domain_env : scheduler_env {
  using scheduler_env::query;

  constexpr selected_domain<5> query(ex::get_domain_t) const noexcept {
    return {};
  }
};

struct bare_sender : select_domain {
  using sender_concept = ex::sender_t;
};

struct preferred_domain_sender : bare_sender {
  struct attributes {
    constexpr selected_domain<4> query(ex::get_domain_t) const noexcept {
      return {};
    }

    unavailable query(ex::get_completion_scheduler_t<ex::set_error_t>) const;
  };

  constexpr attributes get_env() const noexcept { return {}; }
};

struct destination_expression : multi_channel<true, false> {
  sch<6> destination;
};

template <> struct ex::sender_decomposition<destination_expression> {
  static constexpr std::size_t size = 2;

  template <std::size_t I>
  static constexpr decltype(auto) get(auto &&sender) noexcept {
    if constexpr (I == 0) {
      // Only the type of the future R10 adaptor tag is needed for selection.
      return static_cast<const ex::continues_on_t &>(*tag);
    } else {
      return (std::forward<decltype(sender)>(sender).destination);
    }
  }

  static const ex::continues_on_t *tag;
};

struct tag_hook {
  template <class Expr>
    requires std::same_as<ex::tag_of_t<Expr>, tag_hook>
  static constexpr terminal_sender transform_sender(Expr &&expr) noexcept {
    return ex::decompose_sender(
        std::forward<Expr>(expr),
        [](tag_hook, int data) { return terminal_sender{data}; });
  }

  template <class Expr>
    requires std::same_as<ex::tag_of_t<Expr>, tag_hook>
  static constexpr auto transform_env(Expr &&expr, ex::empty_env) noexcept {
    return ex::decompose_sender(std::forward<Expr>(expr),
                                [](tag_hook, int data) { return data; });
  }
};

struct cycle_left : bare_sender {};
struct cycle_right : bare_sender {};

struct cyclic_domain {
  cycle_right transform_sender(cycle_left) const noexcept;
  cycle_left transform_sender(cycle_right) const noexcept;
};

struct invalid_domain {
  unavailable transform_sender(cycle_left) const noexcept;
};

template <class Domain, class Sender>
concept can_transform = requires(Domain domain, Sender sender) {
  ex::transform_sender(domain, sender);
};

struct no_apply {};

struct forwarding_key : sched_flow::forwarding_query_t {
  explicit constexpr forwarding_key(int value) noexcept : value(value) {}
  int value;
};

struct customized_key {
  explicit constexpr customized_key(int value) noexcept : value(value) {}

  constexpr bool query(sched_flow::forwarding_query_t) const noexcept {
    return true;
  }

  int value;
};

struct opted_out_key : forwarding_key {
  using forwarding_key::forwarding_key;

  static constexpr bool query(sched_flow::forwarding_query_t) noexcept {
    return false;
  }
};

template <class Tag>
concept can_apply = requires(Tag tag) {
  ex::apply_sender(ex::default_domain{}, tag, tagged_leaf{});
};

struct environment_sender {
  using sender_concept = ex::sender_t;

  struct attributes {
    sched_flow::inplace_stop_token stop;

    constexpr int query(no_apply) const noexcept { return 7; }
    constexpr int query(const forwarding_key &key) const noexcept {
      return key.value * 2;
    }
    constexpr int query(const customized_key &key) const noexcept {
      return key.value * 3;
    }
    constexpr int query(const opted_out_key &) const noexcept { return 0; }
    constexpr sched_flow::inplace_stop_token
    query(sched_flow::get_stop_token_t) const noexcept {
      return stop;
    }
  };

  sched_flow::inplace_stop_token stop;
  constexpr attributes get_env() const noexcept { return {stop}; }
};

struct passthrough_tag {
  template <class S, class Env>
  static auto get_completion_signatures(S &&s, Env &&env) noexcept
      -> decltype(ex::get_completion_signatures(
          std::forward<S>(s).template get<2>(), std::forward<Env>(env))) {
    return {};
  }

  template <class S, class R>
  static auto connect(S &&s, R &&receiver) noexcept
      -> decltype(ex::connect(std::forward<S>(s).template get<2>(),
                              std::forward<R>(receiver))) {
    return ex::connect(std::forward<S>(s).template get<2>(),
                       std::forward<R>(receiver));
  }
};

using signatures = ex::completion_signatures<
    ex::set_value_t(const int &), ex::set_value_t(int),
    ex::set_error_t(typed_error), ex::set_stopped_t()>;

struct metadata_sender {
  using sender_concept = ex::sender_t;
  using completion_signatures = signatures;
};

template <class...> struct types {};
template <class... Values>
using references = ex::completion_signatures<ex::set_value_t(Values &...)>;
template <class> using drop_error = ex::completion_signatures<>;
template <class T>
concept has_tag = requires { typename ex::tag_of_t<T>; };
template <class T>
concept has_scheduler = requires(const T &env) { ex::get_scheduler(env); };

template <auto Query, class Env>
concept has_query = requires(const Env &env) { Query(env); };

template <class Env, class Query>
concept has_attribute =
    requires(const Env &env, const Query &key) { env.query(key); };

template <class... Args>
  requires(sizeof...(Args) == 0)
using zero_only = ex::completion_signatures<ex::set_value_t()>;

template <class S>
concept valid_transform = requires {
  typename ex::transform_completion_signatures_of<
      S, ex::empty_env, ex::completion_signatures<>, zero_only>;
};

struct allocator_env {
  auto query(sched_flow::get_allocator_t) const noexcept
      -> std::allocator<int> {
    return {};
  }
};

template <class S, class Env> constexpr auto selected_value(S source, Env env) {
  return ex::transform_sender(ex::detail::get_domain_late(source, env),
                              std::move(source), env)
      .value;
}

static_assert(ex::sender_to<domain::node<0>, target>);
static_assert(std::same_as<ex::completion_signatures_of_t<domain::node<0>,
                                                          const local_env &>,
                           ex::completion_signatures<ex::set_value_t(int)>>);
static_assert(!ex::sender_in<domain::node<0>>);
static_assert(!std::is_move_constructible_v<
              ex::connect_result_t<domain::node<0>, target>>);
static_assert(ex::sender_to<reference_source, target>);
static_assert(noexcept(ex::connect(reference_source{},
                                   std::declval<target>())));
static_assert(!has_tag<domain::node<2>>);
static_assert(std::same_as<ex::tag_of_t<const tagged_leaf &>, source_tag>);
static_assert(std::same_as<ex::tag_of_t<tagged_tuple>, intermediate_tag>);
static_assert(!has_scheduler<ex::empty_env>);
static_assert(!has_query<sched_flow::get_allocator, ex::empty_env>);
static_assert(!has_query<ex::get_domain, ex::empty_env>);
static_assert(!has_query<ex::get_delegation_scheduler, ex::empty_env>);
static_assert(
    !has_query<ex::get_completion_scheduler<ex::set_value_t>, ex::empty_env>);
static_assert(std::same_as<ex::env_of_t<no_apply>, ex::empty_env>);
static_assert(
    std::same_as<decltype(sched_flow::get_stop_token(ex::empty_env{})),
                 sched_flow::never_stop_token>);
static_assert(!sched_flow::forwarding_query(no_apply{}));
static_assert(!can_transform<cyclic_domain, cycle_left>);
static_assert(!can_transform<invalid_domain, cycle_left>);
static_assert(!can_apply<no_apply>);
static_assert(!valid_transform<metadata_sender>);
static_assert(ex::scheduler<sch<0>>);
static_assert(ex::get_scheduler(scheduler_env{}) == sch<1>{});
static_assert(ex::get_delegation_scheduler(scheduler_env{}) == sch<0>{});
static_assert(ex::get_forward_progress_guarantee(sch<1>{}) ==
              ex::forward_progress_guarantee::parallel);
static_assert(ex::get_forward_progress_guarantee(sch<0>{}) ==
              ex::forward_progress_guarantee::weakly_parallel);
static_assert(std::same_as<decltype(ex::detail::get_domain_early(
                               multi_channel<false, false>{})),
                           selected_domain<2>>);
static_assert(std::same_as<decltype(ex::detail::get_domain_early(
                               multi_channel<true, false>{})),
                           selected_domain<4>>);
static_assert(std::same_as<decltype(ex::detail::get_domain_early(
                               multi_channel<false, true>{})),
                           ex::default_domain>);
static_assert(selected_value(multi_channel<true, false>{},
                             receiver_domain_env{}) == 4);
static_assert(selected_value(multi_channel<false, false>{},
                             receiver_domain_env{}) == 2);
static_assert(selected_value(multi_channel<false, true>{},
                             receiver_domain_env{}) == 5);
static_assert(selected_value(bare_sender{}, scheduler_env{}) == 1);
static_assert(selected_value(preferred_domain_sender{}, scheduler_env{}) == 4);
static_assert(selected_value(destination_expression{}, receiver_domain_env{}) ==
              6);
static_assert(ex::transform_sender(ex::default_domain{},
                                   ex::detail::make_sender(tag_hook{}, 21))
                  .value == 21);
static_assert(ex::transform_env(ex::default_domain{},
                                ex::detail::make_sender(tag_hook{}, 30),
                                ex::empty_env{}) == 30);
using forwarded_attributes = ex::env_of_t<decltype(ex::detail::make_sender(
    tag_hook{}, 0, environment_sender{}))>;
static_assert(!has_attribute<forwarded_attributes, no_apply>);
static_assert(!has_attribute<forwarded_attributes, opted_out_key>);
static_assert(has_attribute<forwarded_attributes, forwarding_key>);
static_assert(has_attribute<forwarded_attributes, customized_key>);
static_assert(
    ex::sender_to<decltype(ex::detail::make_sender(
                      passthrough_tag{}, ex::empty_env{}, terminal_sender{0})),
                  target>);
static_assert(sched_flow::forwarding_query(sched_flow::get_allocator));
static_assert(sched_flow::forwarding_query(ex::get_domain));
static_assert(sched_flow::forwarding_query(ex::get_scheduler));
static_assert(sched_flow::forwarding_query(ex::get_delegation_scheduler));
static_assert(
    !sched_flow::forwarding_query(ex::get_forward_progress_guarantee));
static_assert(std::same_as<decltype(sched_flow::get_allocator(allocator_env{})),
                           std::allocator<int>>);
static_assert(ex::apply_sender(ex::default_domain{}, apply_tag{},
                               tagged_leaf{{}, 4}, 2) == 6);
static_assert(ex::apply_sender(override_domain{}, apply_tag{},
                               tagged_leaf{{}, 4}, 2) == 2);
static_assert(!noexcept(ex::apply_sender(override_domain{}, apply_tag{},
                                         tagged_leaf{{}, 4}, 2)));
static_assert(ex::transform_env(override_domain{}, tagged_leaf{{}, 4},
                                ex::empty_env{}) == 4);
static_assert(std::same_as<ex::value_types_of_t<metadata_sender, ex::empty_env,
                                                types, types>,
                           types<types<const int &>, types<int>>>);
static_assert(std::same_as<ex::value_types_of_t<metadata_sender>,
                           std::variant<std::tuple<int>>>);
static_assert(std::same_as<ex::error_types_of_t<metadata_sender>,
                           std::variant<typed_error>>);
static_assert(ex::sends_stopped<metadata_sender>);
static_assert(!std::is_default_constructible_v<
              ex::error_types_of_t<domain::node<0>, const local_env &>>);
static_assert(std::same_as<
              ex::transform_completion_signatures_of<
                  metadata_sender, ex::empty_env, ex::completion_signatures<>,
                  references, drop_error, ex::completion_signatures<>>,
              ex::completion_signatures<ex::set_value_t(const int &),
                                        ex::set_value_t(int &)>>);

int main() {
  int output = 0;

  int transforms = 0;
  target receiver{&output, {&transforms}};

  domain::node<0> sender{40};
  (void)ex::get_completion_signatures(sender, receiver.env);

  if (transforms != 0 || output != 0) {
    return 1;
  }

  auto operation = ex::connect(sender, receiver);

  if (transforms != 2 || output != 0) {
    return 2;
  }

  ex::start(operation);

  if (output != 42) {
    return 3;
  }

  auto by_reference = ex::connect(reference_source{}, receiver);
  ex::start(by_reference);

  if (output != 8) {
    return 4;
  }

  int moves = 0;

  int steps = 0;

  (void)ex::get_completion_signatures(prvalue_source{&moves, &steps},
                                      receiver.env);
  if (moves != 0 || steps != 0) {
    return 5;
  }

  auto prvalue = ex::connect(prvalue_source{&moves, &steps}, receiver);
  if (moves != 0 || steps != 2 || output != 8) {
    return 6;
  }

  ex::start(prvalue);

  if (output != 9) {
    return 7;
  }

  sched_flow::inplace_stop_source source;
  auto expression = ex::detail::make_sender(
      tag_hook{}, 0, environment_sender{source.get_token()});

  auto joined =
      ex::detail::joined_env{ex::empty_env{}, ex::get_env(expression)};
  if (sched_flow::get_stop_token(joined) != source.get_token() ||
      joined.query(forwarding_key{6}) != 12 ||
      joined.query(customized_key{5}) != 15) {
    return 8;
  }

  auto passthrough = ex::detail::make_sender(passthrough_tag{}, ex::empty_env{},
                                             terminal_sender{7});
  auto child = ex::connect(std::move(passthrough), receiver);
  ex::start(child);

  return output == 7 ? 0 : 9;
}

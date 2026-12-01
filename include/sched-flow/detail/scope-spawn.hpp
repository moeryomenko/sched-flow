#pragma once

#include <sched-flow/ext/scope.hpp>

namespace sched_flow::ext {

namespace scope_detail {
struct binding;
}

class scope_storage {
public:
  explicit scope_storage(std::span<std::byte> backing) noexcept
      : reservation_(backing) {}

  ~scope_storage() {
    if (!idle()) {
      std::terminate();
    }
  }

  [[nodiscard]] bool idle() const noexcept { return reservation_.idle(); }

private:
  friend struct scope_detail::binding;
  scope_detail::core::static_reservation reservation_;
};

enum class scope_region : std::uint8_t { scope, operation, result };
enum class scope_prepare_errc : std::uint8_t {
  closed,
  size_overflow,
  short_backing,
  misaligned_backing,
  overlap,
  busy
};

struct scope_prepare_error {
  scope_prepare_errc code;
  scope_region region;
  bool operator==(const scope_prepare_error &) const = default;
};

struct scope_spawn_layout {
  execution::static_storage_requirements operation;
  execution::static_storage_requirements result;
};

namespace scope_detail {

struct binding {
  static auto &reservation(scope_storage &storage) noexcept {
    return storage.reservation_;
  }

  static bool overlaps(std::span<std::byte> backing, const volatile void *other,
                       std::size_t extent) noexcept {
    if (backing.empty() || extent == 0) {
      return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(backing.data());
    const auto start = reinterpret_cast<std::uintptr_t>(other);
    return base <= start ? start - base < backing.size()
                         : base - start < extent;
  }

  template <class... Objects>
  static std::expected<void, scope_prepare_error>
  check(scope_storage &storage, ex::static_storage_requirements layout,
        scope_region region, const Objects &...objects) noexcept {
    const auto backing = reservation(storage).backing();
    const auto start = reinterpret_cast<std::uintptr_t>(backing.data());
    if (layout.alignment == 0 ||
        backing.size() > std::numeric_limits<std::uintptr_t>::max() - start) {
      return std::unexpected(
          scope_prepare_error{scope_prepare_errc::size_overflow, region});
    }
    if (backing.size() < layout.bytes) {
      return std::unexpected(
          scope_prepare_error{scope_prepare_errc::short_backing, region});
    }
    if (start % layout.alignment != 0) {
      return std::unexpected(
          scope_prepare_error{scope_prepare_errc::misaligned_backing, region});
    }
    if (overlaps(backing, &storage, sizeof(storage)) ||
        (overlaps(backing, std::addressof(objects), sizeof(objects)) || ...)) {
      return std::unexpected(
          scope_prepare_error{scope_prepare_errc::overlap, region});
    }
    return {};
  }
};

// Adopt the initial reservation reference. Copied owners retain the same
// stable object, never its original caller or producer.
template <class State> class storage_owner {
public:
  storage_owner() noexcept = default;
  explicit storage_owner(State &state) noexcept : state_(&state) {}
  storage_owner(const storage_owner &other) noexcept : state_(other.state_) {
    if (state_ != nullptr) {
      state_->retain();
    }
  }
  storage_owner(storage_owner &&other) noexcept
      : state_(std::exchange(other.state_, nullptr)) {}
  ~storage_owner() { reset(); }

  void reset() noexcept {
    if (auto *state = std::exchange(state_, nullptr)) {
      state->release();
    }
  }

  explicit operator bool() const noexcept { return state_ != nullptr; }
  State *operator->() const noexcept { return state_; }

private:
  State *state_ = nullptr;
};

template <class Scope> struct bound_scope : core::static_anchor {
  Scope scope;
};

template <class Scope>
concept concrete_scope = std::same_as<Scope, simple_counting_scope> ||
                         std::same_as<Scope, counting_scope>;

} // namespace scope_detail

template <scope_detail::concrete_scope Scope> class static_scope_owner;

template <scope_detail::concrete_scope Scope>
[[nodiscard]] auto try_make_scope(scope_storage &) noexcept
    -> std::expected<static_scope_owner<Scope>, scope_prepare_error>;

template <scope_detail::concrete_scope Scope> class static_scope_owner {
public:
  static_scope_owner(static_scope_owner &&) noexcept = default;
  Scope &operator*() const noexcept { return state_->scope; }
  Scope *operator->() const noexcept { return &state_->scope; }
  void reset() noexcept { state_.reset(); }

private:
  friend auto try_make_scope<Scope>(scope_storage &) noexcept
      -> std::expected<static_scope_owner, scope_prepare_error>;

  explicit static_scope_owner(scope_detail::bound_scope<Scope> &state) noexcept
      : state_(state) {}

  scope_detail::storage_owner<scope_detail::bound_scope<Scope>> state_;
};

template <scope_detail::concrete_scope Scope>
[[nodiscard]] constexpr execution::static_storage_requirements
scope_requirements() noexcept {
  return scope_detail::core::own_storage<scope_detail::bound_scope<Scope>>();
}

template <scope_detail::concrete_scope Scope>
[[nodiscard]] auto try_make_scope(scope_storage &storage) noexcept
    -> std::expected<static_scope_owner<Scope>, scope_prepare_error> {
  using scope_detail::binding;
  if (auto checked = binding::check(storage, scope_requirements<Scope>(),
                                    scope_region::scope);
      !checked) {
    return std::unexpected(checked.error());
  }
  auto &reservation = binding::reservation(storage);
  if (!reservation.claim()) {
    return std::unexpected(
        scope_prepare_error{scope_prepare_errc::busy, scope_region::scope});
  }
  return static_scope_owner<Scope>(
      reservation.construct<scope_detail::bound_scope<Scope>>(true));
}

namespace scope_detail {

template <class State, bool Static>
using owner_t =
    std::conditional_t<Static, storage_owner<State>, std::shared_ptr<State>>;

template <bool Static, class Env>
using eager_env_t = std::conditional_t<
    Static, core::joined_env<core::static_storage_property, const Env &>,
    const Env &>;

template <bool Static, bool Counting, class Env>
using producer_env_t = nested_env_t<Counting, eager_env_t<Static, Env>>;

template <class S, bool Static, bool Counting, class Env>
concept spawn_source =
    core::routed_sender<S, producer_env_t<Static, Counting, Env>> &&
    (!Static ||
     core::nothrow_routed_sender<S, producer_env_t<Static, Counting, Env>>);

template <class... Sig>
constexpr bool detached_signatures(ex::completion_signatures<Sig...>) noexcept {
  return ((std::same_as<Sig, ex::set_value_t()> ||
           std::same_as<Sig, ex::set_stopped_t()>) &&
          ...);
}

template <class S, bool Static, bool Counting, class Env>
concept detached_source =
    spawn_source<S, Static, Counting, Env> &&
    detached_signatures(ex::completion_signatures_of_t<
                        S, producer_env_t<Static, Counting, Env>>{});

template <bool Static, class Signatures> struct future_plan {};

template <bool Static, class... Sig>
  requires(requires {
            typename core::transfer_case<Sig>::signatures;
          } && ...) && (!Static || (core::transfer_case<Sig>::nothrow && ...))
struct future_plan<Static, ex::completion_signatures<Sig...>> {
  using storage = core::unique_variant<
      std::monostate, typename core::transfer_case<Sig>::packet...,
      std::conditional_t<(core::transfer_case<Sig>::nothrow && ...),
                         std::monostate,
                         std::tuple<ex::set_error_t, std::exception_ptr>>>;
  using signatures = typename core::merge_signatures<
      core::type_list<ex::completion_signatures<ex::set_stopped_t()>,
                      typename core::transfer_case<Sig>::signatures...>>::type;
};

template <class S, bool Static, bool Counting, class Env>
using future_plan_t =
    future_plan<Static, ex::completion_signatures_of_t<
                            S, producer_env_t<Static, Counting, Env>>>;

template <class S, bool Static, bool Counting, class Env>
concept future_source = spawn_source<S, Static, Counting, Env> && requires {
  typename future_plan_t<S, Static, Counting, Env>::signatures;
};

template <class Plan, bool Static>
class future_cache
    : public core::child_control_lifetime<future_cache<Plan, Static>, Static> {
public:
  using signatures = typename Plan::signatures;
  using owner = owner_t<future_cache, Static>;
  static constexpr bool caller_backed = Static;

  template <class Channel, class... Args>
  void publish(Args &&...args) noexcept {
    using Packet = typename core::transfer_case<Channel(Args && ...)>::packet;
    if constexpr (core::execution_exceptions &&
                  !std::is_nothrow_constructible_v<Packet, Channel, Args...>) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
      try {
        result_.emplace(std::in_place_type<Packet>, Channel{},
                        std::forward<Args>(args)...);
      } catch (...) {
        result_.emplace(
            std::in_place_type<std::tuple<ex::set_error_t, std::exception_ptr>>,
            ex::set_error, std::current_exception());
      }
#endif
    } else {
      result_.emplace(std::in_place_type<Packet>, Channel{},
                      std::forward<Args>(args)...);
    }
    join_waiter waiter{};
    {
      const std::lock_guard lock(mutex_);
      ready_ = true;
      waiter = std::exchange(waiter_, {});
    }
    if (waiter.deliver != nullptr) {
      waiter.deliver(waiter.state);
    }
  }

  bool await(join_waiter waiter) noexcept {
    const std::lock_guard lock(mutex_);
    if (ready_) {
      return true;
    }
    waiter_ = waiter;
    return false;
  }

  template <class R> void deliver(R &receiver) noexcept {
    if (get_stop_token(ex::get_env(receiver)).stop_requested()) {
      ex::set_stopped(std::move(receiver));
      return;
    }
    if (!result_) {
      std::terminate();
    }
    deliver_packet(receiver, *result_);
  }

private:
  template <class R, class... Packet>
  static void deliver_packet(R &receiver,
                             std::variant<Packet...> &storage) noexcept {
    const auto deliver = [&]<class T>() noexcept {
      if constexpr (!std::same_as<T, std::monostate>) {
        if (auto *packet = std::get_if<T>(&storage)) {
          std::apply(
              [&receiver](auto channel, auto &&...values) noexcept {
                channel(std::move(receiver), std::move(values)...);
              },
              std::move(*packet));
          return true;
        }
      }
      return false;
    };
    if (!(deliver.template operator()<Packet>() || ...)) {
      std::terminate();
    }
  }

  core::hosted_mutex mutex_;
  bool ready_ = false;
  join_waiter waiter_{};
  std::optional<typename Plan::storage> result_;
};

template <class Cache, class R> class future_operation {
public:
  using operation_state_concept = ex::operation_state_t;

  template <class Receiver>
  future_operation(typename Cache::owner &&cache, Receiver &&receiver) noexcept(
      std::is_nothrow_constructible_v<R, Receiver>)
      : receiver_(std::forward<Receiver>(receiver)), cache_(std::move(cache)) {
    if (!cache_) {
      std::terminate();
    }
  }

  future_operation(future_operation &&) = delete;

  void start() & noexcept {
    auto active = cache_;
    if (active->await({this, [](void *self) noexcept {
                         auto &op = *static_cast<future_operation *>(self);
                         op.cache_->deliver(op.receiver_);
                       }})) {
      active->deliver(receiver_);
    }
  }

private:
  R receiver_;
  typename Cache::owner cache_;
};

template <class Cache> class future_sender {
public:
  using sender_concept = ex::sender_t;
  using completion_signatures = typename Cache::signatures;

  explicit future_sender(typename Cache::owner cache) noexcept
      : cache_(std::move(cache)) {}
  future_sender(future_sender &&) noexcept = default;

  template <class R>
    requires ex::receiver_of<R, completion_signatures> &&
             std::constructible_from<std::remove_cvref_t<R>, R> &&
             ((core::execution_exceptions && !Cache::caller_backed) ||
              std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
  auto connect(R &&receiver) && noexcept(
      std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
      -> future_operation<Cache, std::remove_cvref_t<R>> {
    return {std::move(cache_), std::forward<R>(receiver)};
  }

private:
  typename Cache::owner cache_;
};

struct no_result {
  using owner = no_result;
};

template <bool Static, bool Counting, class S, class Env, class Cache>
struct eager_producer
    : core::child_control_lifetime<
          eager_producer<Static, Counting, S, Env, Cache>, Static> {
  using Region = core::static_reservation;
  using Input =
      core::input_receiver_t<S, producer_env_t<Static, Counting, Env>>;
  using Child = ex::connect_result_t<S, Input>;
  using Owner = owner_t<eager_producer, Static>;

  static constexpr auto requirements() noexcept {
    return core::add_storage(core::own_storage<eager_producer>(),
                             core::operation_storage<Child>::value);
  }

  template <class E>
  eager_producer(
      association claim, inplace_stop_token stop, Region *region,
      typename Cache::owner cache, S &&source,
      E &&env) noexcept(std::is_nothrow_constructible_v<Env, E> &&
                        core::nothrow_routed_sender<
                            S, producer_env_t<Static, Counting, Env>>)
      : association_(std::move(claim)), stop_(stop), region_(region),
        env_(std::forward<E>(env)), cache_(std::move(cache)),
        child_(ex::connect(
            std::forward<S>(source),
            Input{this, &Input::template routes_for<eager_producer>})) {}

  auto child_env() const noexcept -> producer_env_t<Static, Counting, Env> {
    if constexpr (Static) {
      return nest_env<Counting>(
          association_, stop_,
          eager_env_t<true, Env>{{region_}, std::as_const(env_)});
    } else {
      return nest_env<Counting>(association_, stop_, std::as_const(env_));
    }
  }

  template <class Channel, class... Args> void finish(Args &&...args) noexcept {
    auto tail = association_.tail();
    auto active = [&]() noexcept {
      if constexpr (Static) {
        return Owner(*this);
      } else {
        return std::move(self_);
      }
    }();
    if constexpr (!std::same_as<Cache, no_result>) {
      cache_->template publish<Channel>(std::forward<Args>(args)...);
    }
  }

  void launch() noexcept
    requires Static
  {
    association_.accept();
    auto active = this->pin();
    ex::start(child_);
  }

  static void launch(const Owner &owner) noexcept
    requires(!Static)
  {
    owner->association_.accept();
    owner->self_ = owner;
    ex::start(owner->child_);
  }

private:
  association association_;
  inplace_stop_token stop_;
  Region *region_;
  Env env_;
  [[no_unique_address]] typename Cache::owner cache_;
  [[no_unique_address]] std::conditional_t<Static, no_result, Owner> self_;
  Child child_;
};

template <class Source, class Env>
auto allocator_for(const Source &source, const Env &env) {
  if constexpr (requires { get_allocator(env); }) {
    return get_allocator(env);
  } else if constexpr (requires { get_allocator(ex::get_env(source)); }) {
    return get_allocator(ex::get_env(source));
  } else {
    return std::allocator<std::byte>{};
  }
}

template <class S, bool Static, bool Counting, class Env>
using cache_t = future_cache<future_plan_t<S, Static, Counting, Env>, Static>;

template <class Producer, class Cache = no_result>
constexpr std::expected<scope_spawn_layout, scope_prepare_error>
spawn_layout() noexcept {
  constexpr auto operation = Producer::requirements();
  if (operation.alignment == 0) {
    return std::unexpected(scope_prepare_error{
        scope_prepare_errc::size_overflow, scope_region::operation});
  }
  if constexpr (std::same_as<Cache, no_result>) {
    return scope_spawn_layout{operation, {0, 1}};
  } else {
    return scope_spawn_layout{operation, core::own_storage<Cache>()};
  }
}

inline constexpr scope_prepare_error closed_error{scope_prepare_errc::closed,
                                                  scope_region::scope};

template <class S, class Env = execution::empty_env, bool Counting = true>
  requires scope_detail::detached_source<S, true, Counting, Env>
[[nodiscard]] constexpr auto spawn_requirements() noexcept {
  return spawn_layout<eager_producer<true, Counting, S, Env, no_result>>();
}

template <class S, class Env = execution::empty_env, bool Counting = true>
  requires scope_detail::future_source<S, true, Counting, Env>
[[nodiscard]] constexpr auto spawn_future_requirements() noexcept {
  using Cache = cache_t<S, true, Counting, Env>;
  return spawn_layout<eager_producer<true, Counting, S, Env, Cache>, Cache>();
}

template <bool Counting, class S, class Env = execution::empty_env>
  requires scope_detail::detached_source<S, true, Counting,
                                         std::decay_t<Env>> &&
           std::is_nothrow_constructible_v<std::decay_t<Env>, Env>
[[nodiscard]] auto try_spawn(scope_storage &storage,
                             scope_detail::token<Counting> token, S &&source,
                             Env &&env = {}) noexcept
    -> std::expected<void, scope_prepare_error> {
  using Producer =
      eager_producer<true, Counting, S, std::decay_t<Env>, no_result>;
  if (auto checked = binding::check(storage, Producer::requirements(),
                                    scope_region::operation, source, env);
      !checked) {
    return checked;
  }
  auto &region = binding::reservation(storage);
  if (!region.claim()) {
    return std::unexpected(
        scope_prepare_error{scope_prepare_errc::busy, scope_region::operation});
  }
  auto claim = token.associate();
  if (!claim) {
    region.abandon_claim();
    return std::unexpected(closed_error);
  }
  auto preparation_tail = claim.tail();
  auto &producer = region.construct<Producer>(
      true, std::move(claim), token.stop_token(), &region, no_result{},
      std::forward<S>(source), std::forward<Env>(env));
  // The initial root reference now belongs to the terminal route.
  producer.launch();
  return {};
}

template <bool Counting, class S, class Env = execution::empty_env>
  requires scope_detail::future_source<S, true, Counting, std::decay_t<Env>> &&
           std::is_nothrow_constructible_v<std::decay_t<Env>, Env>
[[nodiscard]] auto try_spawn_future(scope_storage &storage,
                                    scope_storage &result,
                                    scope_detail::token<Counting> token,
                                    S &&source, Env &&env = {}) noexcept
    -> std::expected<scope_detail::future_sender<scope_detail::cache_t<
                         S, true, Counting, std::decay_t<Env>>>,
                     scope_prepare_error> {
  using Cache = cache_t<S, true, Counting, std::decay_t<Env>>;
  using Producer = eager_producer<true, Counting, S, std::decay_t<Env>, Cache>;
  if (auto checked =
          binding::check(storage, Producer::requirements(),
                         scope_region::operation, result, source, env);
      !checked) {
    return std::unexpected(checked.error());
  }
  if (auto checked = binding::check(result, core::own_storage<Cache>(),
                                    scope_region::result, storage, source, env);
      !checked) {
    return std::unexpected(checked.error());
  }
  auto &operation_region = binding::reservation(storage);
  auto &result_region = binding::reservation(result);
  const auto backing = result_region.backing();
  if (binding::overlaps(operation_region.backing(), backing.data(),
                        backing.size())) {
    return std::unexpected(
        scope_prepare_error{scope_prepare_errc::overlap, scope_region::result});
  }
  if (!operation_region.claim()) {
    return std::unexpected(
        scope_prepare_error{scope_prepare_errc::busy, scope_region::operation});
  }
  if (!result_region.claim()) {
    operation_region.abandon_claim();
    return std::unexpected(
        scope_prepare_error{scope_prepare_errc::busy, scope_region::result});
  }
  auto claim = token.associate();
  if (!claim) {
    result_region.abandon_claim();
    operation_region.abandon_claim();
    return std::unexpected(closed_error);
  }
  auto preparation_tail = claim.tail();
  storage_owner<Cache> cache(result_region.construct<Cache>(true));
  auto &producer = operation_region.construct<Producer>(
      true, std::move(claim), token.stop_token(), &operation_region, cache,
      std::forward<S>(source), std::forward<Env>(env));
  producer.launch();
  return future_sender<Cache>(std::move(cache));
}

template <bool Counting, class S, class Env = execution::empty_env>
  requires scope_detail::core::execution_exceptions &&
           scope_detail::detached_source<S, false, Counting,
                                         std::decay_t<Env>> &&
           std::constructible_from<std::decay_t<Env>, Env>
[[nodiscard]] auto spawn(scope_detail::token<Counting> token, S &&source,
                         Env &&env = {})
    -> std::expected<void, scope_prepare_error> {
  using Producer =
      eager_producer<false, Counting, S, std::decay_t<Env>, no_result>;
  auto claim = token.associate();
  if (!claim) {
    return std::unexpected(closed_error);
  }
  auto preparation_tail = claim.tail();
  auto producer = std::allocate_shared<Producer>(
      allocator_for(source, env), std::move(claim), token.stop_token(), nullptr,
      no_result{}, std::forward<S>(source), std::forward<Env>(env));
  Producer::launch(producer);
  return {};
}

template <bool Counting, class S, class Env = execution::empty_env>
  requires scope_detail::core::execution_exceptions &&
           scope_detail::future_source<S, false, Counting, std::decay_t<Env>> &&
           std::constructible_from<std::decay_t<Env>, Env>
[[nodiscard]] auto spawn_future(scope_detail::token<Counting> token, S &&source,
                                Env &&env = {})
    -> std::expected<scope_detail::future_sender<scope_detail::cache_t<
                         S, false, Counting, std::decay_t<Env>>>,
                     scope_prepare_error> {
  using Cache = cache_t<S, false, Counting, std::decay_t<Env>>;
  using Producer = eager_producer<false, Counting, S, std::decay_t<Env>, Cache>;
  auto claim = token.associate();
  if (!claim) {
    return std::unexpected(closed_error);
  }
  auto preparation_tail = claim.tail();
  auto allocator = allocator_for(source, env);
  auto cache = std::allocate_shared<Cache>(allocator);
  auto producer = std::allocate_shared<Producer>(
      allocator, std::move(claim), token.stop_token(), nullptr, cache,
      std::forward<S>(source), std::forward<Env>(env));
  Producer::launch(producer);
  return future_sender<Cache>(std::move(cache));
}

} // namespace scope_detail

using scope_detail::spawn;
using scope_detail::spawn_future;
using scope_detail::spawn_future_requirements;
using scope_detail::spawn_requirements;
using scope_detail::try_spawn;
using scope_detail::try_spawn_future;

} // namespace sched_flow::ext

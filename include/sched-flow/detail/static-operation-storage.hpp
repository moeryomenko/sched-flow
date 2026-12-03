#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <span>

namespace sched_flow::execution {

struct static_storage_requirements {
  std::size_t bytes;
  std::size_t alignment;
};

enum class static_storage_error : std::uint8_t {
  size_overflow,
  short_backing,
  misaligned_backing,
  overlaps_storage,
  busy
};

namespace detail {

// A scope's typed plan can retain several enclosing scopes. It is forwarded
// alongside the use-child notification installed by with_resource.
struct scoped_child_retirement_query {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }
};

struct no_child_retirement {
  constexpr no_child_retirement hold() const noexcept { return {}; }
};

template <class Env> auto child_retirement_plan(const Env &env) noexcept {
  // The result is copied by value before hold(), including when a custom
  // query returns a reference. Ignore unrelated catch-all query results.
  if constexpr (requires {
                  std::declval<std::decay_t<decltype(env.query(
                      scoped_child_retirement_query{}))>>()
                      .hold();
                }) {
    return env.query(scoped_child_retirement_query{});
  } else {
    return no_child_retirement{};
  }
}

template <class Env>
using child_retirement_t =
    decltype(child_retirement_plan(std::declval<Env>()).hold());

template <class R>
auto hold_child_retirement(const R &receiver) noexcept
    -> child_retirement_t<env_of_t<R>> {
  if constexpr (!std::same_as<child_retirement_t<env_of_t<R>>,
                              no_child_retirement>) {
    return child_retirement_plan(execution::get_env(receiver)).hold();
  } else {
    return {};
  }
}

struct enclosing_scope_query {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }
};

struct scope_match {
  bool found;
};

// Only library-owned plan carriers can establish stable plan identity. A
// custom environment may forward ordinary queries but replace its plan.
struct held_plan_scope_query {};

template <class Env> struct stable_scope_plan {
  static bool contains(const Env &, const void *) noexcept { return false; }
};

template <class Query, class Env>
concept scope_identity_query = requires(const Env &env, const void *scope) {
  { env.query(Query{}, scope) } noexcept -> std::same_as<scope_match>;
};

template <class Query, class Env>
bool lookup_scope(const forwarding_env<Env> &, const void *) noexcept;

template <class Query, class Local, class Parent>
bool lookup_scope(const joined_env<Local, Parent> &, const void *) noexcept;

template <class Query, class Env>
bool lookup_scope(const Env &env, const void *scope) noexcept {
  if constexpr (std::same_as<Query, held_plan_scope_query>) {
    return stable_scope_plan<Env>::contains(env, scope);
  } else if constexpr (scope_identity_query<Query, Env>) {
    return env.query(Query{}, scope).found;
  }
  return false;
}

template <class Query, class Env>
bool lookup_scope(const forwarding_env<Env> &env, const void *scope) noexcept {
  return lookup_scope<Query>(std::as_const(env.env), scope);
}

template <class Query, class Local, class Parent>
bool lookup_scope(const joined_env<Local, Parent> &env,
                  const void *scope) noexcept {
  if constexpr (std::same_as<Query, held_plan_scope_query>) {
    // Follow the same precedence as the actual unary retirement-plan query.
    // An opaque override cannot certify the identity its hold acquired.
    if constexpr (sched_flow::detail::has_query<
                      scoped_child_retirement_query,
                      std::remove_reference_t<Local>>) {
      return lookup_scope<Query>(std::as_const(env.local), scope);
    }
  } else if constexpr (scope_identity_query<Query, Local>) {
    return lookup_scope<Query>(std::as_const(env.local), scope);
  }
  return lookup_scope<Query>(std::as_const(env.parent), scope);
}

template <class Env>
bool depends_on_scope(const Env &env, const void *scope) noexcept {
  return lookup_scope<enclosing_scope_query>(env, scope);
}

template <class Env>
const auto &hold_source(const forwarding_env<Env> &env) noexcept {
  return env.env;
}

template <class Env> const auto &hold_source(const Env &env) noexcept {
  return env.parent;
}

// The type records the control's unconditional hold. Query the stable
// upstream plan through the existing environment, before local overrides.
// No extra state is captured by senders that store this environment.
template <class Env> struct held_scope_environment {
  Env env;

  scope_match query(enclosing_scope_query, const void *scope) const noexcept {
    return {depends_on_scope(env, scope) ||
            lookup_scope<held_plan_scope_query>(hold_source(env), scope)};
  }

  template <class Query, class... Args>
    requires(!std::same_as<Query, enclosing_scope_query>) &&
            sched_flow::detail::has_query<Query, std::remove_reference_t<Env>,
                                          Args...>
  decltype(auto) query(const Query &key, Args &&...args) const noexcept(
      noexcept(std::as_const(env).query(key, std::forward<Args>(args)...))) {
    return std::as_const(env).query(key, std::forward<Args>(args)...);
  }
};

template <class Env> struct stable_scope_plan<held_scope_environment<Env>> {
  static bool contains(const held_scope_environment<Env> &env,
                       const void *scope) noexcept {
    return lookup_scope<held_plan_scope_query>(env.env, scope);
  }
};

template <class Env, class Holds>
using held_scope_env =
    std::conditional_t<std::same_as<Holds, no_child_retirement>, Env,
                       held_scope_environment<Env>>;

template <class Env, class Parent>
using child_scope_env = held_scope_env<Env, child_retirement_t<Parent>>;

template <class Holds, class ReadEnv>
auto with_held_scopes(const Holds &, ReadEnv read_env) noexcept
    -> held_scope_env<std::invoke_result_t<ReadEnv>, Holds> {
  if constexpr (std::same_as<Holds, no_child_retirement>) {
    return read_env();
  } else {
    return {read_env()};
  }
}

template <class Env>
using scoped_forwarding_env = child_scope_env<forwarding_env<Env>, Env>;

template <class R>
auto forward_with_held_scopes(
    const R &receiver, const child_retirement_t<env_of_t<R>> &holds) noexcept
    -> scoped_forwarding_env<env_of_t<R>> {
  return with_held_scopes(holds, [&]() noexcept -> forwarding_env<env_of_t<R>> {
    return {execution::get_env(receiver)};
  });
}

// Each concurrently live allocation gets room for its worst-case alignment
// padding. A selected branch needs the maximum, not the sum, of alternatives.
constexpr static_storage_requirements
add_storage(static_storage_requirements left,
            static_storage_requirements right) noexcept {
  if (left.alignment == 0 || right.alignment == 0 ||
      right.bytes > std::numeric_limits<std::size_t>::max() - left.bytes) {
    return {0, 0};
  }
  return {left.bytes + right.bytes,
          left.alignment < right.alignment ? right.alignment : left.alignment};
}

constexpr static_storage_requirements
either_storage(static_storage_requirements left,
               static_storage_requirements right) noexcept {
  if (left.alignment == 0 || right.alignment == 0) {
    return {0, 0};
  }
  return {left.bytes < right.bytes ? right.bytes : left.bytes,
          left.alignment < right.alignment ? right.alignment : left.alignment};
}

template <class State>
constexpr static_storage_requirements own_storage() noexcept {
  return add_storage({sizeof(State), alignof(State)}, {alignof(State) - 1, 1});
}

template <class Operation> struct operation_storage {
  static constexpr static_storage_requirements value{0, 1};
};

template <class Selected, class Child, class F, class R>
struct operation_storage<mapped_operation<Selected, Child, F, R>>
    : operation_storage<connect_result_t<
          Child,
          typename mapped_operation<Selected, Child, F, R>::ChildReceiver>> {};

class static_reservation;

struct static_storage_query {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }
};

template <class Env>
concept static_storage_env = requires(const std::remove_reference_t<Env> &env) {
  {
    env.query(static_storage_query{})
  } noexcept -> std::same_as<static_reservation &>;
};

inline static_reservation &
get_static_storage(const static_storage_env auto &env) noexcept {
  return env.query(static_storage_query{});
}

struct static_storage_property {
  static_reservation *reservation;
  static_reservation &query(static_storage_query) const noexcept {
    return *reservation;
  }
};

class static_anchor;

class static_pin {
public:
  explicit static_pin(static_anchor &anchor) noexcept;
  static_pin(const static_pin &) = delete;
  ~static_pin();

private:
  static_anchor &anchor_;
};

class static_anchor {
public:
  static_pin pin() noexcept { return static_pin(*this); }
  void retain() noexcept { owners_.fetch_add(1, std::memory_order_relaxed); }
  void release() noexcept;

protected:
  static_anchor() noexcept = default;

private:
  friend class static_pin;
  friend class static_reservation;
  std::atomic<std::size_t> owners_{1};
  static_reservation *reservation_ = nullptr;
  void (*destroy_)(static_anchor &) noexcept = nullptr;
};

class static_reservation {
public:
  explicit static_reservation(std::span<std::byte> backing) noexcept
      : backing_(backing) {}

  bool idle() const noexcept {
    return live_.load(std::memory_order_acquire) == 0;
  }

  bool claim() noexcept {
    std::size_t expected = 0;
    if (!live_.compare_exchange_strong(expected, 1,
                                       std::memory_order_acq_rel)) {
      return false;
    }
    offset_.store(0, std::memory_order_relaxed);
    return true;
  }

  // Return an unused root claim before any objects were constructed.
  void abandon_claim() noexcept { release(); }

  std::span<std::byte> backing() const noexcept { return backing_; }

  template <class State, class... Args>
    requires std::is_nothrow_constructible_v<State, Args...>
  State &construct(bool root, Args &&...args) noexcept {
    if (!root) {
      live_.fetch_add(1, std::memory_order_relaxed);
    }
    // Reserve fixed-size, nonoverlapping chunks. Ordering between branches
    // doesn't affect the bound, including if two agents construct concurrently.
    constexpr auto bytes = own_storage<State>().bytes;
    const auto offset = offset_.fetch_add(bytes, std::memory_order_relaxed);
    if (offset > backing_.size() || bytes > backing_.size() - offset) {
      // Only a sender that violated its storage contract can reach this.
      std::terminate();
    }
    void *slot = backing_.data() + offset;
    auto space = bytes;
    auto &state =
        *::new (std::align(alignof(State), sizeof(State), slot, space))
            State(std::forward<Args>(args)...);
    state.reservation_ = this;
    state.destroy_ = [](static_anchor &anchor) noexcept {
      std::destroy_at(static_cast<State *>(&anchor));
    };
    return state;
  }

private:
  friend class static_anchor;
  void release() noexcept { live_.fetch_sub(1, std::memory_order_acq_rel); }

  std::span<std::byte> backing_;
  std::atomic<std::size_t> offset_{0};
  std::atomic<std::size_t> live_{0};
};

inline static_pin::static_pin(static_anchor &anchor) noexcept
    : anchor_(anchor) {
  anchor_.retain();
}

inline static_pin::~static_pin() { anchor_.release(); }

inline void static_anchor::release() noexcept {
  if (owners_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    auto &reservation = *reservation_;
    destroy_(*this);
    reservation.release();
  }
}

// A with_resource use child can be a facade over retained controls. Their
// members may still borrow the handle after the facade has been destroyed.
// Each control holds one retirement reference until its members are gone.
class child_retirement {
public:
  using notification = void (*)(void *) noexcept;

  child_retirement(void *state, notification notify) noexcept
      : state_(state), notify_(notify) {}

  void retain() noexcept { pending_.fetch_add(1, std::memory_order_relaxed); }

  void release() noexcept {
    if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      notify_(state_);
    }
  }

private:
  std::atomic<std::size_t> pending_{1};
  void *state_;
  notification notify_;
};

struct child_retirement_query {
  static constexpr bool query(const forwarding_query_t &) noexcept {
    return true;
  }
};

class child_retirement_registration {
protected:
  template <class Env> void register_retirement(const Env &env) noexcept {
    if constexpr (requires {
                    {
                      env.query(child_retirement_query{})
                    } noexcept -> std::same_as<child_retirement &>;
                  }) {
      retirement_ = &env.query(child_retirement_query{});
      retirement_->retain();
    }
  }

  ~child_retirement_registration() {
    if (retirement_ != nullptr) {
      retirement_->release();
    }
  }

private:
  child_retirement *retirement_ = nullptr;
};

template <class State, bool Static> struct child_control_lifetime;

template <class State>
struct child_control_lifetime<State, false>
    : std::enable_shared_from_this<State>, child_retirement_registration {
  auto pin() noexcept { return this->weak_from_this().lock(); }
};

template <class State>
struct child_control_lifetime<State, true> : static_anchor,
                                             child_retirement_registration {};

template <class State> class static_state_operation {
public:
  using operation_state_concept = operation_state_t;

  explicit static_state_operation(State &state) noexcept : state_(state) {}
  static_state_operation(static_state_operation &&) = delete;
  ~static_state_operation() { state_.release(); }

  void start() & noexcept {
    auto pin = state_.pin();
    state_.start();
  }

private:
  State &state_;
};

template <class State> struct operation_storage<static_state_operation<State>> {
  static constexpr auto value =
      add_storage(own_storage<State>(), State::nested_storage);
};

} // namespace detail
} // namespace sched_flow::execution

#pragma once

#include <sched-flow/execution.hpp>

#include <expected>
#include <span>

namespace sched_flow::execution {

namespace detail {
struct static_preparation;
struct static_split_preparation;
} // namespace detail

class static_operation_storage {
public:
  explicit static_operation_storage(std::span<std::byte> backing) noexcept
      : reservation_(backing) {}

  static_operation_storage(const static_operation_storage &) = delete;
  static_operation_storage &
  operator=(const static_operation_storage &) = delete;

  ~static_operation_storage() {
    if (!idle()) {
      std::terminate();
    }
  }

  [[nodiscard]] bool idle() const noexcept { return reservation_.idle(); }

private:
  friend struct detail::static_preparation;
  friend struct detail::static_split_preparation;
  detail::static_reservation reservation_;
};

class static_operation {
public:
  using operation_state_concept = operation_state_t;

  static_operation(static_operation &&other) noexcept
      : anchor_(std::exchange(other.anchor_, nullptr)), start_(other.start_) {}
  static_operation &operator=(static_operation &&) = delete;
  ~static_operation() { reset(); }

  void reset() noexcept {
    if (auto *anchor = std::exchange(anchor_, nullptr)) {
      anchor->release();
    }
  }

  void start() & noexcept {
    auto &anchor = *anchor_;

    auto active = anchor.pin();

    start_(anchor);
  }

private:
  friend struct detail::static_preparation;

  template <class State>
  explicit static_operation(State &state) noexcept
      : anchor_(&state), start_([](detail::static_anchor &anchor) noexcept {
          execution::start(static_cast<State &>(anchor).operation);
        }) {}

  detail::static_anchor *anchor_;
  void (*start_)(detail::static_anchor &) noexcept;
};

namespace detail {

template <class R> struct static_receiver {
  using receiver_concept = receiver_t;

  static_storage_property backing;
  static_anchor *anchor;
  R receiver;

  auto get_env() const noexcept
      -> joined_env<static_storage_property, env_of_t<R>> {
    return {backing, execution::get_env(receiver)};
  }

  template <class... Args>
    requires std::invocable<set_value_t, R, Args...>
  void set_value(Args &&...args) && noexcept {
    auto active = anchor->pin();
    execution::set_value(std::move(receiver), std::forward<Args>(args)...);
  }

  template <class E>
    requires std::invocable<set_error_t, R, E>
  void set_error(E &&error) && noexcept {
    auto active = anchor->pin();
    execution::set_error(std::move(receiver), std::forward<E>(error));
  }

  void set_stopped() && noexcept
    requires std::invocable<set_stopped_t, R>
  {
    auto active = anchor->pin();
    execution::set_stopped(std::move(receiver));
  }
};

template <class R>
using static_receiver_t = static_receiver<std::remove_cvref_t<R>>;

template <class S, class R>
concept static_preparable =
    receiver<R> && sender_to<S, static_receiver_t<R>> &&
    std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
    requires(S &&source, static_receiver_t<R> &&receiver) {
      {
        execution::connect(std::forward<S>(source), std::move(receiver))
      } noexcept;
    };

template <class S, class R> struct static_root : static_anchor {
  using Operation = connect_result_t<S, static_receiver_t<R>>;

  static_root(static_reservation &storage, S &&source, R &&receiver) noexcept
      : operation(execution::connect(
            std::forward<S>(source),
            static_receiver_t<R>{
                {&storage}, this, std::forward<R>(receiver)})) {}

  Operation operation;
};

struct static_preparation {
  template <class S, class R>
  static constexpr auto requirements = add_storage(
      own_storage<static_root<S, R>>(),
      operation_storage<typename static_root<S, R>::Operation>::value);

  template <class... Inputs>
  static std::expected<void, static_storage_error>
  claim(static_operation_storage &storage, static_storage_requirements layout,
        const Inputs &...inputs) noexcept {
    if (layout.alignment == 0) {
      return std::unexpected(static_storage_error::size_overflow);
    }

    auto &reservation = storage.reservation_;

    const auto backing = reservation.backing();
    if (backing.size() < layout.bytes) {
      return std::unexpected(static_storage_error::short_backing);
    }

    const auto start = reinterpret_cast<std::uintptr_t>(backing.data());
    if (backing.size() > std::numeric_limits<std::uintptr_t>::max() - start) {
      return std::unexpected(static_storage_error::size_overflow);
    }
    if (start % layout.alignment != 0) {
      return std::unexpected(static_storage_error::misaligned_backing);
    }

    const auto overlaps =
        [start, extent = backing.size()](const volatile void *object,
                                         std::size_t bytes) noexcept {
          const auto address = reinterpret_cast<std::uintptr_t>(object);

          return address >= start ? address - start < extent
                                  : start - address < bytes;
        };
    if (overlaps(&storage, sizeof(storage)) ||
        (overlaps(std::addressof(inputs), sizeof(inputs)) || ...)) {
      return std::unexpected(static_storage_error::overlaps_storage);
    }
    if (!reservation.claim()) {
      return std::unexpected(static_storage_error::busy);
    }

    return {};
  }

  template <class S, class R>
  static std::expected<static_operation, static_storage_error>
  bind(static_operation_storage &storage, S &&source, R &&receiver) noexcept {
    if (auto reserved = claim(storage, requirements<S, R>, source, receiver);
        !reserved) {
      return std::unexpected(reserved.error());
    }

    auto &reservation = storage.reservation_;

    return static_operation(reservation.construct<static_root<S, R>>(
        true, reservation, std::forward<S>(source), std::forward<R>(receiver)));
  }
};

struct static_split_preparation {
  template <class S> using State = split_control<S, true>;

  template <class S>
  static constexpr auto requirements =
      add_storage(own_storage<State<S>>(), State<S>::nested_storage);

  template <class S>
  static std::expected<split_sender<State<S>>, static_storage_error>
  bind(static_operation_storage &storage, S &&source) noexcept {
    if (auto reserved =
            static_preparation::claim(storage, requirements<S>, source);
        !reserved) {
      return std::unexpected(reserved.error());
    }

    auto &reservation = storage.reservation_;

    return split_sender<State<S>>{
        typename State<S>::Reference(reservation.construct<State<S>>(
            true, std::forward<S>(source), &reservation))};
  }
};

} // namespace detail

template <class S, class R>
  requires detail::static_preparable<S, R>
[[nodiscard]] constexpr std::expected<static_storage_requirements,
                                      static_storage_error>
static_connection_requirements() noexcept {
  constexpr auto layout = detail::static_preparation::requirements<S, R>;
  if (layout.alignment == 0) {
    return std::unexpected(static_storage_error::size_overflow);
  }

  return layout;
}

template <class S, class R>
  requires detail::static_preparable<S, R>
[[nodiscard]] std::expected<static_operation, static_storage_error>
try_prepare_static_connection(static_operation_storage &storage, S &&source,
                              R &&receiver) noexcept {
  return detail::static_preparation::bind(storage, std::forward<S>(source),
                                          std::forward<R>(receiver));
}

template <class S>
  requires detail::splittable<S, true>
[[nodiscard]] constexpr std::expected<static_storage_requirements,
                                      static_storage_error>
static_split_requirements() noexcept {
  constexpr auto layout = detail::static_split_preparation::requirements<S>;
  if (layout.alignment == 0) {
    return std::unexpected(static_storage_error::size_overflow);
  }

  return layout;
}

template <class S>
  requires detail::splittable<S, true>
[[nodiscard]] auto try_prepare_static_split(static_operation_storage &storage,
                                            S &&source) noexcept {
  return detail::static_split_preparation::bind(storage,
                                                std::forward<S>(source));
}

} // namespace sched_flow::execution

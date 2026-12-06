#pragma once

#include <sched-flow/detail/fan-in.hpp>

namespace sched_flow::execution {

namespace detail {

template <bool Static>
using split_env =
    std::conditional_t<Static,
                       joined_env<child_stop_env, static_storage_property>,
                       child_stop_env>;

template <class Sig> struct split_case;
template <class Channel, class... Args>
struct split_case<Channel(Args...)> : fan_capture<Channel(Args...)> {
  using packet = std::tuple<Channel, std::decay_t<Args>...>;
  using signature = Channel(const std::decay_t<Args> &...);
};

template <bool Static, class Signatures> struct split_plan {};
template <bool Static, class... Sigs>
  requires(split_case<Sigs>::valid && ...) &&
          (!Static || (split_case<Sigs>::nothrow && ...))
struct split_plan<Static, completion_signatures<Sigs...>> {
  using Signatures = typename merge_signatures<
      type_list<unique_signatures<set_stopped_t(),
                                  typename split_case<Sigs>::signature...>,
                std::conditional_t<Static, completion_signatures<>,
                                   completion_signatures<set_error_t(
                                       const std::exception_ptr &)>>>>::type;
  using Packets = unique_variant<
      std::tuple<set_stopped_t>, typename split_case<Sigs>::packet...,
      std::conditional_t<Static, std::tuple<set_stopped_t>,
                         std::tuple<set_error_t, std::exception_ptr>>>;
};

template <class S, bool Static>
using split_plan_t =
    split_plan<Static, completion_signatures_of_t<S, split_env<Static>>>;

template <class S, bool Static>
concept splittable = routed_sender<S, split_env<Static>> && requires {
  typename split_plan_t<S, Static>::Signatures;
} && (!Static || nothrow_routed_sender<S, split_env<Static>>);

struct split_waiter {
  void (*notify)(split_waiter &) noexcept;
  split_waiter *next = nullptr;
};

template <class State> class static_split_reference {
public:
  explicit static_split_reference(State &state) noexcept : state_(&state) {}
  static_split_reference(const static_split_reference &other) noexcept
      : state_(other.state_) {
    if (state_) {
      state_->retain();
    }
  }
  static_split_reference(static_split_reference &&other) noexcept
      : state_(std::exchange(other.state_, nullptr)) {}
  static_split_reference &operator=(static_split_reference other) noexcept {
    std::swap(state_, other.state_);
    return *this;
  }
  ~static_split_reference() {
    if (state_) {
      state_->release();
    }
  }

  State *operator->() const noexcept { return state_; }

private:
  State *state_;
};

template <class S, bool Static>
  requires splittable<S, Static>
struct split_control
    : child_control_lifetime<split_control<S, Static>, Static> {
  using Input = input_receiver_t<S, split_env<Static>>;
  using Child = connect_result_t<S, Input>;
  using Plan = split_plan_t<S, Static>;
  using Reference =
      std::conditional_t<Static, static_split_reference<split_control>,
                         std::shared_ptr<split_control>>;
  static constexpr auto nested_storage = operation_storage<Child>::value;

  explicit split_control(
      S &&source,
      static_reservation *storage =
          nullptr) noexcept(nothrow_routed_sender<S, split_env<Static>>)
      : storage(storage),
        child(execution::connect(
            std::forward<S>(source),
            Input{this, &Input::template routes_for<split_control, true>})) {}

  split_env<Static> input_env() const noexcept {
    if constexpr (Static) {
      return {{stop.get_token()}, {storage}};
    } else {
      return {stop.get_token()};
    }
  }

  bool completed() const noexcept {
    return ready.load(std::memory_order_acquire);
  }

  void request_stop() noexcept {
    [[maybe_unused]] auto active = this->pin();
    stop.request_stop();
  }

  void subscribe(split_waiter &waiter) noexcept {
    [[maybe_unused]] auto active = this->pin();
    bool first = false;
    {
      const std::lock_guard lock(mutex);
      if (!ready.load(std::memory_order_relaxed)) {
        first = waiting == nullptr;
        waiter.next = waiting;
        waiting = &waiter;
        if (!first) {
          return;
        }
      }
    }

    if (first) {
      if (stop.stop_requested()) {
        publish(); // The initial cached packet is stopped.
      } else {
        execution::start(child);
      }
    } else {
      waiter.notify(waiter);
    }
  }

  template <class Channel, class... Args>
  void complete(Args &&...args) noexcept {
    [[maybe_unused]] auto active = this->pin();

    using Case = split_case<Channel(Args && ...)>;

    auto capture = [&]() noexcept(Case::nothrow) {
      result.template emplace<typename Case::packet>(
          Channel{}, std::forward<Args>(args)...);
    };
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    if constexpr (!Case::nothrow) {
      try {
        capture();
      } catch (...) {
        result.template emplace<std::tuple<set_error_t, std::exception_ptr>>(
            set_error_t{}, std::current_exception());
      }
    } else
#endif
    {
      capture();
    }

    publish();
  }

  template <class R> void deliver(R &receiver) const noexcept {
    std::visit(
        [&receiver](const auto &packet) noexcept {
          std::apply(
              [&receiver](auto channel, const auto &...payloads) noexcept {
                channel(std::move(receiver), payloads...);
              },
              packet);
        },
        result);
  }

private:
  void publish() noexcept {
    split_waiter *pending;
    {
      const std::lock_guard lock(mutex);
      pending = std::exchange(waiting, nullptr);
      ready.store(true, std::memory_order_release);
    }

    while (pending) {
      auto *next = pending->next;
      pending->notify(*pending);
      pending = next;
    }
  }

  inplace_stop_source stop;
  static_reservation *storage;
  std::mutex mutex;
  std::atomic<bool> ready{false};
  split_waiter *waiting = nullptr;
  typename Plan::Packets result;
  Child child;
};

template <class State> struct stop_split_source {
  State *state;
  void operator()() const noexcept { state->request_stop(); }
};

template <class R>
using receiver_stop_token =
    decltype(get_stop_token(execution::get_env(std::declval<R &>())));

template <class State, class R>
using split_callback =
    stop_callback_for_t<receiver_stop_token<R>, stop_split_source<State>>;

template <class State, class R> class split_operation : private split_waiter {
public:
  using operation_state_concept = operation_state_t;

  template <class Receiver>
  split_operation(
      const typename State::Reference &state,
      Receiver
          &&receiver) noexcept(std::is_nothrow_constructible_v<R, Receiver>)
      : split_waiter{[](split_waiter &waiter) noexcept {
          static_cast<split_operation &>(waiter).deliver();
        }},
        state_(state), receiver_(std::forward<Receiver>(receiver)) {}

  split_operation(split_operation &&) = delete;

  void start() & noexcept {
    auto state = state_;
    if (state->completed()) {
      deliver();
      return;
    }

    callback_.emplace(get_stop_token(execution::get_env(receiver_)),
                      stop_split_source<State>{state.operator->()});
    state->subscribe(*this);
  }

private:
  void deliver() noexcept {
    auto state = state_;
    callback_.reset();
    state->deliver(receiver_);
  }

  typename State::Reference state_;
  R receiver_;
  std::optional<split_callback<State, R>> callback_;
};

template <class State> struct split_sender {
  using sender_concept = sender_t;
  using completion_signatures = typename State::Plan::Signatures;

  typename State::Reference state;

  template <receiver_of<completion_signatures> R>
    requires std::is_nothrow_constructible_v<split_callback<State, R>,
                                             receiver_stop_token<R>,
                                             stop_split_source<State>> &&
             std::destructible<split_callback<State, R>> &&
             (execution_exceptions ||
              std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>)
  auto connect(R &&receiver) const
      noexcept(std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R>) {
    return split_operation<State, std::remove_cvref_t<R>>(
        state, std::forward<R>(receiver));
  }
};

} // namespace detail

struct split_t : sender_adaptor_closure<split_t> {
  template <sender S, class Tag = split_t>
    requires detail::execution_exceptions && detail::sender_capture<S> &&
             sender_in<S, detail::split_env<false>> && requires {
               requires(!std::same_as<
                        detail::early_inline_sender_t<Tag, S, empty_env>,
                        decltype(detail::make_sender(Tag{}, empty_env{},
                                                     std::declval<S>()))>);
             }
  auto operator()(S &&source) const
      noexcept(noexcept(detail::make_inline_adaptor<split_t>(
          std::forward<S>(source), empty_env{}))) {
    return detail::make_inline_adaptor<split_t>(std::forward<S>(source),
                                                empty_env{});
  }

  template <class S>
    requires std::same_as<tag_of_t<S>, split_t> &&
             detail::splittable<detail::sender_part_t<S, 2>, false>
  static auto transform_sender(S &&source) {
    using State = detail::split_control<detail::sender_part_t<S, 2>, false>;

    return detail::split_sender<State>{
        std::make_shared<State>(std::forward<S>(source).template get<2>())};
  }
};

inline constexpr split_t split{};

} // namespace sched_flow::execution

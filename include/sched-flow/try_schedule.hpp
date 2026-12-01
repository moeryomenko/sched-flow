#pragma once

#include <atomic>
#include <concepts>
#include <type_traits>
#include <utility>

#include <sched-flow/execution.hpp>

namespace sched_flow::execution {

struct try_scheduler_t {};
struct would_block_t {};

struct try_schedule_t {
  template <class Sch>
    requires requires(Sch &&scheduler) {
      { std::forward<Sch>(scheduler).try_schedule() } -> sender;
    }
  constexpr decltype(auto) operator()(Sch &&scheduler) const
      noexcept(noexcept(std::forward<Sch>(scheduler).try_schedule())) {
    return std::forward<Sch>(scheduler).try_schedule();
  }
};

inline constexpr try_schedule_t try_schedule{};

template <class Sch>
concept try_scheduler =
    std::derived_from<typename std::remove_cvref_t<Sch>::try_scheduler_concept,
                      try_scheduler_t> &&
    scheduler<Sch> && requires(Sch &&sch) {
      { try_schedule(std::forward<Sch>(sch)) } -> sender;
      {
        get_completion_scheduler<set_value_t>(
            get_env(try_schedule(std::forward<Sch>(sch))))
      } -> std::same_as<std::remove_cvref_t<Sch>>;
    };

enum class signal_schedule_result : unsigned char {
  pending,
  value,
  would_block
};

class signal_schedule_receiver {
public:
  using receiver_concept = receiver_t;

  explicit signal_schedule_receiver(
      std::atomic<signal_schedule_result> &result) noexcept
      : result_(&result) {}

  constexpr empty_env get_env() const noexcept { return {}; }
  void set_value() && noexcept {
    result_->store(signal_schedule_result::value, std::memory_order_release);
  }
  void set_error(would_block_t) && noexcept {
    result_->store(signal_schedule_result::would_block,
                   std::memory_order_release);
  }

private:
  std::atomic<signal_schedule_result> *result_;
};

class signal_scheduler;

namespace detail {
template <bool Bounded> class signal_schedule_sender;

class signal_schedule_operation {
public:
  using operation_state_concept = operation_state_t;
  signal_schedule_operation(const signal_schedule_operation &) = delete;
  signal_schedule_operation &
  operator=(const signal_schedule_operation &) = delete;

  void start() noexcept;

private:
  template <bool> friend class signal_schedule_sender;

  signal_schedule_operation(std::atomic<bool> *credit,
                            signal_schedule_receiver receiver) noexcept
      : credit_(credit), receiver_(receiver) {}

  std::atomic<bool> *credit_;
  signal_schedule_receiver receiver_;
};
} // namespace detail

class signal_schedule_slot {
public:
  signal_schedule_slot() noexcept = default;
  signal_schedule_slot(const signal_schedule_slot &) = delete;
  signal_schedule_slot &operator=(const signal_schedule_slot &) = delete;

  signal_scheduler get_scheduler() noexcept;

  void rearm() noexcept { credit_.store(true, std::memory_order_relaxed); }

private:
  friend class signal_scheduler;
  std::atomic<bool> credit_{true};
};

class signal_scheduler {
public:
  using scheduler_concept = scheduler_t;
  using try_scheduler_concept = try_scheduler_t;

  auto schedule() const noexcept -> detail::signal_schedule_sender<false>;
  auto try_schedule() const noexcept -> detail::signal_schedule_sender<true>;

  bool operator==(const signal_scheduler &) const noexcept = default;

private:
  friend class signal_schedule_slot;
  template <bool> friend class detail::signal_schedule_sender;

  explicit signal_scheduler(signal_schedule_slot &slot) noexcept
      : slot_(&slot) {}

  signal_schedule_slot *slot_;
};

namespace detail {
template <bool Bounded> class signal_schedule_sender {
  struct attributes {
    signal_scheduler scheduler;
    signal_scheduler
    query(get_completion_scheduler_t<set_value_t>) const noexcept {
      return scheduler;
    }
  };

public:
  using sender_concept = sender_t;
  using completion_signatures =
      std::conditional_t<Bounded,
                         execution::completion_signatures<
                             set_value_t(), set_error_t(would_block_t)>,
                         execution::completion_signatures<set_value_t()>>;

  attributes get_env() const noexcept { return {scheduler_}; }

  template <class R>
    requires std::same_as<std::remove_cvref_t<R>, signal_schedule_receiver> &&
             std::constructible_from<signal_schedule_receiver, R>
  auto connect(R &&receiver) const noexcept -> signal_schedule_operation {
    return signal_schedule_operation{credit_, std::forward<R>(receiver)};
  }

private:
  friend class execution::signal_scheduler;

  signal_schedule_sender(signal_scheduler scheduler,
                         std::atomic<bool> *credit) noexcept
      : scheduler_(scheduler), credit_(credit) {}

  signal_scheduler scheduler_;
  std::atomic<bool> *credit_;
};
} // namespace detail

inline signal_scheduler signal_schedule_slot::get_scheduler() noexcept {
  return signal_scheduler{*this};
}

inline auto signal_scheduler::schedule() const noexcept
    -> detail::signal_schedule_sender<false> {
  return {*this, nullptr};
}

inline auto signal_scheduler::try_schedule() const noexcept
    -> detail::signal_schedule_sender<true> {
  return {*this, &slot_->credit_};
}

} // namespace sched_flow::execution

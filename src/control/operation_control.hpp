#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <optional>
#include <utility>

namespace sched_flow::control {

enum class admission : std::uint8_t { accepted, sealed, full, contended };
enum class progress : std::uint8_t { drain, finalizer };

// Private CPU/provider protocol; see README.md for storage and dispatch rules.
class operation_control {
public:
  struct notification {
    void *context;
    void (*signal)(void *, progress) noexcept;
  };

  struct completion {
    void *context;
    void (*call)(void *) noexcept;
  };

  static constexpr unsigned max_capacity = (1U << 14U) - 1U;

  class work_ref {
  public:
    work_ref(work_ref &&other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)) {}
    ~work_ref() {
      if (owner_ != nullptr)
        owner_->retire(work_unit);
    }

    // Called at the commit point under the CPU admission gate. A no-change
    // RMW orders the commit against seal() on this same control word.
    [[nodiscard]] bool try_authorize_segment() const noexcept {
      return owner_ != nullptr &&
             (owner_->state_.fetch_or(0, std::memory_order_acq_rel) &
              seal_flag) == 0;
    }

  private:
    friend class operation_control;
    explicit work_ref(operation_control &owner) noexcept : owner_(&owner) {}
    operation_control *owner_;
  };

  class publisher {
  public:
    publisher(publisher &&other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)), status_(other.status_),
          work_taken_(other.work_taken_) {}

    ~publisher() { std::move(*this).retire(); }

    [[nodiscard]] admission status() const noexcept { return status_; }

    [[nodiscard]] work_ref take_work() noexcept {
      if (owner_ == nullptr || work_taken_)
        std::terminate();

      work_taken_ = true;

      return work_ref{*owner_};
    }

    void retire() && noexcept {
      if (auto *owner = std::exchange(owner_, nullptr))
        owner->retire(publisher_unit + (work_taken_ ? 0U : work_unit));
    }

  private:
    friend class operation_control;
    explicit publisher(admission status,
                       operation_control *owner = nullptr) noexcept
        : owner_(owner), status_(status) {}

    operation_control *owner_;
    admission status_;
    bool work_taken_{};
  };

  class drain_ref {
  public:
    drain_ref(drain_ref &&other) noexcept
        : owner_(std::exchange(other.owner_, nullptr)) {}
    ~drain_ref() {
      if (owner_ != nullptr)
        std::terminate();
    }

    void complete() && noexcept {
      auto *owner = std::exchange(owner_, nullptr);
      if (owner == nullptr)
        std::terminate();

      owner->record_flag(cleanup_flag);
    }

  private:
    friend class operation_control;
    explicit drain_ref(operation_control &owner) noexcept : owner_(&owner) {}
    operation_control *owner_;
  };

  class finalizer {
  public:
    finalizer(finalizer &&other) noexcept
        : action_(std::exchange(other.action_, completion{})) {}

    ~finalizer() {
      if (action_.call != nullptr)
        std::terminate();
    }

    void deliver() && noexcept {
      const auto action = std::exchange(action_, completion{});

      if (action.call == nullptr)
        std::terminate();

      action.call(action.context);
    }

  private:
    friend class operation_control;
    explicit finalizer(completion action) noexcept : action_(action) {}
    completion action_;
  };

  operation_control(notification wake, completion terminal,
                    unsigned capacity = max_capacity) noexcept
      : wake_(wake), terminal_(terminal), capacity_(capacity) {
    if (wake.signal == nullptr || terminal.call == nullptr ||
        capacity > max_capacity)
      std::terminate();
  }

  [[nodiscard]] publisher try_publish() noexcept {
    auto current = state_.load(std::memory_order_relaxed);
    if ((current & seal_flag) != 0)
      return publisher{admission::sealed};
    if ((current & work_mask) == capacity_ ||
        ((current & publisher_mask) >> 14U) == capacity_)
      return publisher{admission::full};
    if (!state_.compare_exchange_strong(
            current, current + publisher_unit + work_unit,
            std::memory_order_acq_rel, std::memory_order_relaxed))
      return publisher{admission::contended};

    return publisher{admission::accepted, this};
  }

  void seal() noexcept { record_flag(seal_flag); }

  [[nodiscard]] std::optional<drain_ref> try_take_drain() noexcept {
    const auto current = state_.load(std::memory_order_acquire);
    if (!drain_ready(current) || (current & drain_taken_flag) != 0)
      return std::nullopt;
    // Once ready, later work retirement cannot invalidate the predicate.
    // An unconditional flag RMW cannot lose the sole wake to contention.
    const auto previous =
        state_.fetch_or(drain_taken_flag, std::memory_order_acq_rel);
    if ((previous & drain_taken_flag) != 0)
      return std::nullopt;

    return drain_ref{*this};
  }

  [[nodiscard]] std::optional<finalizer> try_take_finalizer() noexcept {
    const auto current = state_.load(std::memory_order_acquire);
    if (!finalizer_ready(current) || (current & finalizer_taken_flag) != 0)
      return std::nullopt;

    const auto previous =
        state_.fetch_or(finalizer_taken_flag, std::memory_order_acq_rel);
    if ((previous & finalizer_taken_flag) != 0)
      return std::nullopt;

    return finalizer{terminal_};
  }

private:
  using word = std::uint32_t;
  static_assert(std::atomic<word>::is_always_lock_free);

  static constexpr word work_unit = 1U;
  static constexpr word publisher_unit = 1U << 14U;
  static constexpr word work_mask = max_capacity;
  static constexpr word publisher_mask = work_mask << 14U;
  static constexpr word seal_flag = 1U << 28U;
  static constexpr word drain_taken_flag = 1U << 29U;
  static constexpr word cleanup_flag = 1U << 30U;
  static constexpr word finalizer_taken_flag = 1U << 31U;

  [[nodiscard]] static bool drain_ready(word state) noexcept {
    return (state & (seal_flag | publisher_mask)) == seal_flag;
  }

  [[nodiscard]] static bool finalizer_ready(word state) noexcept {
    return (state & (seal_flag | cleanup_flag | publisher_mask | work_mask)) ==
           (seal_flag | cleanup_flag);
  }

  void retire(word amount) noexcept {
    const auto wake = wake_;

    const auto previous = state_.fetch_sub(amount, std::memory_order_acq_rel);
    announce(wake, previous, previous - amount);
  }

  void record_flag(word flag) noexcept {
    const auto wake = wake_;

    const auto previous = state_.fetch_or(flag, std::memory_order_acq_rel);
    announce(wake, previous, previous | flag);
  }

  static void announce(notification wake, word previous, word next) noexcept {
    // Both readiness predicates are monotonic. Only the changing RMW
    // publishes each event, even when notifications are delayed.
    // A finalizer can reclaim the control as soon as the RMW is visible.
    // Only the detached notification and its independently-lived context
    // may be used here.
    if (drain_ready(next) && !drain_ready(previous))
      wake.signal(wake.context, progress::drain);
    if (finalizer_ready(next) && !finalizer_ready(previous))
      wake.signal(wake.context, progress::finalizer);
  }

  const notification wake_;
  const completion terminal_;
  const word capacity_;
  std::atomic<word> state_{};
};

} // namespace sched_flow::control

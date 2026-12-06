#pragma once

#include <atomic>
#include <cstdint>
#include <utility>

namespace sched_flow::io::uring {

// An acquired count remains live until its caller or the owner retires it.
class publication_gate {
public:
  static constexpr std::uint32_t max_capacity = (1U << 31U) - 1U;

  explicit publication_gate(std::uint32_t capacity) noexcept
      : capacity_{capacity} {}

  [[nodiscard]] bool try_acquire() noexcept {
    auto state = state_.load(std::memory_order_relaxed);
    while (state < capacity_) {
      if (state_.compare_exchange_weak(state, state + 1,
                                       std::memory_order_acquire,
                                       std::memory_order_relaxed)) {
        return true;
      }
    }

    return false;
  }

  void release() noexcept { state_.fetch_sub(1, std::memory_order_release); }
  void seal() noexcept { state_.fetch_or(sealed, std::memory_order_acq_rel); }
  [[nodiscard]] bool is_sealed() const noexcept {
    return (state_.load(std::memory_order_acquire) & sealed) != 0;
  }
  // Requires an already counted obligation; this only orders its next
  // commitment against seal().
  [[nodiscard]] bool authorize() noexcept {
    return (state_.fetch_or(0, std::memory_order_acq_rel) & sealed) == 0;
  }
  [[nodiscard]] bool drained() const noexcept {
    return state_.load(std::memory_order_acquire) == sealed;
  }
  [[nodiscard]] bool empty() const noexcept {
    return state_.load(std::memory_order_acquire) == 0;
  }

private:
  static constexpr std::uint32_t sealed = max_capacity + 1U;
  std::atomic<std::uint32_t> state_{0};
  const std::uint32_t capacity_;
};

class command {
public:
  command(void (*adopt)(void *) noexcept, void *context) noexcept
      : adopt_{adopt}, context_{context} {}

  command(const command &) = delete;
  command &operator=(const command &) = delete;

private:
  friend class mailbox;
  void (*const adopt_)(void *) noexcept;
  void *const context_;
  command *next_ = nullptr;
};

class mailbox {
public:
  explicit mailbox(std::uint32_t capacity) noexcept : gate_{capacity} {}

  [[nodiscard]] bool reserve() noexcept { return gate_.try_acquire(); }

  // Requires a reservation and a fully initialized, exclusively held record.
  void publish(command &record) noexcept {
    auto *head = incoming_.load(std::memory_order_relaxed);
    do {
      record.next_ = head;
    } while (!incoming_.compare_exchange_weak(
        head, &record, std::memory_order_release, std::memory_order_relaxed));
    // The owner may already have retired the record.
  }

  void seal() noexcept { gate_.seal(); }
  [[nodiscard]] bool drained() const noexcept { return gate_.drained(); }

  [[nodiscard]] bool pending() const noexcept {
    return reversing_ || ready_ || incoming_.load(std::memory_order_acquire);
  }

  // One bounded unit: reverse one link or adopt one ordered record.
  [[nodiscard]] bool service_one() noexcept {
    if (!reversing_ && !ready_) {
      reversing_ = incoming_.exchange(nullptr, std::memory_order_acquire);
    }
    if (reversing_) {
      auto *record = reversing_;
      reversing_ = record->next_;
      record->next_ = std::exchange(ready_, record);

      return true;
    }

    if (!ready_) {
      return false;
    }

    auto *record = ready_;
    ready_ = record->next_;
    const auto adopt = record->adopt_;
    auto *const context = record->context_;

    gate_.release();

    adopt(context);

    return true;
  }

private:
  publication_gate gate_;
  std::atomic<command *> incoming_{nullptr};
  command *reversing_ = nullptr;
  command *ready_ = nullptr;
};

// This marker supplements the persistent notifier; it never suppresses a write.
class park_notification {
public:
  void publish() noexcept { pending_.fetch_or(1, std::memory_order_release); }

  // Use before draining and in the final park recheck. Acquiring here observes
  // work published before the marker, even when its write is drained.
  [[nodiscard]] bool take() noexcept {
    return pending_.exchange(0, std::memory_order_acq_rel) != 0;
  }

private:
  std::atomic<unsigned> pending_{0};
};

enum class phase : std::uint8_t {
  control,
  commands,
  cq,
  deadlines,
  returns,
  admission,
  submit,
  getevents,
  delivery
};

struct phase_budgets {
  unsigned control = 16;
  unsigned commands = 32;
  unsigned cq = 32;
  unsigned deadlines = 16;
  unsigned returns = 16;
  unsigned admission = 16;
  unsigned delivery = 16;

  [[nodiscard]] bool valid() const noexcept {
    return control && commands && cq && deadlines && returns && admission &&
           delivery;
  }
};

template <typename Service>
void run_cycle(const phase_budgets &budgets, Service service_one) noexcept {
  const auto serve = [&](phase current, unsigned budget) {
    for (unsigned i = 0; i != budget && service_one(current); ++i) {
    }
  };
  serve(phase::control, budgets.control);
  serve(phase::commands, budgets.commands);
  serve(phase::cq, budgets.cq);
  serve(phase::deadlines, budgets.deadlines);
  serve(phase::returns, budgets.returns);
  serve(phase::admission, budgets.admission);
  serve(phase::submit, 1);
  serve(phase::getevents, 1);
  serve(phase::delivery, budgets.delivery);
}

} // namespace sched_flow::io::uring

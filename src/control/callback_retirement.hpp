#pragma once

#include "operation_control.hpp"

#include <sched-flow/stop_token.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>

namespace sched_flow::control {

// Only a bounded runtime flag publication/wake belongs in this thunk.
struct stop_notification {
  void *context;
  void (*signal)(void *) noexcept;

  void operator()() const noexcept { signal(context); }
};

// Private service with fixed storage and a lane independent of CPU and
// management work. See README.md for lifetime and shutdown requirements.
template <std::size_t Bytes, std::size_t Alignment>
class callback_retirement_service {
  static_assert(Bytes > 0);
  static_assert(std::atomic<unsigned>::is_always_lock_free);

  enum : std::uint8_t { free, reserved, queued };
  static constexpr unsigned pending = 1U;
  static constexpr unsigned stopping = 2U;

  struct slot {
    std::atomic<unsigned> state{free};
    alignas(Alignment) std::byte storage[Bytes];
    void *callback{};
    void (*destroy)(void *) noexcept {};
    std::optional<operation_control::drain_ref> acknowledgement;
  };

public:
  struct static_backing {
    slot record{};
  };

  class reservation {
  public:
    reservation(reservation &&other) noexcept
        : service_(other.service_), slot_(std::exchange(other.slot_, nullptr)) {
    }

    // The operation provides stable typed storage up to acknowledgement.
    // The lane still owns destruction and the same reserved drain handshake.
    void register_external(void *callback,
                           void (*destroy)(void *) noexcept) noexcept {
      if (slot_ == nullptr || slot_->destroy != nullptr || !callback ||
          !destroy)
        std::terminate();

      slot_->callback = callback;
      slot_->destroy = destroy;
    }

    ~reservation() {
      if (slot_ == nullptr)
        return;
      if (slot_->destroy != nullptr)
        std::terminate(); // A live callback must take the reserved path.
      slot_->state.store(free, std::memory_order_release);
    }

    template <stoppable_token Token>
    void register_callback(const Token &token, stop_notification notification) {
      using callback_type = stop_callback_for_t<Token, stop_notification>;

      static_assert(sizeof(callback_type) <= Bytes);

      static_assert(alignof(callback_type) <= Alignment);

      static_assert(std::is_nothrow_destructible_v<callback_type>);

      if (slot_ == nullptr || slot_->destroy != nullptr ||
          notification.signal == nullptr)
        std::terminate();
      // Registration can invoke notification inline. The caller must have
      // initialized all stop-visible state before calling this function.
      slot_->callback =
          std::construct_at(reinterpret_cast<callback_type *>(slot_->storage),
                            token, notification);
      slot_->destroy = +[](void *callback) noexcept {
        std::destroy_at(static_cast<callback_type *>(callback));
      };
    }

    void retire(operation_control::drain_ref &&drain) && noexcept {
      auto *service = service_;
      auto *record = std::exchange(slot_, nullptr);
      if (record == nullptr || record->destroy == nullptr)
        std::terminate();

      record->acknowledgement.emplace(std::move(drain));
      record->state.store(queued, std::memory_order_release);
      // The worker can acknowledge immediately; the notification tail does
      // not access the reservation or the operation that may contain it.
      service->post(pending);
    }

  private:
    friend class callback_retirement_service;
    reservation(callback_retirement_service &service, slot &record) noexcept
        : service_(&service), slot_(&record) {}

    callback_retirement_service *service_;
    slot *slot_;
  };

  explicit callback_retirement_service(std::size_t capacity)
      : owned_(std::make_unique<slot[]>(capacity)),
        slots_(owned_.get(), capacity), worker_([this] { run(); }) {}

  explicit callback_retirement_service(static_backing &backing) noexcept
      : slots_(&backing.record, 1) {}

  ~callback_retirement_service() {
    if (worker_.joinable()) {
      post(stopping);
      worker_.join();
    }
    for (auto &record : slots_) {
      if (record.state.load(std::memory_order_relaxed) != free)
        std::terminate();
    }
  }

  [[nodiscard]] std::optional<reservation> try_reserve() noexcept {
    for (auto &record : slots_) {
      unsigned expected = free;
      if (record.state.compare_exchange_strong(expected, reserved,
                                               std::memory_order_acquire,
                                               std::memory_order_relaxed))
        return reservation{*this, record};
    }

    return std::nullopt;
  }

  // One independent observation of queued destruction. The acknowledgement
  // can still be in progress after drive_one frees the slot.
  [[nodiscard]] bool has_queued_destruction() const noexcept {
    for (auto const &record : slots_) {
      if (record.state.load(std::memory_order_acquire) == queued)
        return true;
    }

    return false;
  }

  // Exactly one driver, independent of the protected execution agent.
  [[nodiscard]] bool drive_one() noexcept {
    for (auto &record : slots_) {
      if (record.state.load(std::memory_order_acquire) != queued)
        continue;
      record.destroy(record.callback);
      record.destroy = nullptr;
      record.callback = nullptr;
      if (!record.acknowledgement)
        std::terminate();

      auto acknowledgement = std::move(*record.acknowledgement);
      record.acknowledgement.reset();
      record.state.store(free, std::memory_order_release);
      std::move(acknowledgement).complete();

      return true;
    }

    return false;
  }

  // The externally owned lane calls this only after an idle drive. A
  // publication or shutdown signal before the wait is retained in wake_.
  void wait_for_work() noexcept { static_cast<void>(await_wake()); }

  void wake_driver() noexcept { post(pending); }

private:
  void post(unsigned event) noexcept {
    // RMWs coalesce wakes while preserving publication from multiple posters.
    wake_.fetch_or(event, std::memory_order_release);
    wake_.notify_one();
  }

  unsigned await_wake() noexcept {
    wake_.wait(0, std::memory_order_relaxed);
    return wake_.exchange(0, std::memory_order_acquire);
  }

  void run() noexcept {
    for (;;) {
      if ((await_wake() & stopping) != 0)
        return;
      while (drive_one()) {
      }
    }
  }

  const std::unique_ptr<slot[]> owned_;
  const std::span<slot> slots_;
  std::atomic<unsigned> wake_{};
  std::jthread worker_;
};

} // namespace sched_flow::control

#pragma once

#include "native.hpp"

#include <array>
#include <atomic>
#include <latch>
#include <thread>

namespace sched_flow::io::uring::poll {

// Each bridge slot has one writer and is reused only after the opposing
// owner publishes its read position. All resources are fixed at startup.
template <typename Item, std::size_t Capacity> class issuer_bridge {
public:
  bool push(Item const &item) noexcept {
    const auto write = write_.load(std::memory_order_relaxed);
    if (write - read_.load(std::memory_order_acquire) == Capacity)
      return false;

    slots_[write % Capacity] = item;
    write_.store(write + 1, std::memory_order_release);

    return true;
  }

  bool pop(Item &item) noexcept {
    const auto read = read_.load(std::memory_order_relaxed);
    if (read == write_.load(std::memory_order_acquire))
      return false;

    item = slots_[read % Capacity];
    read_.store(read + 1, std::memory_order_release);

    return true;
  }

  bool pending() const noexcept {
    return read_.load(std::memory_order_acquire) !=
           write_.load(std::memory_order_acquire);
  }

private:
  std::array<Item, Capacity> slots_{};
  std::atomic<std::size_t> write_{};
  std::atomic<std::size_t> read_{};
};

class batch_issuer {
public:
  struct completion {
    std::uint64_t id;
    unsigned flags;
    int result;
  };
  static constexpr unsigned bridge_entries = 64;

  batch_issuer(void (*notify_owner)(void *) noexcept, void *owner,
               linux_uring::minimum_wait_batch batch) noexcept;
  ~batch_issuer();
  int start(linux_uring::polling_capabilities &) noexcept;

  // Only the FILE owner produces commands and consumes results.
  std::optional<std::uint64_t> commit(io_uring_sqe const &) noexcept;
  bool published(std::uint64_t ticket) const noexcept;
  // Replace the earliest ticket that can unblock cancellation; zero clears it.
  bool await_publication(std::uint64_t ticket) noexcept;
  bool consume(completion &entry) noexcept { return completions_.pop(entry); }
  bool completions_pending() const noexcept { return completions_.pending(); }
  void flush() noexcept;

  // The caller's bounded turn grants at most one batch park. A remote
  // publication revokes the grant, including if it races the park handshake.
  void begin_turn() noexcept;
  void permit(clock::time_point deadline) noexcept;
  void inhibit() noexcept;

private:
  struct request {
    std::array<std::byte, sizeof(io_uring_sqe)> sqe;
    std::uint64_t ticket;
  };

  enum wake_flag : unsigned { work = 1, grant = 2, signalled = 4 };
  void run() noexcept;
  void signal(wake_flag cause) noexcept;

  void (*const notify_owner_)(void *) noexcept;
  void *const owner_;
  const linux_uring::minimum_wait_batch batch_;
  int notifier_ = -1;
  std::thread thread_;
  std::latch ready_{1};
  int startup_error_{};
  unsigned sq_entries_{};
  unsigned cq_entries_{};
  issuer_bridge<request, bridge_entries> requests_;
  issuer_bridge<completion, bridge_entries> completions_;
  std::atomic<std::uint64_t> consumed_{};
  std::atomic<std::uint64_t> ack_interest_{};
  std::uint64_t owner_ack_interest_{};
  std::atomic<std::uint64_t> ready_ticket_{};
  std::uint64_t issued_{};
  bool flush_pending_{};
  std::atomic<bool> closing_{};
  std::atomic<unsigned> wake_{};

  static constexpr std::uint64_t selecting = 1, permitted = 2, waiting = 4;
  static constexpr std::uint64_t grant_mask = selecting | permitted;
  std::uint64_t owner_epoch_{};
  std::atomic<std::uint64_t> permission_{};
  std::atomic<clock::time_point> cutoff_{};
};

} // namespace sched_flow::io::uring::poll

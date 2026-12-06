#pragma once

#include "ring.hpp"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace sched_flow::io::uring {

// Owner-local, embedded in stable logical operation storage.
class send_lifetime {
public:
  [[nodiscard]] bool releases_order(bool transfer_finished) const noexcept {
    return used_ && transfer_finished;
  }
  [[nodiscard]] bool reusable() const noexcept { return requests_ == 0; }

private:
  friend class send_requests;
  unsigned requests_{};
  bool used_{};
};

enum class send_event : std::uint8_t { untracked, transfer, notification };

// Separate from the execution/cancellation slots. A committed suffix can keep
// its identity here after the execution slot has advanced to the next suffix.
class send_requests {
public:
  explicit send_requests(unsigned capacity) : records_(capacity) {}

  [[nodiscard]] bool available() const noexcept {
    return std::ranges::any_of(records_,
                               [](auto const &r) { return !r.lifetime; });
  }

  void track(std::uint64_t id, send_lifetime &lifetime) noexcept {
    const auto slot = std::ranges::find_if(
        records_, [](auto const &r) { return !r.lifetime; });
    if (!id || slot == records_.end())
      control_failure("zero-copy send request accounting");

    *slot = {id, &lifetime, false};
    ++lifetime.requests_;
    lifetime.used_ = true;
  }

  // Only flags and identity govern ownership. Notification res can report
  // usage information; the transfer decoder must never see it.
  send_event observe(client_event event) noexcept {
    const auto slot = std::ranges::find(records_, event.identity, &record::id);
    if (!event.identity || slot == records_.end())
      return send_event::untracked;
    if (event.flags & IORING_CQE_F_NOTIF) {
      if (event.flags != IORING_CQE_F_NOTIF || !slot->needs_notification)
        control_failure("unexpected zero-copy send notification",
                        static_cast<int>(event.flags));
      retire(*slot);

      return send_event::notification;
    }
    if (slot->needs_notification || (event.flags & ~IORING_CQE_F_MORE))
      control_failure("unexpected zero-copy send result flags",
                      static_cast<int>(event.flags));
    if (event.flags & IORING_CQE_F_MORE)
      slot->needs_notification = true;
    else
      retire(*slot);
    return send_event::transfer;
  }

private:
  struct record {
    std::uint64_t id{};
    send_lifetime *lifetime{};
    bool needs_notification{};
  };

  static void retire(record &slot) noexcept {
    --slot.lifetime->requests_;
    slot = {};
  }

  std::vector<record> records_;
};

} // namespace sched_flow::io::uring

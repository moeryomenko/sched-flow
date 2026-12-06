#pragma once

#include <liburing.h>

#include <array>
#include <cerrno>
#include <optional>

namespace sched_flow::io::uring::direct_accept {

inline constexpr unsigned slots = 2;

struct event {
  int result;
  unsigned flags;
};

// An exclusive allocation range. Even after an ACK, wait for the target
// final before removing *any* slot. Reuse requires every direct close CQE.
class batch {
public:
  [[nodiscard]] bool target(event completed) noexcept {
    const auto [result, flags] = completed;
    // On the qualified tuple ACCEPT can report queued connections with
    // SOCK_NONEMPTY. Only F_MORE determines target lifetime.
    constexpr unsigned accept_flags =
        IORING_CQE_F_MORE | IORING_CQE_F_SOCK_NONEMPTY;
    if (final_ || (flags & ~accept_flags))
      return false;
    if (result >= 0) {
      const auto slot = static_cast<unsigned>(result);
      if (slot >= slots || seen_[slot])
        return false;

      seen_[slot] = true;
      order_[count_++] = slot;
    } else {
      if (flags & IORING_CQE_F_MORE)
        return false;
      error_ = -result;
    }
    final_ = !(flags & IORING_CQE_F_MORE);
    return true;
  }

  [[nodiscard]] bool cancel_started() noexcept {
    if (final_ || cancelling_)
      return false;

    cancelling_ = true;
    cancel_pending_ = true;

    return true;
  }

  [[nodiscard]] bool cancel_done(event completed) noexcept {
    const auto [result, flags] = completed;
    if (!cancel_pending_ || flags ||
        (result != 0 && result != -EALREADY && result != -ENOENT))
      return false;
    cancel_pending_ = false;

    return true;
  }

  [[nodiscard]] auto next_slot() const noexcept -> std::optional<unsigned> {
    if (final_ && !cancel_pending_ && closed_ != count_)
      return order_[closed_];

    return std::nullopt;
  }

  [[nodiscard]] bool closed(unsigned slot) noexcept {
    if (next_slot() != slot)
      return false;

    ++closed_;

    return true;
  }

  [[nodiscard]] bool reusable() const noexcept {
    return final_ && !cancel_pending_ && closed_ == count_;
  }

  [[nodiscard]] bool has_connection() const noexcept { return count_ != 0; }
  [[nodiscard]] int error() const noexcept { return error_; }

private:
  std::array<unsigned, slots> order_{};
  std::array<bool, slots> seen_{};
  unsigned count_{};
  unsigned closed_{};
  int error_{};
  bool final_{};
  bool cancelling_{};
  bool cancel_pending_{};
};

inline void prepare(io_uring_sqe &sqe, int listener) noexcept {
  // Shared address storage cannot identify an individual shot. CLOEXEC is
  // set by FIXED_FD_INSTALL when promoting to a process descriptor.
  io_uring_prep_multishot_accept_direct(&sqe, listener, nullptr, nullptr,
                                        SOCK_NONBLOCK);
}

[[nodiscard]] bool probe(io_uring &ring) noexcept;

} // namespace sched_flow::io::uring::direct_accept

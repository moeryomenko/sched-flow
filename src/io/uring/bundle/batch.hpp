#pragma once

#include "ring.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace sched_flow::io::uring {

inline constexpr unsigned receive_bundle_entries = 2;
inline constexpr unsigned send_bundle_entries = 4;

enum class bundle_direction : std::uint8_t { receive, send };

struct bundle_buffer {
  std::uint16_t id;
  unsigned capacity;
};

struct bundle_slice {
  std::uint16_t id;
  unsigned position;
  unsigned bytes;

  bool operator==(bundle_slice const &) const noexcept = default;
};

struct bundle_completion {
  std::array<bundle_slice, send_bundle_entries> slices{};
  unsigned size{}; // Includes selected entries with zero payload.
  bool final{};
};

// Exclusive ordinary (non-incremental) group. The snapshot is in publication
// order, starting at the cached head, and never grows while the target is live.
class bundle_batch {
public:
  bundle_batch(bundle_direction direction,
               std::span<bundle_buffer const> publication_order,
               std::uint16_t head) noexcept
      : direction_(direction), head_(head) {
    if (publication_order.empty() || publication_order.size() > ring_size())
      control_failure("invalid bundle extent");
    for (auto entry : publication_order) {
      auto earlier = std::span{offered_}.first(size_);
      if (!entry.capacity || entry.capacity > INT_MAX - total_ ||
          std::ranges::find(earlier, entry.id, &bundle_buffer::id) !=
              earlier.end())
        control_failure("invalid bundle publication");
      total_ += entry.capacity;
      offered_[size_++] = entry;
    }
  }

  // Invalid events leave the cursor untouched. A caller must fail integrity
  // before making their data or memory externally accessible.
  [[nodiscard]] auto observe(client_event event) noexcept
      -> std::optional<bundle_completion> {
    constexpr unsigned id_shift = IORING_CQE_BUFFER_SHIFT;
    constexpr unsigned low_mask = (1U << id_shift) - 1;
    const bool sending = direction_ == bundle_direction::send;
    const bool selected = (event.flags & IORING_CQE_F_BUFFER) != 0;
    const bool more = (event.flags & IORING_CQE_F_MORE) != 0;
    const unsigned id = event.flags >> id_shift;
    const unsigned allowed =
        IORING_CQE_F_BUFFER |
        (sending ? IORING_CQE_F_MORE : IORING_CQE_F_SOCK_NONEMPTY);
    if (final_ || (event.flags & low_mask & ~allowed) ||
        (selected ? consumed_ == size_ || id != offered_[consumed_].id
                  : id != 0 || event.result > 0) ||
        (more && event.result <= 0))
      return std::nullopt;

    bundle_completion decoded{.final = !more};
    auto remaining = event.result > 0 ? static_cast<unsigned>(event.result) : 0;
    auto next = consumed_;
    bool short_last = false;
    if (selected) {
      do {
        const auto entry = offered_[next];
        const unsigned bytes = std::min(remaining, entry.capacity);
        const unsigned position = (head_ + next) % ring_size();
        decoded.slices[decoded.size++] = {entry.id, position, bytes};
        short_last = bytes != entry.capacity;
        remaining -= bytes;
        ++next;
      } while (remaining && next < size_);
    }
    // A continuation past a partially sent entry could transmit later logical
    // sends ahead of that entry's suffix. It cannot be resumed safely.
    if (remaining || (more && (short_last || next == size_)))
      return std::nullopt;
    consumed_ = next;
    confirmed_ += event.result > 0 ? static_cast<unsigned>(event.result) : 0;
    final_ = decoded.final;
    return decoded;
  }

  [[nodiscard]] unsigned consumed() const noexcept { return consumed_; }
  [[nodiscard]] unsigned confirmed() const noexcept { return confirmed_; }
  [[nodiscard]] unsigned total() const noexcept { return total_; }

private:
  [[nodiscard]] unsigned ring_size() const noexcept {
    return direction_ == bundle_direction::send ? send_bundle_entries
                                                : receive_bundle_entries;
  }

  bundle_direction direction_;
  std::uint16_t head_;
  std::array<bundle_buffer, send_bundle_entries> offered_{};
  unsigned size_{};
  unsigned consumed_{};
  unsigned confirmed_{};
  unsigned total_{};
  bool final_{};
};

} // namespace sched_flow::io::uring

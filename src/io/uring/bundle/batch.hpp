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
inline constexpr unsigned send_bundle_leases = 4;
inline constexpr unsigned send_segments_per_lease = 128;
inline constexpr unsigned send_bundle_segments =
    send_bundle_leases * send_segments_per_lease;
inline constexpr unsigned send_segment_minimum = 32;

[[nodiscard]] constexpr unsigned send_segment_extent(unsigned bytes) noexcept {
  return std::max(send_segment_minimum,
                  bytes / send_segments_per_lease +
                      (bytes % send_segments_per_lease != 0));
}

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
  std::array<bundle_slice, receive_bundle_entries> slices{};
  unsigned size{}; // Includes selected entries with zero payload.
  bool final{};
};

// Exclusive ordinary (non-incremental) group. The snapshot is in publication
// order, starting at the cached head, and never grows while the target is live.
template <bool Sending> class bundle_batch {
public:
  bundle_batch(std::span<bundle_buffer const> publication_order,
               std::uint16_t head) noexcept
      : head_(head) {
    if (publication_order.empty() || publication_order.size() > offered_.size())
      control_failure("invalid bundle extent");
    for (auto entry : publication_order) {
      if (!entry.capacity || entry.capacity > INT_MAX - total_)
        control_failure("invalid bundle publication");
      if constexpr (Sending) {
        // The exclusive send table assigns one unique ID per physical slot.
        if (entry.id !=
            static_cast<std::uint16_t>(publication_order.front().id + size_))
          control_failure("invalid send bundle publication order");
      } else {
        const auto earlier = std::span{offered_}.first(size_);
        if (std::ranges::find(earlier, entry.id, &bundle_buffer::id) !=
            earlier.end())
          control_failure("duplicate receive bundle ID");
      }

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
    const bool selected = (event.flags & IORING_CQE_F_BUFFER) != 0;
    const bool more = (event.flags & IORING_CQE_F_MORE) != 0;
    const unsigned id = event.flags >> id_shift;
    const unsigned allowed =
        IORING_CQE_F_BUFFER |
        (Sending ? IORING_CQE_F_MORE : IORING_CQE_F_SOCK_NONEMPTY);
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
        if constexpr (!Sending) {
          const unsigned position = (head_ + next) % receive_bundle_entries;
          decoded.slices[decoded.size] = {entry.id, position, bytes};
        }

        ++decoded.size;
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
  [[nodiscard]] unsigned published() const noexcept { return size_; }

private:
  std::uint16_t head_;
  std::array<bundle_buffer,
             Sending ? send_bundle_segments : receive_bundle_entries>
      offered_{};
  unsigned size_{};
  unsigned consumed_{};
  unsigned confirmed_{};
  unsigned total_{};
  bool final_{};
};

using receive_bundle_batch = bundle_batch<false>;
using send_bundle_batch = bundle_batch<true>;

} // namespace sched_flow::io::uring

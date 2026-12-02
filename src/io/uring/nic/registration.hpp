#pragma once

#include <liburing.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace sched_flow::io::uring::nic {

struct registered_receive_queue {
  std::uint32_t id;
  std::size_t chunk_size;
  std::uint64_t area_token;
  std::uint32_t const *head;
  std::uint32_t *tail;
  std::span<io_uring_zcrx_rqe> entries;
};

// Owner-only registration on a dedicated CQE32 ring. Both mappings must be
// disjoint, page-aligned anonymous memory and remain reserved until the
// device/registration release is independently established. Close the ring
// on any failure; a malformed reply can follow a successful registration.
// Errors are positive errno values. There is no device-less fallback.
[[nodiscard]] auto
register_receive_queue(io_uring &ring, std::uint32_t interface_index,
                       std::uint32_t queue, std::span<std::byte> backing,
                       std::span<std::byte> refill,
                       std::uint32_t refill_entries) noexcept
    -> std::expected<registered_receive_queue, int>;

} // namespace sched_flow::io::uring::nic

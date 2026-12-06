#pragma once

#include <liburing.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace sched_flow::io::uring::receive {

// Bound native bursts independently of the smaller delivery reservation.
inline constexpr unsigned incremental_bytes = 64;
inline constexpr std::size_t fragment_limit = 4;

#if defined(IORING_CQE_F_BUF_MORE)
inline constexpr unsigned buffer_more = IORING_CQE_F_BUF_MORE;
inline constexpr unsigned incremental_registration = IOU_PBUF_RING_INC;
#else
inline constexpr unsigned buffer_more = 1U << 4;
inline constexpr unsigned incremental_registration = 0;
#endif

// The only admitted SQE shape: ordinary TCP RECV with buffer selection.
[[nodiscard]] inline bool valid_multishot(io_uring_sqe const &sqe) noexcept {
  return sqe.opcode == IORING_OP_RECV && sqe.flags == IOSQE_BUFFER_SELECT &&
         sqe.addr == 0 && sqe.len == 0 && sqe.msg_flags == 0 &&
         sqe.ioprio == IORING_RECV_MULTISHOT;
}

struct buffer_group {
  std::uint16_t id;
};

inline void prepare_multishot(io_uring_sqe &sqe, int descriptor,
                              buffer_group group) noexcept {
  io_uring_prep_recv_multishot(&sqe, descriptor, nullptr, 0, 0);
  sqe.flags = IOSQE_BUFFER_SELECT;
  sqe.buf_group = group.id;
}

struct completion {
  unsigned flags;
  int result;
};

struct event {
  std::size_t offset;
  std::size_t length;
  bool request_more;
  bool fragment_exhausted;
};

// A publication stays here after the request ends. Only a selected event
// without BUF_MORE, or explicit group unregistration, ends native ownership.
struct publication {
  std::size_t cursor{};
  std::size_t fragments{};
  bool selected{};
  bool released{};

  [[nodiscard]] auto observe(completion cqe, std::uint16_t id,
                             std::size_t capacity, bool multishot,
                             bool incremental) noexcept
      -> std::optional<event> {
    const auto [flags, result] = cqe;
    constexpr unsigned low = (1U << IORING_CQE_BUFFER_SHIFT) - 1;
    constexpr unsigned receive_flags =
        IORING_CQE_F_BUFFER | IORING_CQE_F_SOCK_NONEMPTY;
    const unsigned allowed = receive_flags |
                             (multishot ? IORING_CQE_F_MORE : 0U) |
                             (incremental ? buffer_more : 0U);
    const bool has_buffer = (flags & IORING_CQE_F_BUFFER) != 0;
    const bool continues_buffer = (flags & buffer_more) != 0;
    const auto bid = flags >> IORING_CQE_BUFFER_SHIFT;
    const auto length = result > 0 ? static_cast<std::size_t>(result) : 0;
    if (!capacity || (flags & low & ~allowed) || cursor > capacity ||
        (has_buffer ? bid != id || released : bid || continues_buffer) ||
        (length && (!has_buffer || length > capacity - cursor)) ||
        (continues_buffer && cursor + length == capacity))
      return std::nullopt;

    const auto offset = cursor;

    if (has_buffer) {
      selected = true;
      released = !continues_buffer;
      cursor += length;
    }
    // Charge for the lifetime of the publication, even if a consumer has
    // released an earlier lease. The cursor continues on exhausted events.
    const bool exhausted = length && fragments == fragment_limit;
    if (length && !exhausted)
      ++fragments;
    return event{offset, length, (flags & IORING_CQE_F_MORE) != 0, exhausted};
  }
};

// Runs a bounded, process-owned TCP probe on a temporary ring. The main
// provider has neither published buffers nor accepted a caller's receive yet.
[[nodiscard]] bool probe(bool incremental) noexcept;

} // namespace sched_flow::io::uring::receive

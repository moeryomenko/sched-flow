#include "batch.hpp"

#include "ring.hpp"

#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>

#include <array>

namespace sched_flow::io::uring::direct_accept {
namespace {
struct descriptor {
  int fd = -1;
  ~descriptor() {
    if (fd >= 0)
      static_cast<void>(::close(fd));
  }
};

template <class Prepare>
bool submit(io_uring &ring, unsigned id, Prepare prepare) noexcept {
  auto *sqe = io_uring_get_sqe(&ring);
  if (!sqe)
    return false;

  prepare(*sqe);
  io_uring_sqe_set_data64(sqe, id);

  return io_uring_submit(&ring) == 1;
}

auto take(io_uring &ring) noexcept -> std::optional<client_event> {
  io_uring_cqe *cqe{};

  __kernel_timespec timeout{0, 250'000'000};
  if (io_uring_wait_cqe_timeout(&ring, &cqe, &timeout) != 0)
    return std::nullopt;

  const client_event event{cqe->user_data, cqe->flags, cqe->res};
  io_uring_cqe_seen(&ring, cqe);

  return event;
}
} // namespace

bool probe(io_uring &ring) noexcept {
  const descriptor listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto *local = reinterpret_cast<sockaddr *>(&address);

  socklen_t size = sizeof(address);
  if (listener.fd < 0 || ::bind(listener.fd, local, size) != 0 ||
      ::getsockname(listener.fd, local, &size) != 0 ||
      ::listen(listener.fd, slots) != 0)
    return false;

  std::array<descriptor, slots> peers{};
  for (auto &peer : peers) {
    peer.fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (peer.fd < 0 ||
        (::connect(peer.fd, local, size) != 0 && errno != EINPROGRESS))
      return false;
  }
  constexpr unsigned target = 1, cancel = 2, install = 3, close = 4;
  if (!submit(ring, target, [&](auto &sqe) { prepare(sqe, listener.fd); }))
    return false;

  batch observed;
  for (unsigned i = 0; i != slots; ++i) {
    const auto event = take(ring);
    if (!event || event->identity != target || event->result < 0 ||
        !(event->flags & IORING_CQE_F_MORE) ||
        !observed.target({event->result, event->flags}))
      return false;
  }
  if (!submit(ring, cancel,
              [&](auto &sqe) { io_uring_prep_cancel64(&sqe, target, 0); }) ||
      !observed.cancel_started())
    return false;
  for (unsigned i = 0; i != 2; ++i) {
    const auto event = take(ring);
    if (!event ||
        !(event->identity == target
              ? event->result == -ECANCELED &&
                    observed.target({event->result, event->flags})
              : event->identity == cancel && event->result == 0 &&
                    observed.cancel_done({event->result, event->flags})))
      return false;
  }
  while (const auto slot = observed.next_slot()) {
    if (!submit(ring, install, [&](auto &sqe) {
          io_uring_prep_fixed_fd_install(&sqe, static_cast<int>(*slot), 0);
        }))
      return false;

    const auto installed = take(ring);
    if (!installed || installed->identity != install)
      control_failure("unaccounted direct accept probe installation");
    if (installed->result < 0)
      return false;

    const descriptor fd{installed->result};
    const auto status = ::fcntl(fd.fd, F_GETFL);
    if (installed->flags || ::fcntl(fd.fd, F_GETFD) != FD_CLOEXEC ||
        status < 0 || (static_cast<unsigned>(status) & O_NONBLOCK) == 0)
      return false;
    if (!submit(ring, close,
                [&](auto &sqe) { io_uring_prep_close_direct(&sqe, *slot); }))
      return false;

    const auto closed = take(ring);
    if (!closed || closed->identity != close || closed->flags ||
        closed->result != 0 || !observed.closed(*slot))
      return false;
  }
  return observed.reusable() && !io_uring_cq_ready(&ring);
}

} // namespace sched_flow::io::uring::direct_accept

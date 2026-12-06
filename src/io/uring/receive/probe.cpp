#include "requests.hpp"

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>

namespace sched_flow::io::uring::receive {
namespace {
struct descriptor {
  int fd;
  ~descriptor() {
    if (fd >= 0)
      static_cast<void>(::close(fd));
  }
};

struct probe_ring {
  io_uring ring{};
  io_uring_buf_ring *buffers{};
  bool live{};

  ~probe_ring() {
    if (buffers)
      static_cast<void>(io_uring_free_buf_ring(&ring, buffers, 1, 0));

    if (live)
      io_uring_queue_exit(&ring);
  }

  [[nodiscard]] bool expect(int result, unsigned flags) noexcept {
    io_uring_cqe *cqe{};

    __kernel_timespec timeout{0, 250'000'000};
    if (io_uring_wait_cqe_timeout(&ring, &cqe, &timeout) != 0)
      return false;
    const bool match = cqe->res == result && cqe->user_data == 1 &&
                       (cqe->flags & ~IORING_CQE_F_SOCK_NONEMPTY) == flags;
    io_uring_cqe_seen(&ring, cqe);

    return match;
  }
};
} // namespace

bool probe(bool incremental) noexcept {
  if ((incremental && !incremental_registration) ||
      IO_URING_VERSION_MAJOR != SCHED_FLOW_URING_MAJOR ||
      IO_URING_VERSION_MINOR != SCHED_FLOW_URING_MINOR ||
      io_uring_major_version() != SCHED_FLOW_URING_MAJOR ||
      io_uring_minor_version() != SCHED_FLOW_URING_MINOR)
    return false;
  const descriptor listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  const descriptor peer{
      ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto *endpoint = reinterpret_cast<sockaddr *>(&address);

  socklen_t size = sizeof(address);
  if (listener.fd < 0 || peer.fd < 0 ||
      ::bind(listener.fd, endpoint, size) != 0 ||
      ::getsockname(listener.fd, endpoint, &size) != 0 ||
      ::listen(listener.fd, 1) != 0)
    return false;
  if (::connect(peer.fd, endpoint, size) != 0 && errno != EINPROGRESS)
    return false;
  pollfd readable{listener.fd, POLLIN, 0};
  if (::poll(&readable, 1, 250) != 1 || readable.revents != POLLIN)
    return false;
  const descriptor socket{
      ::accept4(listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)};
  if (socket.fd < 0)
    return false;

  std::array<char, 2> bytes{};

  probe_ring native;

  auto &ring = native.ring;

  io_uring_params params{};
  params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
  if (io_uring_queue_init_params(8, &ring, &params) != 0)
    return false;

  native.live = true;

  int error{};

  native.buffers = io_uring_setup_buf_ring(
      &ring, 1, 0, incremental ? incremental_registration : 0U, &error);
  if (!native.buffers)
    return false;

  io_uring_buf_ring_add(native.buffers, bytes.data(), bytes.size(), 0, 0, 0);
  io_uring_buf_ring_advance(native.buffers, 1);

  auto *sqe = io_uring_get_sqe(&ring);
  if (!sqe)
    return false;

  prepare_multishot(*sqe, socket.fd, {0});
  if (!valid_multishot(*sqe))
    return false;

  io_uring_sqe_set_data64(sqe, 1);
  if (io_uring_submit(&ring) != 1 ||
      ::send(peer.fd, "a", 1, MSG_NOSIGNAL) != 1 ||
      !native.expect(1, IORING_CQE_F_BUFFER | IORING_CQE_F_MORE |
                            (incremental ? buffer_more : 0U)) ||
      bytes[0] != 'a')
    return false;
  if (::send(peer.fd, "b", 1, MSG_NOSIGNAL) != 1)
    return false;
  if (incremental &&
      (!native.expect(1, IORING_CQE_F_BUFFER | IORING_CQE_F_MORE) ||
       bytes[1] != 'b' || ::send(peer.fd, "c", 1, MSG_NOSIGNAL) != 1))
    return false;
  return native.expect(-ENOBUFS, 0);
}
} // namespace sched_flow::io::uring::receive

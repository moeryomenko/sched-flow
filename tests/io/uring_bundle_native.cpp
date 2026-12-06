#include "baseline.hpp"
#include "bundle/batch.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
namespace ring = sched_flow::io::uring;

void check(bool valid, const char *message) {
  if (!valid) {
    std::fprintf(stderr, "%s (errno=%d)\n", message, errno);
    std::abort();
  }
}

struct descriptor {
  int fd;
  ~descriptor() { static_cast<void>(::close(fd)); }
};

struct local_tcp {
  descriptor writer{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  descriptor reader{connect_peer()};

private:
  int connect_peer() const {
    const descriptor listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    check(writer.fd >= 0 && listener.fd >= 0, "create TCP sockets");

    const int limit = 4096;
    check(::setsockopt(writer.fd, SOL_SOCKET, SO_SNDBUF, &limit,
                       sizeof(limit)) == 0,
          "limit raw TCP sender");
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(listener.fd, reinterpret_cast<sockaddr *>(&local),
                 sizeof(local)) == 0 &&
              ::listen(listener.fd, 1) == 0,
          "bind loopback listener");

    socklen_t size = sizeof(local);
    check(::getsockname(listener.fd, reinterpret_cast<sockaddr *>(&local),
                        &size) == 0 &&
              ::connect(writer.fd, reinterpret_cast<sockaddr *>(&local),
                        size) == 0,
          "connect raw TCP sender");
    const auto fd = ::accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC);
    check(fd >= 0, "accept raw TCP peer");

    const timeval timeout{.tv_sec = 2, .tv_usec = 0};
    check(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                       sizeof(timeout)) == 0,
          "bound peer read");
    return fd;
  }
};

struct native_ring {
  io_uring queue{};
  native_ring() {
    io_uring_params params{};
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                   IORING_SETUP_R_DISABLED;
    check(io_uring_queue_init_params(32, &queue, &params) == 0 &&
              (params.features & IORING_FEAT_RECVSEND_BUNDLE) &&
              io_uring_enable_rings(&queue) == 0,
          "open raw bundle ring");
  }
  ~native_ring() { io_uring_queue_exit(&queue); }
};

template <std::size_t Entries>
void send_case(unsigned published, unsigned stride, const char *name,
               unsigned expected_continuations, bool short_case = false) {
  local_tcp tcp;

  native_ring context;

  auto &queue = context.queue;

  constexpr std::uint16_t group = 71;

  int error{};
  auto *buffers = io_uring_setup_buf_ring(&queue, Entries, group, 0, &error);
  check(buffers != nullptr, "register raw send group");

  std::array<unsigned char, 4 * 65536> input{};
  for (unsigned i = 0; i != published * stride; ++i)
    input[i] = static_cast<unsigned char>(i % 251);
  for (unsigned i = 0; i != published; ++i)
    io_uring_buf_ring_add(buffers,
                          input.data() + static_cast<std::size_t>(i) * stride,
                          stride, static_cast<std::uint16_t>(i * 3 + 17),
                          Entries - 1, static_cast<int>(i));

  io_uring_buf_ring_advance(buffers, static_cast<int>(published));

  auto *sqe = io_uring_get_sqe(&queue);
  check(sqe != nullptr, "allocate raw bundle SQE");
  io_uring_prep_send_bundle(sqe, tcp.writer.fd, 0, MSG_NOSIGNAL | MSG_DONTWAIT);
  sqe->flags |= IOSQE_BUFFER_SELECT;
  sqe->buf_group = group;
  sqe->user_data = 1;

  check(io_uring_submit(&queue) == 1, "submit frozen raw send group");

  unsigned confirmed{};

  unsigned continuations{};
  while (true) {
    io_uring_cqe *cqe{};

    const __kernel_timespec timeout{.tv_sec = 2, .tv_nsec = 0};
    auto wait = timeout;
    check(io_uring_wait_cqe_timeout(&queue, &cqe, &wait) == 0,
          "wait for raw bundle CQE");
    std::printf("raw %s SEND res=%d flags=0x%x first=%u\n", name, cqe->res,
                cqe->flags, cqe->flags >> IORING_CQE_BUFFER_SHIFT);
    check(cqe->user_data == 1 && cqe->res > 0 &&
              (cqe->flags & IORING_CQE_F_BUFFER) &&
              cqe->flags >> IORING_CQE_BUFFER_SHIFT ==
                  (confirmed / stride) * 3 + 17 &&
              static_cast<unsigned>(cqe->res) <= published * stride - confirmed,
          "invalid raw send progress");
    const auto more = cqe->flags & IORING_CQE_F_MORE;
    confirmed += static_cast<unsigned>(cqe->res);
    io_uring_cqe_seen(&queue, cqe);

    if (!more)
      break;

    check(confirmed % stride == 0 && confirmed < published * stride,
          "raw send continued past its logical prefix");

    ++continuations;
  }
  std::uint16_t head{};
  check(io_uring_buf_ring_head(&queue, group, &head) == 0 &&
            head >= (confirmed + stride - 1) / stride && head <= published,
        "raw send ring head disagrees with confirmed bytes");
  check(io_uring_free_buf_ring(&queue, buffers, Entries, group) == 0,
        "retire raw send buffer group");
  check(::shutdown(tcp.writer.fd, SHUT_WR) == 0, "finish raw send");
  std::array<unsigned char, 4096> output{};

  unsigned read{};

  while (true) {
    const auto bytes = ::recv(tcp.reader.fd, output.data(), output.size(), 0);

    check(bytes >= 0 && static_cast<unsigned>(bytes) <= confirmed - read,
          "raw peer received unconfirmed bytes or timed out");
    if (bytes == 0)
      break;

    check(std::memcmp(input.data() + read, output.data(),
                      static_cast<std::size_t>(bytes)) == 0,
          "raw peer bytes replayed or reordered");
    read += static_cast<unsigned>(bytes);
  }

  check(read == confirmed, "raw peer did not receive confirmed prefix");
  if (short_case)
    check(confirmed < published * stride && confirmed % stride != 0,
          "raw short SEND did not end inside a buffer");
  else
    check(confirmed == published * stride, "raw SEND lost bytes");

  check(continuations == expected_continuations,
        "raw SEND did not match the named continuation boundary");
  std::printf(
      "raw %s: offered=%u confirmed=%u continuations=%u group_head=%u\n", name,
      published * stride, confirmed, continuations,
      static_cast<unsigned>(head));
}
} // namespace

int main() {
  utsname host{};
  check(::uname(&host) == 0 && ring::baseline_machine == host.machine &&
            ring::baseline_release == host.release &&
            ring::baseline_build == host.version &&
            io_uring_major_version() == ring::baseline_liburing_major &&
            io_uring_minor_version() == ring::baseline_liburing_minor,
        "raw bundle test requires the named kernel/liburing tuple");

  send_case<256>(256, 1, "boundary-256", 0);

  send_case<512>(257, 1, "boundary-257", 1);

  send_case<4>(4, 65536, "nonwaiting", 0, true);

  send_case<512>(512, 512, "wide-backpressure", 0, true);
}

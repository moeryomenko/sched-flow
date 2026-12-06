#include "baseline.hpp"
#include "receive/requests.hpp"

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {
namespace receive = sched_flow::io::uring::receive;

constexpr unsigned buffer_flag = IORING_CQE_F_BUFFER;
constexpr unsigned request_more = IORING_CQE_F_MORE;
constexpr unsigned buffer_more = receive::buffer_more;
constexpr unsigned bid = 17;
constexpr unsigned selected = buffer_flag | (bid << IORING_CQE_BUFFER_SHIFT);

void check(bool condition, char const *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

void model() {
  using receive::publication;

  publication current;
  auto first = current.observe({selected | request_more | buffer_more, 1}, bid,
                               8, true, true);
  check(first && first->request_more && first->offset == 0 &&
            first->length == 1 && !current.released,
        "first fragment did not retain both lifetimes");
  auto final = current.observe({selected | buffer_more, 2}, bid, 8, true, true);
  check(final && !final->request_more && final->offset == 1 &&
            final->length == 2 && !current.released,
        "positive final retired the partial publication");

  publication ordinary;
  auto continued =
      ordinary.observe({selected | request_more, 1}, bid, 8, true, false);
  check(continued && continued->request_more && ordinary.released,
        "buffer release retired the request");
  auto exhausted_buffers = ordinary.observe({0, -ENOBUFS}, bid, 8, true, false);
  check(exhausted_buffers && !exhausted_buffers->request_more &&
            exhausted_buffers->length == 0,
        "ENOBUFS did not retire the request");

  check(!ordinary.observe({selected, 1}, bid, 8, true, false),
        "accepted a second selection from a released publication");
  check(!current.observe({buffer_more, 0}, bid, 8, true, true) &&
            !current.observe({selected, 0}, bid + 1, 8, true, true) &&
            !current.observe({selected, -EIO}, bid + 1, 8, true, true) &&
            !current.observe({selected, 6}, bid, 8, true, true) &&
            !current.observe({selected | buffer_more, 5}, bid, 8, true, true),
        "accepted invalid selection metadata");

  publication fragments;
  for (std::size_t i = 0; i <= receive::fragment_limit; ++i) {
    auto event = fragments.observe({selected | request_more | buffer_more, 1},
                                   bid, 8, true, true);
    check(event && event->offset == i &&
              event->fragment_exhausted == (i == receive::fragment_limit),
          "fragment exhaustion stopped cursor retirement or exposed bytes");
  }

  check(fragments.fragments == receive::fragment_limit &&
            fragments.cursor == receive::fragment_limit + 1,
        "fragment account exceeded its reservation");

  io_uring_sqe sqe{};
  receive::prepare_multishot(sqe, 8, {1});
  check(receive::valid_multishot(sqe) && sqe.buf_group == 1,
        "valid multishot receive was rejected");
  auto invalid = sqe;
  invalid.msg_flags = MSG_WAITALL;
  check(!receive::valid_multishot(invalid), "MSG_WAITALL was admitted");
  invalid = sqe;
  invalid.flags |= IOSQE_ASYNC;
  check(!receive::valid_multishot(invalid), "IOSQE_ASYNC was admitted");
  invalid = sqe;
  invalid.opcode = IORING_OP_RECVMSG;

  check(!receive::valid_multishot(invalid), "multishot recvmsg was admitted");
  invalid = sqe;
  invalid.ioprio |= 1U << 4; // IORING_RECVSEND_BUNDLE
  check(!receive::valid_multishot(invalid), "receive bundle was admitted");
  invalid = sqe;
  invalid.len = 1;
  invalid.addr = 1;

  check(!receive::valid_multishot(invalid), "direct buffer was admitted");
}

struct descriptor {
  int fd;
  ~descriptor() {
    if (fd >= 0)
      static_cast<void>(::close(fd));
  }
};

struct tcp_pair {
  const descriptor listener{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  const descriptor peer{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
  const descriptor receiver{connect_loopback()};

  auto connect_loopback() const -> int {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto *endpoint = reinterpret_cast<sockaddr *>(&address);

    socklen_t size = sizeof(address);
    check(listener.fd >= 0 && peer.fd >= 0 &&
              ::bind(listener.fd, endpoint, size) == 0 &&
              ::getsockname(listener.fd, endpoint, &size) == 0 &&
              ::listen(listener.fd, 1) == 0 &&
              ::connect(peer.fd, endpoint, size) == 0,
          "could not connect test TCP loopback");
    const int fd =
        ::accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    check(fd >= 0, "could not accept test TCP loopback");

    return fd;
  }

  void send(char value) const {
    check(::send(peer.fd, &value, 1, MSG_NOSIGNAL) == 1, "test send failed");
  }
};

struct native_ring {
  io_uring ring{};
  io_uring_buf_ring *buffers{};
  std::array<char, 8> bytes{};

  native_ring(bool incremental, unsigned entries) {
    io_uring_params params{};
    params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                   IORING_SETUP_CQSIZE;
    params.cq_entries = entries;
    check(io_uring_queue_init_params(entries, &ring, &params) == 0 &&
              (params.features & IORING_FEAT_NODROP),
          "test ring initialization failed");
    int error{};
    buffers = io_uring_setup_buf_ring(
        &ring, 1, 0, incremental ? receive::incremental_registration : 0U,
        &error);
    check(buffers != nullptr, "test buffer registration failed");
    io_uring_buf_ring_add(buffers, bytes.data(), bytes.size(), bid, 0, 0);
    io_uring_buf_ring_advance(buffers, 1);
  }

  ~native_ring() {
    check(io_uring_free_buf_ring(&ring, buffers, 1, 0) == 0,
          "test buffer unregister failed");
    io_uring_queue_exit(&ring);
  }

  void arm(int fd) {
    auto *sqe = io_uring_get_sqe(&ring);
    check(sqe != nullptr, "test ring had no receive SQE");
    receive::prepare_multishot(*sqe, fd, {0});
    io_uring_sqe_set_data64(sqe, 1);

    check(io_uring_submit(&ring) == 1, "test receive submit failed");
  }

  void expect(std::uint64_t id, int result, unsigned flags) {
    io_uring_cqe *cqe{};

    __kernel_timespec timeout{1, 0};
    check(io_uring_wait_cqe_timeout(&ring, &cqe, &timeout) == 0,
          "no native CQE before timeout");
    std::printf("native CQE id=%llu res=%d flags=%#x\n",
                static_cast<unsigned long long>(cqe->user_data), cqe->res,
                cqe->flags);
    check(cqe->user_data == id && cqe->res == result &&
              (cqe->flags & ~IORING_CQE_F_SOCK_NONEMPTY) == flags,
          "unexpected native completion");
    io_uring_cqe_seen(&ring, cqe);
  }
};

void native(bool incremental) {
  {
    tcp_pair sockets;

    native_ring ring{incremental, 8};
    ring.arm(sockets.receiver.fd);

    for (std::size_t i = 0; i != (incremental ? ring.bytes.size() : 1U); ++i) {
      const auto payload = static_cast<char>('a' + i);
      sockets.send(payload);

      const bool partial = incremental && i + 1 < ring.bytes.size();
      ring.expect(1, 1, selected | request_more | (partial ? buffer_more : 0));
      check(ring.bytes[i] == payload, "native cursor advanced incorrectly");
    }

    sockets.send('z');
    ring.expect(1, -ENOBUFS, 0);
  }
  {
    // With no room for an auxiliary MORE CQE, the kernel posts a regular
    // positive final CQE through its NODROP overflow list.
    tcp_pair sockets;

    native_ring ring{incremental, 2};
    ring.arm(sockets.receiver.fd);

    for (std::uint64_t id : {2, 3}) {
      auto *sqe = io_uring_get_sqe(&ring.ring);
      check(sqe != nullptr, "test ring had no NOP SQE");
      io_uring_prep_nop(sqe);
      io_uring_sqe_set_data64(sqe, id);
    }

    check(io_uring_submit(&ring.ring) == 2 &&
              io_uring_cq_ready(&ring.ring) == 2,
          "failed to fill the CQ before receipt");

    sockets.send('x');

    check(io_uring_get_events(&ring.ring) >= 0,
          "could not service receive with a full CQ");
    ring.expect(2, 0, 0);
    ring.expect(3, 0, 0);
    ring.expect(1, 1, selected | (incremental ? buffer_more : 0));
    check(ring.bytes.front() == 'x', "positive final lost the payload");
  }
}
} // namespace

int main(int argc, char **argv) {
  const bool pinned = argc == 5 && std::string_view{argv[1]} == "pinned";

  const auto mode = pinned      ? std::string_view{argv[4]}
                    : argc == 2 ? std::string_view{argv[1]}
                                : "";
  if (mode == "model") {
    model();
    return 0;
  }

  const bool incremental = mode == "incremental";
  check(incremental || mode == "multishot", "invalid receive test mode");

  utsname identity{};
  check(::uname(&identity) == 0, "cannot identify the native kernel");

  if (pinned) {
    namespace uring = sched_flow::io::uring;

    check(uring::baseline_machine == identity.machine &&
              uring::baseline_release == argv[2] &&
              uring::baseline_release == identity.release &&
              uring::baseline_build == argv[3] &&
              uring::baseline_build == identity.version &&
              uring::baseline_liburing_major == io_uring_major_version() &&
              uring::baseline_liburing_minor == io_uring_minor_version(),
          "host tuple does not match the named baseline for this experiment");
  }

  std::printf("kernel=%s build=%s liburing=%d.%d profile=%s\n",
              identity.release, identity.version, io_uring_major_version(),
              io_uring_minor_version(), mode.data());

  if (!receive::probe(incremental)) {
    std::puts("native receive probe did not select this profile");
    return pinned ? 1 : 77;
  }

  native(incremental);
}

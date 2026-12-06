#include <fcntl.h>
#include <liburing.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace {
int fail(const char *operation, int error) {
  std::fprintf(stderr, "%s: %s\n", operation, std::strerror(error));
  return 1;
}
constexpr unsigned size = 4096;
int check_readback(io_uring &ring, int fd) {
  alignas(size) std::array<char, size> sent{};

  alignas(size) std::array<char, size> received{};

  sent.fill('P');

  for (const bool write : {true, false}) {
    auto *sqe = io_uring_get_sqe(&ring);
    if (!sqe) {
      return fail("get SQE", ENOSPC);
    }
    if (write) {
      io_uring_prep_write(sqe, fd, sent.data(), size, 0);
    } else {
      io_uring_prep_read(sqe, fd, received.data(), size, 0);
    }
    if (const int count = io_uring_submit(&ring); count != 1) {
      return fail("submit", count < 0 ? -count : EIO);
    }
    io_uring_cqe *cqe{};
    if (const int rc = io_uring_wait_cqe(&ring, &cqe); rc < 0) {
      return fail("wait for completion", -rc);
    }

    const int bytes = cqe->res;
    io_uring_cqe_seen(&ring, cqe);
    if (bytes != static_cast<int>(size)) {
      return fail(write ? "polled write" : "polled read",
                  bytes < 0 ? -bytes : EIO);
    }
  }
  if (received != sent) {
    return fail("verify file contents", EIO);
  }
  std::puts("IOPOLL direct write and readback: 4096 bytes verified");

  return 0;
}
} // namespace

int main() {
  const int fd =
      ::open("probe.bin", O_RDWR | O_CREAT | O_EXCL | O_DIRECT, 0600);
  if (fd < 0) {
    return fail("open O_DIRECT file", errno);
  }
  io_uring ring{};

  int result;
  if (const int error = ::posix_fallocate(fd, 0, size); error != 0) {
    result = fail("preallocate", error);
  } else if (const int rc = io_uring_queue_init(2, &ring, IORING_SETUP_IOPOLL);
             rc < 0) {
    result = fail("create IOPOLL ring", -rc);
  } else {
    result = check_readback(ring, fd);
    io_uring_queue_exit(&ring);
  }
  ::close(fd);

  return result;
}

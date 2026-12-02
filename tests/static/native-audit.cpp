#include "native-audit.hpp"

#include "audit.hpp"

#include <atomic>
#include <cerrno>
#include <liburing.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
std::atomic<int> notifier{-1};
std::atomic<unsigned> notifier_attempts;
std::atomic<unsigned> notifier_opens;
std::atomic<unsigned> notifier_closes;
std::atomic<unsigned> ring_attempts;
std::atomic<unsigned> ring_opens;
std::atomic<unsigned> ring_closes;
std::atomic<unsigned> mappings;
std::atomic<unsigned> unmappings;
std::atomic<static_test::setup_failure> failure;
} // namespace

#define LINK_WRAPPER(Symbol, Type, Params)                                     \
  extern "C" Type real_##Symbol Params asm("__real_" #Symbol);                 \
  extern "C" Type wrap_##Symbol Params asm("__wrap_" #Symbol)

LINK_WRAPPER(eventfd, int, (unsigned, int));
int wrap_eventfd(unsigned value, int flags) {
  ++notifier_attempts;
  if (failure == static_test::setup_failure::notifier) {
    errno = EMFILE;
    return -1;
  }
  const int fd = real_eventfd(value, flags);
  if (fd >= 0) {
    static_test::check(notifier.exchange(fd) == -1);
    ++notifier_opens;
  }
  return fd;
}

LINK_WRAPPER(close, int, (int));
int wrap_close(int fd) {
  const auto status = real_close(fd);
  if (fd >= 0 && notifier.compare_exchange_strong(fd, -1)) {
    static_test::check(status == 0);
    ++notifier_closes;
  }
  return status;
}

LINK_WRAPPER(io_uring_queue_init_params, int,
             (unsigned, io_uring *, io_uring_params *));
int wrap_io_uring_queue_init_params(unsigned entries, io_uring *ring,
                                    io_uring_params *params) {
  ++ring_attempts;
  if (failure == static_test::setup_failure::ring)
    return -EMFILE;
  const auto status = real_io_uring_queue_init_params(entries, ring, params);
  if (status == 0)
    ++ring_opens;
  return status;
}

LINK_WRAPPER(io_uring_queue_exit, void, (io_uring *));
void wrap_io_uring_queue_exit(io_uring *ring) {
  real_io_uring_queue_exit(ring);
  ++ring_closes;
}

LINK_WRAPPER(mmap, void *, (void *, std::size_t, int, int, int, off_t));
void *wrap_mmap(void *addr, std::size_t size, int prot, int flags, int fd,
                off_t offset) {
  ++mappings;
  return real_mmap(addr, size, prot, flags, fd, offset);
}

LINK_WRAPPER(mmap64, void *, (void *, std::size_t, int, int, int, off64_t));
void *wrap_mmap64(void *addr, std::size_t size, int prot, int flags, int fd,
                  off64_t offset) {
  ++mappings;
  return real_mmap64(addr, size, prot, flags, fd, offset);
}

LINK_WRAPPER(munmap, int, (void *, std::size_t));
int wrap_munmap(void *addr, std::size_t size) {
  ++unmappings;
  return real_munmap(addr, size);
}

#undef LINK_WRAPPER

namespace static_test {

native_calls native_snapshot() noexcept {
  return {notifier_attempts.load(), notifier_opens.load(),
          notifier_closes.load(),   ring_attempts.load(),
          ring_opens.load(),        ring_closes.load(),
          mappings.load(),          unmappings.load()};
}

void fail_setup(setup_failure stage) noexcept { failure = stage; }

void verify_native_instrumentation() noexcept {
  const auto before = native_snapshot();
  const int fd = ::eventfd(0, EFD_CLOEXEC);
  check(fd >= 0 && ::close(fd) == 0);
  void *page = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  check(page != MAP_FAILED && ::munmap(page, 4096) == 0);
  io_uring ring{};
  io_uring_params params{};
  fail_setup(setup_failure::ring);
  check(::io_uring_queue_init_params(8, &ring, &params) == -EMFILE);
  fail_setup(setup_failure::none);
  auto want = before;
  ++want.notifier_attempt;
  ++want.notifier_open;
  ++want.notifier_close;
  ++want.ring_attempt;
  ++want.mapping;
  ++want.unmapping;
  check(native_snapshot() == want);
}

} // namespace static_test

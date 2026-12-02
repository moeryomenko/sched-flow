#include "baseline.hpp"
#include "ring.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <system_error>
#include <thread>

namespace {
using namespace sched_flow::io;
using namespace sched_flow::io::uring;
using namespace std::chrono_literals;
namespace fixture = discard_fixture;

unsigned submitted{};
unsigned completed{};

void check(bool value, char const *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

class idle_work final : public owner_work {
public:
  bool service_one(phase) noexcept override { return false; }
  bool pending() noexcept override { return false; }
  std::optional<clock::time_point> deadline() noexcept override {
    return clock::now();
  }
};

struct fixture_reader {
  int fd = ::open(fixture::node, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECT);
  ~fixture_reader() { static_cast<void>(::close(fd)); }
};

enum class fixture_byte : unsigned char {
  before = 0x5a,
  initial = 0xa5,
  after = 0x3c,
  zero = 0x00
};

void check_pattern(int fd, std::uint64_t offset, fixture_byte pattern) {
  alignas(fixture::alignment) std::array<fixture_byte, fixture::alignment>
      buffer{};
  check(::pread(fd, buffer.data(), buffer.size(), static_cast<off_t>(offset)) ==
            static_cast<ssize_t>(buffer.size()),
        "read exact DEVICE fixture block");
  check(std::ranges::all_of(buffer,
                            [pattern](auto byte) { return byte == pattern; }),
        "DEVICE fixture block has an unexpected pattern");
}

void close_ring(ring_owner &owner) {
  const auto deadline = clock::now() + 5s;
  for (;;) {
    const auto close = owner.try_close();
    if (close == close_result::closed)
      return;
    check(close == close_result::native_pending && clock::now() < deadline,
          "DEVICE owner failed to close after release");
    std::this_thread::sleep_for(1ms);
  }
}
} // namespace

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *ring) noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) noexcept {
  for (auto cursor = ring->sq.sqe_head; cursor != ring->sq.sqe_tail; ++cursor) {
    const auto &sqe = ring->sq.sqes[cursor & ring->sq.ring_mask];
    check(sqe.opcode != IORING_OP_URING_CMD128, "unexpected wide device SQE");
    if (sqe.opcode != IORING_OP_URING_CMD)
      continue;
    check(submitted == 0 && sqe.cmd_op == BLOCK_URING_CMD_DISCARD &&
              sqe.addr == fixture::window.offset &&
              sqe.addr3 == fixture::window.bytes,
          "unexpected DEVICE native command or range");
    ++submitted;
    std::printf("DEVICE SQE: URING_CMD/BLOCK_URING_CMD_DISCARD offset=%llu "
                "count=%llu\n",
                static_cast<unsigned long long>(sqe.addr),
                static_cast<unsigned long long>(sqe.addr3));
  }
  return __real_io_uring_submit(ring);
}

extern "C" unsigned
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_peek_batch_cqe(io_uring *ring, io_uring_cqe **entries,
                               unsigned count) noexcept;
extern "C" unsigned
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_peek_batch_cqe(io_uring *ring, io_uring_cqe **entries,
                               unsigned count) noexcept {
  const auto found = __real_io_uring_peek_batch_cqe(ring, entries, count);
  for (unsigned i = 0; i != found; ++i) {
    const auto &entry = *entries[i];
    if (!(entry.user_data & device_id_bit))
      continue;
    ++completed;
    std::printf("DEVICE CQE: res=%d flags=0x%x\n", entry.res, entry.flags);
  }
  return found;
}

int main() {
  constexpr baseline_pin pin{baseline_release, baseline_build};
  constexpr resource_identity target{1, 0, 1, 1};
  constexpr device_request request{target, device_command::discard,
                                   fixture::window};
  {
    ring_owner owner({});
    const auto manifest = owner.start(pin);
    check(manifest && !manifest->block_discard,
          "ordinary startup enabled DEVICE");
    check(owner.submit_device(request) == std::errc::operation_not_supported,
          "ordinary startup committed DEVICE");
    close_ring(owner);
  }
  {
    ring_owner owner({});
    const auto manifest = owner.start_development_probe();
    check(manifest && manifest->development && !manifest->block_discard,
          "development startup enabled DEVICE");
    check(owner.submit_device(request) == std::errc::operation_not_supported,
          "development startup committed DEVICE");
    close_ring(owner);
  }
  std::puts("DEVICE disabled at ordinary and development startup");

  ring_owner owner({});
  const auto manifest = owner.start_device(pin, target);
  if (!manifest) {
    std::fprintf(stderr, "DEVICE startup: stage=%u errno=%d opcode=%d\n",
                 static_cast<unsigned>(manifest.error().stage),
                 manifest.error().native_error, manifest.error().opcode);
    return 1;
  }
  check(manifest->block_discard && !manifest->development,
        "explicit startup did not enable the named DEVICE profile");
  std::printf("DEVICE ring: %s %s liburing=%d.%d setup=0x%x features=0x%x\n",
              manifest->kernel.release, manifest->kernel.version,
              manifest->liburing_major, manifest->liburing_minor,
              manifest->setup_flags, manifest->features);

  const fixture_reader reader;
  check(reader.fd >= 0, "open verified DEVICE fixture for readback");
  constexpr auto before = fixture::window.offset - fixture::alignment;
  constexpr auto after = fixture::window.offset + fixture::window.bytes;
  check_pattern(reader.fd, before, fixture_byte::before);
  check_pattern(reader.fd, fixture::window.offset, fixture_byte::initial);
  check_pattern(reader.fd, after, fixture_byte::after);

  auto denied = request;
  ++denied.target.resource_generation;
  check(owner.submit_device(denied) == std::errc::permission_denied,
        "wrong DEVICE target generation accepted");
  denied = request;
  denied.command = device_command::none;
  check(owner.submit_device(denied) == std::errc::permission_denied,
        "unknown DEVICE command accepted");
  denied = request;
  denied.range.offset = before;
  check(owner.submit_device(denied) == std::errc::permission_denied,
        "DEVICE command before the grant accepted");
  denied.range = {after, fixture::alignment};
  check(owner.submit_device(denied) == std::errc::permission_denied,
        "DEVICE command after the grant accepted");
  denied.range = {fixture::window.offset, 2 * fixture::alignment};
  check(owner.submit_device(denied) == std::errc::permission_denied,
        "DEVICE command crossing the grant accepted");
  denied.range = {fixture::window.offset + 1, fixture::alignment - 1};
  check(owner.submit_device(denied) == std::errc::invalid_argument,
        "unaligned DEVICE command accepted");
  idle_work work;
  static_cast<void>(owner.run_one(work));
  check(owner.device_active_bytes() == 0 && submitted == 0 && completed == 0,
        "DEVICE refusal entered the native ring");
  std::puts("DEVICE refused wrong target, command, range and alignment before "
            "SQ submission");
  check(!owner.submit_device(request), "authorized discard refused");
  check(owner.device_active_bytes() == fixture::window.bytes &&
            !owner.poll_device(),
        "DEVICE lost charge or completed before native submission");
  check(owner.submit_device(request) == std::errc::device_or_resource_busy,
        "second DEVICE command acquired the active slot");
  check(owner.try_close() == close_result::service_pending,
        "DEVICE owner did not wait for outstanding work");

  const auto deadline = clock::now() + 5s;
  while (completed == 0 && clock::now() < deadline) {
    static_cast<void>(owner.run_one(work));
    std::this_thread::sleep_for(1ms);
  }
  check(submitted == 1 && completed == 1, "DEVICE command did not retire once");
  check(!owner.poll_device() &&
            owner.device_active_bytes() == fixture::window.bytes &&
            owner.try_close() == close_result::service_pending,
        "DEVICE terminal result released live credit early");
  const auto result = owner.poll_device();
  if (!result) {
    std::fputs("DEVICE completion missing after release\n", stderr);
    return 1;
  }
  if (!*result) {
    std::fprintf(stderr, "DEVICE discard failed: errno=%d effects=%u\n",
                 result->error().code.value(),
                 static_cast<unsigned>(result->error().effects));
    close_ring(owner);
    return 1;
  }
  check(owner.device_active_bytes() == 0 && !owner.poll_device(),
        "DEVICE charge or events remained after release");
  close_ring(owner);

  check_pattern(reader.fd, before, fixture_byte::before);
  check_pattern(reader.fd, fixture::window.offset, fixture_byte::zero);
  check_pattern(reader.fd, after, fixture_byte::after);
  std::puts("DEVICE readback: 4096 bytes a5 -> 00; 4096-byte sentinels 5a and "
            "3c unchanged");
  std::puts("DEVICE released: terminal + access-release retired 4096 bytes; "
            "owner quiescent");
}

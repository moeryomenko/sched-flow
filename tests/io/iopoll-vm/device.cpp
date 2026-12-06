#include "baseline.hpp"
#include "ring.hpp"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

namespace {
using namespace sched_flow::io;
using namespace sched_flow::io::uring;
using namespace std::chrono_literals;
namespace fixture {
constexpr char node[] = "/dev/nvme0n1";
constexpr std::uint64_t alignment = 4096;
device_range window;
} // namespace fixture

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

#ifdef BLKGETDISKSEQ
std::string attribute(std::string const &path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  check(fd >= 0, "could not read disposable DEVICE attribute");

  std::array<char, 128> text{};
  const auto size = ::read(fd, text.data(), text.size());
  static_cast<void>(::close(fd));

  check(size > 0 && static_cast<std::size_t>(size) < text.size(),
        "invalid disposable DEVICE attribute");
  std::string value(text.data(), static_cast<std::size_t>(size));
  value.erase(value.find_last_not_of(" \n") + 1);

  return value;
}
#endif

void verify_fixture(int fd, bool alternate) {
#ifndef BLKGETDISKSEQ
  static_cast<void>(fd);
  static_cast<void>(alternate);
  check(false, "DEVICE fixture test requires Linux disk sequence support");
#else
  struct stat status{};

  std::uint64_t bytes{};

  std::uint64_t sequence{};
  check(::fstat(fd, &status) == 0 && S_ISBLK(status.st_mode) &&
            ::ioctl(fd, BLKGETSIZE64, &bytes) == 0 &&
            bytes == (alternate ? 96ULL : 128ULL) * 1024 * 1024 &&
            ::ioctl(fd, BLKGETDISKSEQ, &sequence) == 0,
        "opened DEVICE does not have the expected type or capacity");
  const auto base = "/sys/dev/block/" + std::to_string(major(status.st_rdev)) +
                    ":" + std::to_string(minor(status.st_rdev));
  const auto disk_sequence = std::to_string(sequence);

  std::array<char, 256> driver{};

  const auto driver_path = base + "/device/device/driver";
  const auto driver_size =
      ::readlink(driver_path.c_str(), driver.data(), driver.size());
  check(
      attribute(base + "/diskseq") == disk_sequence &&
          attribute(base + "/device/serial") ==
              (alternate ? "SCHEDFLOW-DEVICE-ALT" : "SCHEDFLOW-DEVICE-A4") &&
          attribute(base + "/device/model") == "QEMU NVMe Ctrl" &&
          driver_size > 0 &&
          std::string_view(driver.data(), static_cast<std::size_t>(driver_size))
              .ends_with("/nvme") &&
          attribute(base + "/diskseq") == disk_sequence,
      "opened DEVICE is not the selected disposable QEMU fixture");
#endif
}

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

int main(int argc, char **argv) {
  const bool alternate = argc == 2 && std::string_view(argv[1]) == "alternate";
  check(argc == 1 || alternate, "unknown DEVICE fixture");
  fixture::window = {(alternate ? 6ULL : 4ULL) * 1024 * 1024,
                     fixture::alignment};

  constexpr baseline_pin pin{baseline_release, baseline_build};

  utsname identity{};
  check(::uname(&identity) == 0 && baseline_machine == identity.machine &&
            baseline_release == identity.release &&
            baseline_build == identity.version &&
            baseline_liburing_major == io_uring_major_version() &&
            baseline_liburing_minor == io_uring_minor_version(),
        "DEVICE guest does not match the named kernel/liburing tuple");

  const resource_identity target{1, 0, 1, alternate ? 2U : 1U};
  const device_request request{target, device_command::discard,
                               fixture::window};
  {
    ring_owner owner({});
    const auto manifest = owner.start();
    check(manifest && !manifest->development && !manifest->block_discard,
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

  const auto selected = exclusive_block_target::open(fixture::node);
  check(selected.has_value(), "cannot exclusively open the DEVICE fixture");
  const int fd = selected->descriptor();
  verify_fixture(fd, alternate);

  const auto before = fixture::window.offset - fixture::alignment;
  const auto after = fixture::window.offset + fixture::window.bytes;

  check_pattern(fd, before, fixture_byte::before);
  check_pattern(fd, fixture::window.offset, fixture_byte::initial);
  check_pattern(fd, after, fixture_byte::after);

  ring_owner owner({});

  device_authorization grant{target, request.command, fixture::window,
                             fixture::alignment};
  auto invalid_grant = grant;
  invalid_grant.window = {UINT64_MAX - fixture::alignment + 1,
                          fixture::alignment};
  auto invalid = owner.start_device(pin, *selected, invalid_grant);
  check(!invalid &&
            invalid.error().stage == startup_stage::device_provisioning &&
            invalid.error().native_error == EINVAL && submitted == 0,
        "DEVICE accepted an overflowing authorization");
  const auto manifest = owner.start_device(
      alternate ? std::nullopt : std::optional{pin}, *selected, grant);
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

  check_pattern(fd, before, fixture_byte::before);
  check_pattern(fd, fixture::window.offset, fixture_byte::zero);
  check_pattern(fd, after, fixture_byte::after);

  std::puts("DEVICE readback: 4096 bytes a5 -> 00; 4096-byte sentinels 5a and "
            "3c unchanged");

  std::puts("DEVICE released: terminal + access-release retired 4096 bytes; "
            "owner quiescent");
}

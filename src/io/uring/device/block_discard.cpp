#include "block_discard.hpp"

#include "ring.hpp"

#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <utility>

namespace sched_flow::io::uring {
#ifdef BLKGETDISKSEQ
namespace {
std::optional<std::uint64_t> read_number(int directory,
                                         char const *path) noexcept {
  const int fd = ::openat(directory, path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return std::nullopt;

  std::array<char, 64> buffer{};
  const auto size = ::read(fd, buffer.data(), buffer.size());
  static_cast<void>(::close(fd));

  if (size <= 1 || static_cast<std::size_t>(size) >= buffer.size())
    return std::nullopt;

  const auto end = buffer.data() + size - 1;
  if (*end != '\n')
    return std::nullopt;

  std::uint64_t number{};

  const auto parsed = std::from_chars(buffer.data(), end, number);
  if (parsed.ec != std::errc{} || parsed.ptr != end)
    return std::nullopt;

  return number;
}
} // namespace
#endif

auto exclusive_block_target::open(char const *path) noexcept
    -> std::expected<exclusive_block_target, int> {
  if (!path || !*path)
    return std::unexpected(EINVAL);
  const int node = ::open(path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
  if (node < 0)
    return std::unexpected(errno);
  auto selected = exclusive_block_target(node);

  struct stat status{};
  if (::fstat(node, &status) < 0)
    return std::unexpected(errno);
  if (!S_ISBLK(status.st_mode))
    return std::unexpected(ENOTBLK);
  std::array<char, 64> descriptor_path{};
  std::snprintf(descriptor_path.data(), descriptor_path.size(),
                "/proc/self/fd/%d", node);
  const int fd =
      ::open(descriptor_path.data(), O_RDWR | O_EXCL | O_CLOEXEC | O_DIRECT);
  if (fd < 0)
    return std::unexpected(errno);
  return exclusive_block_target(fd);
}

exclusive_block_target::exclusive_block_target(
    exclusive_block_target &&other) noexcept
    : fd_(std::exchange(other.fd_, -1)) {}

exclusive_block_target::~exclusive_block_target() {
  if (fd_ >= 0)
    static_cast<void>(::close(fd_));
}

block_discard_provider::~block_discard_provider() { close(); }

int block_discard_provider::bind(exclusive_block_target const &target,
                                 device_authorization grant) noexcept {
#ifndef BLKGETDISKSEQ
  static_cast<void>(target);
  static_cast<void>(grant);
  return EOPNOTSUPP;
#else
  const auto [offset, bytes] = grant.window;
  if (!grant.target.valid() || grant.command != device_command::discard ||
      !bytes || !grant.alignment || offset % grant.alignment ||
      bytes % grant.alignment)
    return EINVAL;
  const int fd = target.descriptor();

  struct stat status{};
  if (::fstat(fd, &status) < 0)
    return errno;
  if (!S_ISBLK(status.st_mode))
    return ENOTBLK;
  std::uint64_t capacity{};

  std::uint64_t disk_sequence{};

  int sector{};

  int readonly{};
  if (::ioctl(fd, BLKGETSIZE64, &capacity) < 0 ||
      ::ioctl(fd, BLKSSZGET, &sector) < 0 ||
      ::ioctl(fd, BLKROGET, &readonly) < 0 ||
      ::ioctl(fd, BLKGETDISKSEQ, &disk_sequence) < 0)
    return errno;
  if (readonly)
    return EROFS;
  if (offset >= capacity || bytes > capacity - offset || sector <= 0 ||
      grant.alignment % static_cast<unsigned>(sector))
    return EINVAL;

  // Whole disks expose their queue and disk sequence in this directory.
  // Match that sequence to the open device; a reused dev_t is insufficient.
  std::array<char, 64> path{};
  std::snprintf(path.data(), path.size(), "/sys/dev/block/%u:%u",
                major(status.st_rdev), minor(status.st_rdev));
  const int directory = ::open(path.data(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (directory < 0)
    return errno;
  const auto sequence = read_number(directory, "diskseq");
  const auto alignment = read_number(directory, "discard_alignment");
  const auto granularity = read_number(directory, "queue/discard_granularity");
  const auto maximum = read_number(directory, "queue/discard_max_bytes");
  static_cast<void>(::close(directory));
  if (sequence != disk_sequence)
    return ENODEV;
  if (!alignment || !granularity || !*granularity || !maximum ||
      *maximum < *granularity)
    return EOPNOTSUPP;
  if (offset % *granularity != *alignment % *granularity ||
      bytes % *granularity)
    return EINVAL;

  fd_ = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (fd_ < 0)
    return errno;
  grant_ = grant;
  granularity_ = *granularity;
  alignment_offset_ = *alignment % *granularity;
  max_bytes_ = *maximum;

  return 0;
#endif
}

void block_discard_provider::close() noexcept {
  if (sequence_)
    control_failure("closing discard target before release");

  if (fd_ >= 0)
    static_cast<void>(::close(std::exchange(fd_, -1)));
}

std::error_code
block_discard_provider::submit(device_submission const &submission) noexcept {
  const auto &request = submission.request;

  if (fd_ < 0)
    return std::make_error_code(std::errc::operation_not_supported);

  const auto [offset, bytes] = request.range;

  const auto end = grant_.window.offset + grant_.window.bytes;
  if (request.target != grant_.target || request.command != grant_.command ||
      offset < grant_.window.offset || offset >= end || bytes > end - offset)
    return std::make_error_code(std::errc::permission_denied);
  if (!bytes || bytes > max_bytes_ || offset % grant_.alignment ||
      bytes % grant_.alignment || offset % granularity_ != alignment_offset_ ||
      bytes % granularity_)
    return std::make_error_code(std::errc::invalid_argument);

  if (sequence_)
    control_failure("overlapping native discard");

  if (!submission.sequence || submission.sequence >= device_id_bit)
    return std::make_error_code(std::errc::value_too_large);
#ifdef BLOCK_URING_CMD_DISCARD
  io_uring_sqe sqe{};
  io_uring_prep_cmd_discard(&sqe, fd_, request.range.offset,
                            request.range.bytes);

  io_uring_sqe_set_data64(&sqe, device_id_bit | submission.sequence);
  if (!owner_.commit_sqe(sqe, false))
    return std::make_error_code(std::errc::resource_unavailable_try_again);

  sequence_ = submission.sequence;

  return {};
#else
  return std::make_error_code(std::errc::operation_not_supported);
#endif
}

void block_discard_provider::complete(std::uint64_t identity, unsigned flags,
                                      int result) noexcept {
  if (!sequence_ || identity != (device_id_bit | sequence_) || flags ||
      result > 0 || result_.has_value() || release_ready_)
    control_failure("invalid discard completion", result);
  // The selected block command is one-shot. Its terminal CQE follows the
  // submitted discard BIO's completion and ends the kernel access. A failed
  // discard may have affected the range; do not retry it.
  if (result < 0) {
    result_.emplace(std::unexpected(device_error{
        {-result, std::generic_category()}, effect_state::unknown}));
  } else {
    result_.emplace();
  }
}

std::optional<device_event> block_discard_provider::poll() noexcept {
  if (result_) {
    const device_event event{sequence_, *result_};
    result_.reset();

    release_ready_ = true;

    return event;
  }

  if (std::exchange(release_ready_, false))
    return device_event{std::exchange(sequence_, 0), device_release{}};

  return std::nullopt;
}

} // namespace sched_flow::io::uring

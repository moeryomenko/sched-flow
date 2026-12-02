#include "block_discard.hpp"

#include "ring.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <string_view>
#include <utility>

namespace sched_flow::io::uring {
namespace {
std::string_view read_attribute(char const *path,
                                std::array<char, 64> &buffer) noexcept {
  const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return {};
  const auto size = ::read(fd, buffer.data(), buffer.size());
  static_cast<void>(::close(fd));
  if (size <= 0 || static_cast<std::size_t>(size) >= buffer.size())
    return {};
  std::string_view value(buffer.data(), static_cast<std::size_t>(size));
  const auto end = value.find_last_not_of(" \n");
  return end == std::string_view::npos ? std::string_view{}
                                       : value.substr(0, end + 1);
}
} // namespace

block_discard_provider::~block_discard_provider() { close(); }

int block_discard_provider::open(resource_identity target) noexcept {
  if (!target.valid())
    return EINVAL;
  constexpr auto block = "/sys/class/block/nvme0n1/dev";
  std::array<char, 64> buffer{};
  if (read_attribute("/sys/class/block/nvme0n1/device/serial", buffer) !=
          discard_fixture::serial ||
      read_attribute("/sys/class/block/nvme0n1/device/model", buffer) !=
          "QEMU NVMe Ctrl")
    return ENODEV;

  const auto max = read_attribute(
      "/sys/class/block/nvme0n1/queue/discard_max_bytes", buffer);
  if (max.empty())
    return EOPNOTSUPP;
  std::uint64_t max_bytes{};
  const auto parsed =
      std::from_chars(max.data(), max.data() + max.size(), max_bytes);
  if (parsed.ec != std::errc{} || parsed.ptr != max.data() + max.size() ||
      max_bytes < discard_fixture::window.bytes)
    return EOPNOTSUPP;

  fd_ = ::open(discard_fixture::node, O_RDWR | O_EXCL | O_CLOEXEC | O_NOFOLLOW);
  if (fd_ < 0)
    return errno;
  struct stat status{};
  std::array<char, 32> device{};
  if (::fstat(fd_, &status) != 0 || !S_ISBLK(status.st_mode) ||
      std::snprintf(device.data(), device.size(), "%u:%u",
                    major(status.st_rdev), minor(status.st_rdev)) <= 0 ||
      read_attribute(block, buffer) != device.data() ||
      ::lseek(fd_, 0, SEEK_END) !=
          static_cast<off_t>(discard_fixture::capacity)) {
    close();
    return ENODEV;
  }
  target_ = target;
  return 0;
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
  if (request.target != target_ || request.command != device_command::discard ||
      request.range != discard_fixture::window)
    return std::make_error_code(std::errc::permission_denied);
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

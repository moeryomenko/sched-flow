#pragma once

#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace storage_fixture {

struct unsupported : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class scratch_directory {
public:
  explicit scratch_directory(char const *path)
      : fd_(::open(path, O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)) {
    if (fd_ < 0)
      throw std::runtime_error("cannot open scratch directory");
    try {
      struct stat status{};
      if (::fstat(fd_, &status) != 0)
        throw std::runtime_error("cannot identify scratch filesystem");

      device_ = status.st_dev;
      name_ =
          std::to_string(major(device_)) + ":" + std::to_string(minor(device_));
      if (!std::filesystem::exists(std::filesystem::path("/sys/dev/block") /
                                   name_))
        throw unsupported(
            "scratch filesystem has no verified block-device mapping");
    } catch (...) {
      ::close(fd_);
      throw;
    }
  }

  scratch_directory(scratch_directory const &) = delete;
  scratch_directory &operator=(scratch_directory const &) = delete;
  ~scratch_directory() { ::close(fd_); }

  auto device() const noexcept -> std::string const & { return name_; }

  auto anonymous_file(bool direct = false) const -> int {
    const auto flags = O_TMPFILE | O_RDWR | O_CLOEXEC | (direct ? O_DIRECT : 0);
    const auto fd = ::openat(fd_, ".", flags, 0600);
    if (fd < 0 && (errno == EOPNOTSUPP || errno == EINVAL || errno == ENOSYS))
      throw unsupported(
          "filesystem does not support requested anonymous file mode");
    if (fd < 0)
      throw std::runtime_error("unable to create anonymous scratch file");

    struct stat created{};
    if (::fstat(fd, &created) != 0 || !S_ISREG(created.st_mode) ||
        created.st_nlink != 0 || created.st_dev != device_) {
      ::close(fd);
      throw std::runtime_error("scratch file identity check failed");
    }
    return fd;
  }

private:
  int fd_;
  dev_t device_{};
  std::string name_;
};

} // namespace storage_fixture

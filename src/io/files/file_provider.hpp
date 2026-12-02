#pragma once

#include <sched-flow/files.hpp>

#include "native.hpp"

namespace sched_flow::io::files {
struct file_profile {
  uring::positional_file positional;
  unsigned access;
  bool direct;
};

[[nodiscard]] auto inspect_file(int fd) noexcept
    -> std::expected<file_profile, io_error>;

// Provider setup entry point. On success the control takes exclusive
// ownership of fd; on failure the caller retains it.
[[nodiscard]] auto attach(uring::native_service &service, int fd,
                          bool require_direct = false)
    -> std::expected<file_handle, io_error>;
[[nodiscard]] auto resource(file_handle const &file) noexcept
    -> uring::native_resource *;
} // namespace sched_flow::io::files

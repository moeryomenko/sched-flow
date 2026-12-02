#pragma once

#include <sched-flow/files.hpp>

namespace sched_flow::io::uring {
class native_service;
}

namespace sched_flow::io::files {
// Provider setup entry point. On success the control takes exclusive
// ownership of fd; on failure the caller retains it.
[[nodiscard]] auto attach(uring::native_service &service, int fd)
    -> std::expected<file_handle, io_error>;
} // namespace sched_flow::io::files

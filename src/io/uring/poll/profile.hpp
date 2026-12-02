#pragma once

#include <sched-flow/linux_uring.hpp>

#include <liburing.h>

namespace sched_flow::io::uring::poll {

bool valid(linux_uring::polling_options const &, unsigned cq_entries) noexcept;
bool enabled(linux_uring::polling_options const &) noexcept;
bool qualified(linux_uring::polling_options const &) noexcept;
bool supports_minimum_wait(unsigned features) noexcept;
int wait(io_uring &, unsigned completions, unsigned microseconds,
         __kernel_timespec &) noexcept;

// Requires a live issuer pool. Read the actual settings separately because
// the update returns the old ceilings and the kernel can clamp the request.
int configure_workers(io_uring &, linux_uring::io_worker_limits requested,
                      linux_uring::io_worker_limits &effective) noexcept;

} // namespace sched_flow::io::uring::poll

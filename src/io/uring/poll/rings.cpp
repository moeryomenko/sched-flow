#include "ring.hpp"

#include <poll.h>

#include <cerrno>

namespace sched_flow::io::uring {
std::expected<void, startup_error>
ring_owner::start_storage(ring_manifest &manifest) noexcept {
  io_uring_params params{};
  params.flags = IORING_SETUP_IOPOLL | IORING_SETUP_SINGLE_ISSUER |
                 IORING_SETUP_R_DISABLED;
  const int setup =
      io_uring_queue_init_params(config_.entries, &storage_, &params);
  if (setup < 0)
    return std::unexpected(startup_error{startup_stage::setup, -setup});

  storage_live_ = true;
  manifest.storage_setup_flags = params.flags;
  manifest.storage_features = params.features;
  if (!(params.flags & IORING_SETUP_IOPOLL) ||
      (params.flags & IORING_SETUP_SQPOLL) ||
      !(params.features & IORING_FEAT_NODROP))
    return std::unexpected(
        startup_error{startup_stage::polling_profile, EOPNOTSUPP});
  if (service_ && params.cq_entries < service_->completion_burst())
    return std::unexpected(startup_error{startup_stage::configuration, ENOSPC});
  const int enabled = io_uring_enable_rings(&storage_);
  if (enabled < 0)
    return std::unexpected(startup_error{startup_stage::enable, -enabled});

  const int progress = io_uring_get_events(&storage_);
  if (progress < 0)
    return std::unexpected(
        startup_error{startup_stage::polling_profile, -progress});

  manifest.polling.iopoll = true;

  return {};
}

int ring_owner::probe_sqpoll_wake() noexcept {
  // The submit result cannot prove asynchronous consumption. Exercise the
  // real eventfd wake and observe its completion before exposing the ring.
  signal();

  io_uring_cqe *entry = nullptr;

  __kernel_timespec timeout{1, 0};

  const int waited = io_uring_wait_cqe_timeout(&ring_, &entry, &timeout);
  if (waited < 0)
    return waited;
  if (entry->user_data != poll_id_ || entry->flags || entry->res != POLLIN)
    return entry->res < 0 ? entry->res : -EIO;
  io_uring_cqe_seen(&ring_, entry);
  drain_notifier();
  if (!prepare_poll())
    return -ENOSPC;
  const int rearmed = io_uring_submit(&ring_);
  if (rearmed < 0)
    return rearmed;

  submissions_.observe_flush(ring_.sq.sqe_head);

  return 0;
}

bool ring_owner::can_cancel(std::uint64_t ticket) const noexcept {
  // The selected IOPOLL interface does not use ASYNC_CANCEL. An SQE on the
  // companion cannot address another ring. Record stop, block further
  // suffixes and drain the already-committed target instead.
  return !(ticket & storage_lane_bit);
}

} // namespace sched_flow::io::uring

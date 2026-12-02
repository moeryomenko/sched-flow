#include "profile.hpp"

#include <cerrno>
#include <limits>

namespace sched_flow::io::uring::poll {
bool valid(linux_uring::polling_options const &options,
           unsigned cq_entries) noexcept {
  const auto idle = options.sqpoll_idle.count();
  const auto delay = options.minimum_wait.delay.count();
  const auto batch = options.minimum_wait.completions;
  const auto workers = options.workers;
  constexpr auto max_unsigned = std::numeric_limits<unsigned>::max();
  constexpr auto max_batch_delay = std::chrono::microseconds{1000};
  constexpr auto max_worker_limit = std::numeric_limits<int>::max();
  return idle >= 0 && idle <= max_unsigned && !(idle && options.iopoll) &&
         (!options.separate_batch_issuer ||
          (batch && batch <= 8 && !idle && !options.iopoll && !workers)) &&
         ((delay == 0 && batch == 0) ||
          (delay > 0 && options.minimum_wait.delay <= max_batch_delay &&
           batch >= 2 && batch <= cq_entries)) &&
         (!workers || (workers->bounded && workers->unbounded &&
                       workers->bounded <= max_worker_limit &&
                       workers->unbounded <= max_worker_limit));
}

bool enabled(linux_uring::polling_options const &options) noexcept {
  return options.sqpoll_idle.count() || options.iopoll ||
         options.minimum_wait.completions || options.workers;
}

bool qualified(linux_uring::polling_options const &options) noexcept {
  const auto idle = options.sqpoll_idle;
  const auto workers = options.workers;
  return !options.iopoll &&
         (!options.minimum_wait.completions || options.separate_batch_issuer) &&
         (idle.count() == 0 || idle == std::chrono::milliseconds{1}) &&
         (!workers || (workers->bounded == 2 && workers->unbounded == 1));
}

bool supports_minimum_wait(unsigned features) noexcept {
#ifdef IORING_FEAT_MIN_TIMEOUT
  return features & IORING_FEAT_MIN_TIMEOUT;
#else
  static_cast<void>(features);
  return false;
#endif
}

int wait(io_uring &ring, unsigned completions, unsigned microseconds,
         __kernel_timespec &timeout) noexcept {
  io_uring_cqe *entry = nullptr;
#ifdef IORING_FEAT_MIN_TIMEOUT
  return io_uring_wait_cqes_min_timeout(&ring, &entry, completions, &timeout,
                                        microseconds, nullptr);
#else
  static_cast<void>(ring);
  static_cast<void>(completions);
  static_cast<void>(microseconds);
  static_cast<void>(timeout);
  static_cast<void>(entry);
  return -EOPNOTSUPP;
#endif
}

int configure_workers(io_uring &ring, linux_uring::io_worker_limits requested,
                      linux_uring::io_worker_limits &effective) noexcept {
  unsigned values[]{requested.bounded, requested.unbounded};
  const int set = io_uring_register_iowq_max_workers(&ring, values);
  if (set < 0)
    return set;
  values[0] = values[1] = 0;
  const int get = io_uring_register_iowq_max_workers(&ring, values);
  if (get < 0)
    return get;
  if (!values[0] || !values[1])
    return -EOPNOTSUPP;
  if (values[0] > requested.bounded || values[1] > requested.unbounded)
    return -ERANGE;
  effective = {values[0], values[1]};
  return 0;
}
} // namespace sched_flow::io::uring::poll

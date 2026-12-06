#include "batch_issuer.hpp"

#include "profile.hpp"
#include "ring.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <system_error>
#include <utility>

namespace sched_flow::io::uring::poll {
#ifdef SCHED_FLOW_TEST_BATCH_SELECTION
void test_before_batch_selection() noexcept;
#endif

namespace {
constexpr unsigned notifier_id = 1, notifier_cancel_id = 2;
constexpr unsigned sq_depth = 32, cq_depth = 64, budget = 32;

bool retry(int result) noexcept {
  return result == -EINTR || result == -EAGAIN || result == -EBUSY;
}

bool drain_eventfd(int fd) noexcept {
  std::uint64_t value{};
  for (;;) {
    const auto result = ::read(fd, &value, sizeof(value));
    if (result == sizeof(value))
      return true;
    if (result < 0 && errno == EAGAIN)
      return false;
    if (result >= 0 || errno != EINTR)
      control_failure("batch issuer eventfd read", result < 0 ? errno : EIO);
  }
}
} // namespace

batch_issuer::batch_issuer(void (*notify_owner)(void *) noexcept, void *owner,
                           linux_uring::minimum_wait_batch batch) noexcept
    : notify_owner_{notify_owner}, owner_{owner}, batch_{batch} {}

batch_issuer::~batch_issuer() {
  if (thread_.joinable()) {
    if (!startup_error_) {
      closing_.store(true, std::memory_order_release);
      signal(work);
    }

    thread_.join();
  }

  if (notifier_ >= 0)
    static_cast<void>(::close(notifier_));
}

int batch_issuer::start(linux_uring::polling_capabilities &caps) noexcept {
  notifier_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (notifier_ < 0)
    return errno;
  try {
    thread_ = std::thread([this] { run(); });
  } catch (std::system_error const &error) {
    return error.code().value();
  } catch (std::bad_alloc const &) {
    return ENOMEM;
  }
  ready_.wait();

  if (startup_error_)
    return startup_error_;

  caps.batch_issuer_threads = 1;
  caps.batch_sq_entries = sq_entries_;
  caps.batch_cq_entries = cq_entries_;
  caps.batch_bridge_entries = bridge_entries;

  return 0;
}

std::optional<std::uint64_t>
batch_issuer::commit(io_uring_sqe const &sqe) noexcept {
  if (issued_ == std::numeric_limits<std::uint64_t>::max())
    control_failure("batch submission ticket exhausted");

  request record{.sqe = {}, .ticket = issued_ + 1};

  std::memcpy(record.sqe.data(), &sqe, sizeof(sqe));

  if (!requests_.push(record))
    control_failure("batch request bridge exceeds native credits");

  flush_pending_ = true;

  return ++issued_;
}

bool batch_issuer::published(std::uint64_t ticket) const noexcept {
  return ticket != 0 && ticket <= consumed_.load(std::memory_order_acquire);
}

bool batch_issuer::await_publication(std::uint64_t ticket) noexcept {
  if (ticket != owner_ack_interest_) {
    owner_ack_interest_ = ticket;
    ack_interest_.store(ticket, std::memory_order_seq_cst);
  }
  // The helper publishes before checking interest. The single SC order
  // makes it impossible both to miss the interest and miss its prefix.
  return ticket != 0 && ticket <= consumed_.load(std::memory_order_seq_cst);
}

void batch_issuer::flush() noexcept {
  if (std::exchange(flush_pending_, false)) {
    ready_ticket_.store(issued_, std::memory_order_release);
    signal(work);
  }
}

void batch_issuer::begin_turn() noexcept {
  owner_epoch_ += 8;
  if (!owner_epoch_)
    control_failure("batch park epoch exhausted");

  auto prior = permission_.load(std::memory_order_acquire);
  // Never bank another grant while a previous native wait is in progress.
  while (!permission_.compare_exchange_weak(
      prior, owner_epoch_ | ((prior & waiting) ? waiting : selecting),
      std::memory_order_acq_rel)) {
  }
}

void batch_issuer::permit(clock::time_point deadline) noexcept {
  auto selecting_epoch = owner_epoch_ | selecting;
  if (permission_.load(std::memory_order_acquire) != selecting_epoch)
    return;

  cutoff_.store(deadline, std::memory_order_release);

  if (permission_.compare_exchange_strong(
          selecting_epoch, owner_epoch_ | permitted, std::memory_order_acq_rel))
    signal(grant);
}

void batch_issuer::inhibit() noexcept {
  permission_.fetch_and(~grant_mask, std::memory_order_acq_rel);
}

void batch_issuer::signal(wake_flag cause) noexcept {
  auto state = wake_.load(std::memory_order_relaxed);

  bool notify;
  do {
    notify = (state & cause) && !(state & signalled);
    // Even an unarmed publication is a release RMW. The helper's acquire
    // arm then sees its published state, or this RMW sees the arm and
    // commits the write. Only the producer that claims the arm writes.
  } while (!wake_.compare_exchange_weak(state, notify ? signalled : state,
                                        std::memory_order_acq_rel,
                                        std::memory_order_relaxed));
  if (!notify)
    return;

  constexpr std::uint64_t one = 1;
  for (;;) {
    const auto result = ::write(notifier_, &one, sizeof(one));
    if (result == sizeof(one) || (result < 0 && errno == EAGAIN))
      return;
    if (result >= 0 || errno != EINTR)
      control_failure("batch issuer eventfd write", result < 0 ? errno : EIO);
  }
}

void batch_issuer::run() noexcept {
  io_uring ring{};

  io_uring_params params{};
  params.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
                 IORING_SETUP_CQSIZE;
  params.cq_entries = cq_depth;

  const auto initialized = io_uring_queue_init_params(sq_depth, &ring, &params);
  if (initialized < 0) {
    startup_error_ = -initialized;

    ready_.count_down();

    return;
  }

  struct ring_scope {
    io_uring &ring;
    ~ring_scope() { io_uring_queue_exit(&ring); }
  } guard{ring};
  if (!(params.features & IORING_FEAT_NODROP) ||
      !(params.features & IORING_FEAT_EXT_ARG) ||
      !supports_minimum_wait(params.features) || params.cq_entries < cq_depth) {
    startup_error_ = EOPNOTSUPP;
  } else {
    __kernel_timespec timeout{0, 100'000};
    const int waited = wait(ring, 2, 1, timeout);
    if (waited != -ETIME)
      startup_error_ = waited < 0 ? -waited : EIO;
  }
  if (!startup_error_) {
    auto *sqe = io_uring_get_sqe(&ring);
    io_uring_prep_poll_add(sqe, notifier_, POLLIN);
    sqe->user_data = notifier_id;

    const auto submitted = io_uring_submit(&ring);
    const auto progressed = submitted == 1  ? io_uring_get_events(&ring)
                            : submitted < 0 ? submitted
                                            : -EIO;
    if (progressed < 0 || io_uring_cq_ready(&ring))
      startup_error_ = progressed < 0 ? -progressed : EOPNOTSUPP;
  }
  sq_entries_ = params.sq_entries;
  cq_entries_ = params.cq_entries;

  ready_.count_down();

  if (startup_error_)
    return;

  std::array<std::uint64_t, bridge_entries> management{};

  unsigned active_data = 0, active_management = 0;

  std::uint64_t staged = 0;

  bool poll_live = true, retiring = false, cancel_live = false;
  for (;;) {
    bool owner_progress = false;
    for (unsigned i = 0; i != budget && io_uring_cq_ready(&ring); ++i) {
      io_uring_cqe *entry{};
      if (io_uring_peek_batch_cqe(&ring, &entry, 1) != 1)
        control_failure("batch issuer missing CQ entry");

      const completion event{entry->user_data, entry->flags, entry->res};
      io_uring_cqe_seen(&ring, entry);
      if (event.id == notifier_id && poll_live && !event.flags) {
        poll_live = false;
        if (event.result == POLLIN) {
          // A claim survives disarming and rearming until its write has
          // actually been read. An older CQE is only a wake hint: it
          // cannot clear a new claim, and the next arm rechecks state.
          if (drain_eventfd(notifier_))
            wake_.fetch_and(~signalled, std::memory_order_relaxed);
        } else if (!retiring || event.result != -ECANCELED)
          control_failure("batch issuer poll result", event.result);
      } else if (event.id == notifier_cancel_id && cancel_live &&
                 !event.flags) {
        cancel_live = false;
        if (event.result != 0 && event.result != -ENOENT &&
            event.result != -EALREADY)
          control_failure("batch issuer poll cancellation", event.result);
      } else if (event.id & native_id_bit) {
        const auto managed = std::ranges::find(management, event.id);
        if (managed != management.end()) {
          *managed = 0;
          --active_management;
        } else if (active_data) {
          --active_data;
        } else {
          control_failure("unexpected batch FILE completion");
        }

        if (!completions_.push(event))
          control_failure("batch completion bridge exceeds native credits");

        owner_progress = true;
      } else {
        control_failure("invalid batch completion identity");
      }
    }

    // Finish any short enter before inserting a private poll SQE. This keeps
    // the kernel SQ head directly comparable to the bridged ticket prefix.
    bool progress_ok = true;

    if (io_uring_sq_ready(&ring)) {
      const auto result = io_uring_submit(&ring);
      if (result < 0 && !retry(result))
        control_failure("batch issuer SQ submission", -result);

      const auto prefix = staged - io_uring_sq_ready(&ring);

      const auto prior = consumed_.exchange(prefix, std::memory_order_seq_cst);
      if (prior != prefix) {
        const auto interest = ack_interest_.load(std::memory_order_seq_cst);
        owner_progress |= prior < interest && interest <= prefix;
      }

      progress_ok = !io_uring_sq_ready(&ring);
    }

    if (owner_progress)
      notify_owner_(owner_);

    if (!progress_ok)
      continue;

    if (closing_.load(std::memory_order_acquire) && !retiring) {
      if (active_data || active_management || requests_.pending())
        control_failure("closing batch issuer before native retirement");

      retiring = true;

      if (poll_live) {
        auto *sqe = io_uring_get_sqe(&ring);
        io_uring_prep_cancel64(sqe, notifier_id, 0);
        sqe->user_data = notifier_cancel_id;
        cancel_live = true;
      }
    } else if (!retiring && !poll_live) {
      auto *sqe = io_uring_get_sqe(&ring);
      io_uring_prep_poll_add(sqe, notifier_, POLLIN);
      sqe->user_data = notifier_id;
      poll_live = true;
    }
    // Only the private poll or its cancel can be pending here. Publish it
    // separately so it never consumes an application submission ticket.
    while (io_uring_sq_ready(&ring)) {
      const auto result = io_uring_submit(&ring);
      if (result < 0 && !retry(result))
        control_failure("batch issuer wake submission", -result);
    }

    if (retiring && !poll_live && !cancel_live)
      return;

    request record{};

    const auto ready_ticket = ready_ticket_.load(std::memory_order_acquire);
    while (staged != ready_ticket && io_uring_sq_space_left(&ring)) {
      if (!requests_.pop(record) || record.ticket != staged + 1)
        control_failure("batch issuer missing bridged request");

      auto *sqe = io_uring_get_sqe(&ring);

      std::memcpy(sqe, record.sqe.data(), record.sqe.size());
      if (sqe->opcode == IORING_OP_READ || sqe->opcode == IORING_OP_WRITE) {
        ++active_data;
      } else {
        const auto slot = std::ranges::find(management, std::uint64_t{0});
        if (slot == management.end())
          control_failure("batch management bound exceeded");

        *slot = sqe->user_data;
        ++active_management;
      }

      staged = record.ticket;
    }
    if (io_uring_sq_ready(&ring))
      continue;

    const int events = io_uring_get_events(&ring);
    if (events < 0 && !retry(events))
      control_failure("batch issuer deferred progress", -events);

    if (IO_URING_READ_ONCE(*ring.sq.kdropped) ||
        IO_URING_READ_ONCE(*ring.cq.koverflow))
      control_failure("batch issuer lost native entries");

    if (events < 0 || io_uring_cq_ready(&ring))
      continue;

    const bool eligible =
        !retiring && !active_management && active_data >= batch_.completions;
    const auto arm = retiring ? 0u : work | (eligible ? grant : 0u);

    const auto prior = wake_.fetch_or(arm, std::memory_order_acq_rel);
    if ((!retiring && closing_.load(std::memory_order_acquire)) ||
        staged != ready_ticket_.load(std::memory_order_acquire) ||
        io_uring_cq_ready(&ring)) {
      wake_.fetch_and(signalled, std::memory_order_relaxed);
      continue;
    }

    io_uring_cqe *entry{};

    int waited;
#ifdef SCHED_FLOW_TEST_BATCH_SELECTION
    if (eligible)
      test_before_batch_selection();
#endif
    auto permission = eligible && !(prior & signalled)
                          ? permission_.load(std::memory_order_acquire)
                          : 0;
    const auto cutoff =
        (permission & grant_mask) == permitted
            ? std::optional{cutoff_.load(std::memory_order_acquire)}
            : std::nullopt;
    // Close grant interest in the same modification order as the producer's
    // claim. If a notification won, drain it with the one-CQE path before
    // spending the permit. Work/stop can still claim the arm independently.
    const bool batch_selected =
        cutoff && clock::now() + batch_.delay < *cutoff &&
        !(wake_.fetch_and(~grant, std::memory_order_acq_rel) & signalled);
    if (batch_selected) {
      if (!permission_.compare_exchange_strong(
              permission, (permission & ~grant_mask) | waiting,
              std::memory_order_acq_rel)) {
        // The selected epoch changed. Re-arm and recheck so a newer grant
        // published with grant interest closed cannot strand us asleep.
        wake_.fetch_and(signalled, std::memory_order_relaxed);
        continue;
      }

      const auto remaining = *cutoff - clock::now();
      if (remaining <= batch_.delay ||
          staged != ready_ticket_.load(std::memory_order_acquire) ||
          closing_.load(std::memory_order_acquire)) {
        wake_.fetch_and(signalled, std::memory_order_relaxed);
        permission_.fetch_and(~waiting, std::memory_order_acq_rel);

        continue;
      }

      const auto ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(remaining)
              .count();
      __kernel_timespec timeout{ns / 1'000'000'000, ns % 1'000'000'000};
      waited = wait(ring, batch_.completions,
                    static_cast<unsigned>(batch_.delay.count()), timeout);
    } else {
      waited = io_uring_wait_cqe(&ring, &entry);
    }

    wake_.fetch_and(signalled, std::memory_order_relaxed);

    if (batch_selected)
      permission_.fetch_and(~waiting, std::memory_order_acq_rel);
    if (waited < 0 && waited != -ETIME && !retry(waited))
      control_failure("batch issuer GETEVENTS wait", -waited);
  }
}

} // namespace sched_flow::io::uring::poll

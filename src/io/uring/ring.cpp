#include "ring.hpp"

#include "accept/batch.hpp"
#include "baseline.hpp"
#include "bundle/batch.hpp"
#include "poll/batch_issuer.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <utility>

namespace sched_flow::io::uring {
#ifdef SCHED_FLOW_TEST_BATCH_SELECTION
void test_before_reverse_park() noexcept;
void test_after_reverse_progress() noexcept;
#endif

namespace {
constexpr unsigned requested_setup_flags = IORING_SETUP_SINGLE_ISSUER |
                                           IORING_SETUP_DEFER_TASKRUN |
                                           IORING_SETUP_R_DISABLED;
constexpr unsigned required_features = IORING_FEAT_NODROP | IORING_FEAT_EXT_ARG;
constexpr std::uint64_t wake_cancel = 1;

auto kernel_timeout(clock::duration remaining) noexcept -> __kernel_timespec {
  const auto seconds =
      std::chrono::duration_cast<std::chrono::seconds>(remaining);
  const auto nanoseconds =
      std::chrono::duration_cast<std::chrono::nanoseconds>(remaining - seconds);
  return {seconds.count(), nanoseconds.count()};
}
} // namespace

[[noreturn]] void control_failure(const char *action, int error) noexcept {
  std::array<char, 128> message{};
  const int length = std::snprintf(message.data(), message.size(),
                                   "sched-flow ring: %s (%d)\n", action, error);
  if (length > 0 && static_cast<std::size_t>(length) < message.size()) {
    static_cast<void>(::write(STDERR_FILENO, message.data(),
                              static_cast<std::size_t>(length)));
  }
  std::abort();
}

namespace {
bool retry_enter(int result) noexcept {
  return result == -EINTR || result == -EAGAIN || result == -EBUSY;
}
} // namespace

ring_owner::ring_owner(ring_config config) noexcept
    : config_{config}, owner_{std::this_thread::get_id()},
      commands_{config.commands} {}

ring_owner::~ring_owner() {
  check_owner();
  if (started_ && !closed_) {
    control_failure("owner destroyed before close");
  }
  if (service_ || client_)
    control_failure("owner destroyed with attached service");
}

void ring_owner::check_owner() const noexcept {
  if (std::this_thread::get_id() != owner_) {
    control_failure("ring operation outside owner thread");
  }
}

std::expected<ring_manifest, startup_error>
ring_owner::start(baseline_pin pin, bool probe_bundles) noexcept {
  return start_impl(pin, false, probe_bundles);
}

std::expected<ring_manifest, startup_error>
ring_owner::start_device(baseline_pin pin, resource_identity target) noexcept {
  return start_impl(pin, false, false, nullptr, false, target);
}

std::error_code
ring_owner::submit_device(device_request const &request) noexcept {
  check_owner();
  if (!device_)
    return std::make_error_code(std::errc::operation_not_supported);
  if (commands_sealed_)
    return std::make_error_code(std::errc::operation_canceled);
  return device_->submit(request);
}

std::optional<device_result> ring_owner::poll_device() noexcept {
  check_owner();
  return device_ ? device_->poll() : std::nullopt;
}

std::uint64_t ring_owner::device_active_bytes() const noexcept {
  check_owner();
  return device_ ? device_->active_bytes() : 0;
}

std::expected<unsigned, std::error_code>
ring_owner::clone_source_count() const noexcept {
  check_owner();
  if (qualified_process_ != ::getpid() || commands_sealed_)
    return std::unexpected(
        std::make_error_code(std::errc::operation_not_supported));
  if (in_turn_)
    return std::unexpected(
        std::make_error_code(std::errc::device_or_resource_busy));
  return registrations_.clone_source_count();
}

std::expected<ring_manifest, startup_error>
ring_owner::start_cloned(ring_owner &source) noexcept {
  if (const auto count = source.clone_source_count(); !count)
    return std::unexpected(startup_error{startup_stage::fixed_registration,
                                         count.error().value()});
  return start_impl(baseline_pin{baseline_release, baseline_build}, false,
                    false, &source);
}

std::expected<ring_manifest, startup_error>
ring_owner::start_development_probe(bool enable_zero_copy_send,
                                    bool enable_bundles) noexcept {
  return start_impl(std::nullopt, enable_zero_copy_send, enable_bundles);
}

std::expected<ring_manifest, startup_error>
ring_owner::start_polling_probe(baseline_pin pin) noexcept {
  return start_impl(pin, false, false, nullptr, true);
}

std::expected<ring_manifest, startup_error>
ring_owner::start_impl(std::optional<baseline_pin> pin,
                       bool enable_zero_copy_send, bool enable_bundles,
                       ring_owner *source, bool polling_probe,
                       std::optional<resource_identity> device) noexcept {
  check_owner();
  if (started_ || closed_ || commands_sealed_ || config_.entries < 2 ||
      !config_.commands || config_.commands > publication_gate::max_capacity ||
      !config_.budgets.valid() ||
      (config_.direct_files &&
       (!pin || config_.direct_files != direct_accept::slots)) ||
      !poll::valid(config_.polling, std::numeric_limits<unsigned>::max())) {
    return std::unexpected(startup_error{startup_stage::configuration, EINVAL});
  }
  if (poll::enabled(config_.polling) &&
      (config_.fixed.files || config_.fixed.buffers || config_.direct_files ||
       client_ || enable_zero_copy_send))
    return std::unexpected(
        startup_error{startup_stage::polling_profile, EOPNOTSUPP});
  if (pin && !polling_probe && !poll::qualified(config_.polling))
    return std::unexpected(
        startup_error{startup_stage::polling_profile, EOPNOTSUPP});

  ring_manifest manifest{};
  if (::uname(&manifest.kernel) < 0) {
    return std::unexpected(
        startup_error{startup_stage::kernel_identity, errno});
  }
  if (pin && (pin->kernel_release != baseline_release ||
              pin->kernel_build != baseline_build ||
              baseline_machine != manifest.kernel.machine ||
              baseline_release != manifest.kernel.release ||
              baseline_build != manifest.kernel.version)) {
    return std::unexpected(startup_error{startup_stage::baseline_provisioning});
  }
  manifest.development = !pin || polling_probe;
  manifest.liburing_major = io_uring_major_version();
  manifest.liburing_minor = io_uring_minor_version();
  if (IO_URING_VERSION_MAJOR != SCHED_FLOW_URING_MAJOR ||
      IO_URING_VERSION_MINOR != SCHED_FLOW_URING_MINOR ||
      manifest.liburing_major != SCHED_FLOW_URING_MAJOR ||
      manifest.liburing_minor != SCHED_FLOW_URING_MINOR ||
      (pin && (manifest.liburing_major != baseline_liburing_major ||
               manifest.liburing_minor != baseline_liburing_minor))) {
    return std::unexpected(startup_error{startup_stage::liburing_identity});
  }

  notifier_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (notifier_ < 0) {
    return std::unexpected(startup_error{startup_stage::notifier, errno});
  }
  const auto fail = [this](startup_stage stage, int error = 0,
                           int opcode = -1) {
    release_native();
    registrations_.abandon_startup();
    return std::unexpected(startup_error{stage, error, opcode});
  };
  io_uring_params params{};
  params.flags = requested_setup_flags;
  if (config_.polling.sqpoll_idle.count()) {
    params.flags = IORING_SETUP_SQPOLL | IORING_SETUP_R_DISABLED;
    params.sq_thread_idle =
        static_cast<unsigned>(config_.polling.sqpoll_idle.count());
  }
  if (config_.cq_entries) {
    params.flags |= IORING_SETUP_CQSIZE;
    params.cq_entries = config_.cq_entries;
  }
  const int setup =
      io_uring_queue_init_params(config_.entries, &ring_, &params);
  if (setup < 0) {
    return fail(startup_stage::setup, -setup);
  }
  ring_live_ = true;
  manifest.setup_flags = params.flags;
  manifest.features = params.features;
  manifest.polling.sqpoll = (params.flags & IORING_SETUP_SQPOLL) != 0;
  if ((params.flags & IORING_SETUP_IOPOLL) ||
      manifest.polling.sqpoll != (config_.polling.sqpoll_idle.count() != 0))
    return fail(startup_stage::polling_profile, EOPNOTSUPP);
  const auto native_burst = service_ ? service_->completion_burst() : 2;
  if (config_.polling.separate_batch_issuer &&
      (!config_.allow_batch_issuer || !service_ || device ||
       native_burst > poll::batch_issuer::bridge_entries))
    return fail(startup_stage::polling_profile, EOPNOTSUPP);
  const auto client_burst = client_ ? client_->completion_burst() : 0;
  const auto burst = native_burst + client_burst + config_.fixed.files +
                     config_.fixed.buffers + device.has_value();
  if (params.cq_entries < burst || params.cq_entries < config_.cq_entries)
    return fail(startup_stage::configuration, ENOSPC);
  if ((params.features & required_features) != required_features) {
    return fail(startup_stage::features);
  }
  if (!poll::valid(config_.polling, params.cq_entries))
    return fail(startup_stage::configuration, EINVAL);
  if (config_.polling.minimum_wait.completions &&
      !poll::supports_minimum_wait(params.features))
    return fail(startup_stage::minimum_wait, EOPNOTSUPP);

  constexpr auto opcodes = 256;
  alignas(io_uring_probe)
      std::array<std::byte,
                 sizeof(io_uring_probe) + opcodes * sizeof(io_uring_probe_op)>
          probe_bytes{};
  auto *probe = ::new (probe_bytes.data()) io_uring_probe;
  if (const auto status = io_uring_register_probe(&ring_, probe, opcodes);
      status < 0)
    return fail(startup_stage::opcode_probe, -status);
  for (std::size_t i = 0; i != mandatory_opcodes.size(); ++i) {
    auto opcode = mandatory_opcodes[i];
    if (!io_uring_opcode_supported(probe, opcode)) {
      return fail(startup_stage::missing_opcode, 0, opcode);
    }
    manifest.supported[i] = true;
  }
  if (config_.fixed.buffers) {
    for (const auto opcode : {IORING_OP_READ_FIXED, IORING_OP_WRITE_FIXED}) {
      if (!io_uring_opcode_supported(probe, opcode))
        return fail(startup_stage::missing_opcode, 0, opcode);
    }
  }
  if (config_.direct_files &&
      !io_uring_opcode_supported(probe, IORING_OP_FIXED_FD_INSTALL))
    return fail(startup_stage::missing_opcode, 0, IORING_OP_FIXED_FD_INSTALL);
  if (device) {
#ifdef BLOCK_URING_CMD_DISCARD
    if (!io_uring_opcode_supported(probe, IORING_OP_URING_CMD))
      return fail(startup_stage::missing_opcode, 0, IORING_OP_URING_CMD);
    if (const auto error = discard_provider_.open(*device))
      return fail(startup_stage::device_provisioning, error);
    device_.emplace(discard_provider_,
                    device_authorization{*device, device_command::discard,
                                         discard_fixture::window,
                                         discard_fixture::alignment});
    manifest.block_discard = true;
#else
    return fail(startup_stage::device_provisioning, EOPNOTSUPP);
#endif
  }
  if ((config_.fixed.files || config_.fixed.buffers) &&
      !(params.features & IORING_FEAT_RSRC_TAGS))
    return fail(startup_stage::features, EOPNOTSUPP);
  if (const auto error = registrations_.initialize(source != nullptr))
    return fail(startup_stage::fixed_registration, error);
  manifest.fixed = config_.fixed;
  const auto notifications =
      client_ ? client_->send_notification_capacity() : 0;
  manifest.zero_copy_send = enable_zero_copy_send && manifest.development &&
                            notifications &&
                            params.cq_entries >= burst + notifications &&
                            io_uring_opcode_supported(probe, IORING_OP_SEND_ZC);
#if defined(IORING_FEAT_RECVSEND_BUNDLE) && defined(IORING_RECVSEND_BUNDLE)
  // At most one frozen send group, whose positive continuation events each
  // consume at least one entry. A final error can follow the last continuation.
  const auto bundle_capacity = pin ? send_bundle_segments : send_bundle_leases;
  const auto extra = bundle_capacity - 1;
  manifest.bundles = enable_bundles && !enable_zero_copy_send && client_ &&
                     (params.features & IORING_FEAT_RECVSEND_BUNDLE) &&
                     params.cq_entries >= burst + extra;
#else
  static_cast<void>(enable_bundles);
#endif
  if (config_.polling.iopoll) {
    if (const auto storage = start_storage(manifest); !storage)
      return fail(storage.error().stage, storage.error().native_error);
  }
  const int enabled = io_uring_enable_rings(&ring_);
  if (enabled < 0) {
    return fail(startup_stage::enable, -enabled);
  }
  if (config_.direct_files && !direct_accept::probe(ring_))
    return fail(startup_stage::direct_accept, EOPNOTSUPP);
  if (!prepare_poll()) {
    return fail(startup_stage::wake_poll, ENOSPC);
  }
  const int submitted = io_uring_submit(&ring_);
  if (submitted < 0 || (!manifest.polling.sqpoll && submitted != 1)) {
    return fail(startup_stage::wake_poll, submitted < 0 ? -submitted : EIO);
  }
  if (manifest.polling.sqpoll) {
    if (const int error = probe_sqpoll_wake(); error)
      return fail(startup_stage::wake_poll, -error);
  } else {
    submissions_.observe(1, io_uring_sq_ready(&ring_), submitted);
  }
  const int progressed = io_uring_get_events(&ring_);
  if (progressed < 0) {
    return fail(startup_stage::wake_poll, -progressed);
  }
  // Before exposure no publisher could have made the eventfd readable.
  if (io_uring_cq_ready(&ring_)) {
    io_uring_cqe *entry = nullptr;
    const unsigned count = io_uring_peek_batch_cqe(&ring_, &entry, 1);
    return fail(startup_stage::wake_poll,
                count == 1 && entry->res < 0 ? -entry->res : EIO);
  }
  if (const auto batch = config_.polling.minimum_wait; batch.completions) {
    if (config_.polling.separate_batch_issuer) {
      try {
        batch_ = std::make_unique<poll::batch_issuer>(
            &ring_owner::batch_progress, this, batch);
      } catch (std::bad_alloc const &) {
        return fail(startup_stage::minimum_wait, ENOMEM);
      }
      if (const auto error = batch_->start(manifest.polling))
        return fail(startup_stage::minimum_wait, error);
    } else {
      __kernel_timespec timeout{0, 100'000};
      const int waited = poll::wait(ring_, 2, 1, timeout);
      if (waited != -ETIME)
        return fail(startup_stage::minimum_wait, waited < 0 ? -waited : EIO);
    }
    manifest.polling.minimum_wait = batch;
  }
  if (const auto workers = config_.polling.workers) {
    linux_uring::io_worker_limits effective{};
    const int configured = poll::configure_workers(ring_, *workers, effective);
    if (configured < 0)
      return fail(startup_stage::io_workers, -configured);
    manifest.polling.control_workers = effective;
    if (storage_live_) {
      const int configured =
          poll::configure_workers(storage_, *workers, effective);
      if (configured < 0)
        return fail(startup_stage::io_workers, -configured);
      manifest.polling.storage_workers = effective;
    }
  }
  // No fallible stage follows a successful clone: both native and userspace
  // registration claims are installed before the destination is published.
  if (source) {
    if (const auto error =
            registrations_.clone_buffers_from(source->registrations_))
      return fail(startup_stage::fixed_registration, error);
    manifest.cloned_buffers = true;
  }
  zero_copy_send_ = manifest.zero_copy_send;
#if defined(IORING_FEAT_RECVSEND_BUNDLE) && defined(IORING_RECVSEND_BUNDLE)
  send_bundle_capacity_ = manifest.bundles ? bundle_capacity : 0U;
#endif
  if (pin)
    qualified_process_ = ::getpid();
  started_ = true;
  online_.store(true, std::memory_order_release);
  return manifest;
}

bool ring_owner::zero_copy_send_enabled() const noexcept {
  check_owner();
  return zero_copy_send_;
}

bool ring_owner::direct_accept_enabled() const noexcept {
  check_owner();
  return started_ && config_.direct_files;
}

bool ring_owner::bundles_enabled() const noexcept {
  return send_bundle_capacity() != 0;
}

unsigned ring_owner::send_bundle_capacity() const noexcept {
  check_owner();
  return send_bundle_capacity_;
}

void ring_owner::release_native() noexcept {
  batch_.reset();
  device_.reset();
  discard_provider_.close();
  if (storage_live_) {
    io_uring_queue_exit(&storage_);
    storage_live_ = false;
  }
  if (ring_live_) {
    for (std::size_t i = 0; i != buffer_groups_.size(); ++i) {
      if (buffer_groups_[i].ring)
        close_buffer_group(static_cast<std::uint16_t>(i));
    }
    io_uring_queue_exit(&ring_);
    ring_live_ = false;
  }
  poll_live_ = false;
  submissions_ = {};
  if (notifier_ >= 0) {
    // Linux may already have released the descriptor when close returns EINTR.
    static_cast<void>(::close(notifier_));
    notifier_ = -1;
  }
}

auto ring_owner::open_buffer_group(std::uint16_t group, unsigned flags,
                                   unsigned entries) noexcept
    -> std::expected<io_uring_buf_ring *, int> {
  check_owner();
  if (!client_accepting() || group >= buffer_groups_.size() ||
      buffer_groups_[group].ring)
    control_failure("invalid socket buffer group registration");
  int error{};
  auto *buffer = io_uring_setup_buf_ring(&ring_, entries, group, flags, &error);
  if (!buffer)
    return std::unexpected(-error);
  buffer_groups_[group] = {buffer, entries};
  return buffer;
}

std::uint16_t ring_owner::buffer_group_head(std::uint16_t group) noexcept {
  check_owner();
  if (group >= buffer_groups_.size() || !buffer_groups_[group].ring)
    control_failure("invalid socket buffer group status");
#if defined(IORING_FEAT_RECVSEND_BUNDLE) && defined(IORING_RECVSEND_BUNDLE)
  std::uint16_t head{};
  if (const auto status = io_uring_buf_ring_head(&ring_, group, &head);
      status < 0)
    control_failure("querying socket buffer group", -status);
  return head;
#else
  control_failure("bundle group status without native interfaces");
#endif
}

void ring_owner::close_buffer_group(std::uint16_t group) noexcept {
  check_owner();
  if (!ring_live_ || group >= buffer_groups_.size() ||
      !buffer_groups_[group].ring)
    control_failure("invalid socket buffer group retirement");
  const auto removed = std::exchange(buffer_groups_[group], {});
  const auto result =
      io_uring_free_buf_ring(&ring_, removed.ring, removed.entries, group);
  if (result < 0)
    control_failure("retiring socket buffer group", -result);
}

bool ring_owner::post(command &record) noexcept {
  if (!online_.load(std::memory_order_acquire) || !publishers_.try_acquire()) {
    return false;
  }
  const bool accepted = commands_.reserve();
  if (accepted) {
    if (batch_)
      batch_->inhibit();
    commands_.publish(record);
    signal();
  }
  publishers_.release();
  return accepted;
}

bool ring_owner::notify() noexcept {
  if (!online_.load(std::memory_order_acquire) || !publishers_.try_acquire()) {
    return false;
  }
  signal();
  publishers_.release();
  return true;
}

void ring_owner::wake() noexcept { static_cast<void>(notify()); }

void ring_owner::bind(native_service *service) noexcept {
  check_owner();
  if (in_turn_ || (service && (service_ || started_ || closed_)))
    control_failure("invalid native service binding");
  service_ = service;
}

void ring_owner::bind_client(ring_client *client) noexcept {
  check_owner();
  if (in_turn_ || (client && (client_ || started_ || closed_)) ||
      (!client && client_ && !client_->quiescent()))
    control_failure("invalid ring client binding");
  client_ = client;
}

bool ring_owner::client_accepting() const noexcept {
  check_owner();
  return client_ && started_ && !commands_sealed_;
}

std::optional<std::uint64_t>
ring_owner::commit_client(io_uring_sqe const &sqe, bool management) noexcept {
  if (!client_ ||
      (sqe.user_data & (native_id_bit | client_id_bit)) != client_id_bit)
    control_failure("invalid ring client commitment");
  return commit(sqe, management);
}

bool ring_owner::client_published(std::uint64_t ticket) const noexcept {
  check_owner();
  return published(ticket);
}

std::optional<std::uint64_t> ring_owner::commit(io_uring_sqe const &sqe,
                                                bool management) noexcept {
  check_owner();
  if (!in_turn_ || (!service_ && !client_))
    control_failure("native commitment outside owner turn");
  if (batch_)
    return batch_->commit(sqe);
  return commit_sqe(sqe, management);
}

std::optional<std::uint64_t> ring_owner::commit_sqe(io_uring_sqe const &sqe,
                                                    bool management) noexcept {
  const bool storage =
      storage_live_ && (sqe.user_data & native_id_bit) &&
      (sqe.opcode == IORING_OP_READ || sqe.opcode == IORING_OP_WRITE);
  if (storage && (sqe.flags & IOSQE_FIXED_FILE))
    control_failure("ring-local file index on IOPOLL");
  auto &ring = storage ? storage_ : ring_;
  // Only the normal/service ring needs a reserved wake SQ slot. Sync and
  // ordinary admission still yield to CQ pressure; close and cancel may
  // use the last non-wake slot.
  const auto space = io_uring_sq_space_left(&ring);
  if (space <= (storage ? 0U : 1U) ||
      (!management && (io_uring_cq_has_overflow(&ring) ||
                       io_uring_cq_ready(&ring) >= ring.cq.ring_entries / 2)))
    return std::nullopt;
  auto *entry = io_uring_get_sqe(&ring);
  if (!entry)
    control_failure("reserved SQ slot missing");
  *entry = sqe;
  std::uint64_t ticket;
  if (storage) {
    ticket = storage_submissions_.ticket(io_uring_sq_ready(&storage_));
    entry->user_data |= storage_lane_bit;
    ++storage_outstanding_;
  } else if (ring_.flags & IORING_SETUP_SQPOLL) {
    ticket = submissions_.ticket(ring_.sq.sqe_tail - ring_.sq.sqe_head);
  } else {
    ticket = submissions_.ticket(io_uring_sq_ready(&ring_));
  }
  if (ticket >= storage_lane_bit)
    control_failure("ring submission ticket exhausted");
  return storage ? ticket | storage_lane_bit : ticket;
}

bool ring_owner::published(std::uint64_t ticket) const noexcept {
  if (batch_)
    return batch_->published(ticket);
  if (ticket & storage_lane_bit)
    return storage_submissions_.published(ticket & ~storage_lane_bit);
  return submissions_.published(ticket);
}

void ring_owner::check_loss(io_uring const &ring) const noexcept {
  if (IO_URING_READ_ONCE(*ring.sq.kdropped) ||
      IO_URING_READ_ONCE(*ring.cq.koverflow))
    control_failure("native entries lost");
}

void ring_owner::batch_progress(void *owner) noexcept {
  auto &ring = *static_cast<ring_owner *>(owner);
  // The helper has published a completion or an ACK that enables cancel.
  // Release even without a write, so a later acquire arm sees that progress.
  if (ring.batch_owner_armed_.exchange(false, std::memory_order_acq_rel))
    ring.signal(false);
#ifdef SCHED_FLOW_TEST_BATCH_SELECTION
  test_after_reverse_progress();
#endif
}

void ring_owner::signal(bool control) noexcept {
  if (control && batch_)
    batch_->inhibit();
  // This is a park predicate, not a notification coalescer.
  notified_.publish();
  constexpr std::uint64_t one = 1;
  for (;;) {
    const auto written = ::write(notifier_, &one, sizeof(one));
    if (written == sizeof(one)) {
      return;
    }
    const int error = written < 0 ? errno : EIO;
    if (error == EAGAIN) {
      return;
    }
    if (error != EINTR) {
      control_failure("eventfd write", error);
    }
  }
}

void ring_owner::drain_notifier() noexcept {
  // Clear before draining. Concurrent publications after this exchange remain
  // visible in the park recheck even if this read consumes their eventfd write.
  static_cast<void>(notified_.take());
  std::uint64_t value = 0;
  for (;;) {
    const auto read = ::read(notifier_, &value, sizeof(value));
    if (read == sizeof(value)) {
      return;
    }
    const int error = read < 0 ? errno : EIO;
    if (error == EAGAIN) {
      return;
    }
    if (error != EINTR) {
      control_failure("eventfd read", error);
    }
  }
}

bool ring_owner::prepare_poll() noexcept {
  if (poll_id_ == device_id_bit - 1) {
    control_failure("wake poll identity exhausted");
  }
  auto *sqe = io_uring_get_sqe(&ring_);
  if (!sqe) {
    return false;
  }
  io_uring_prep_poll_add(sqe, notifier_, POLLIN);
  io_uring_sqe_set_data64(sqe, ++poll_id_);
  poll_live_ = true;
  return true;
}

void ring_owner::submit(io_uring &ring,
                        submission_progress &submissions) noexcept {
  const auto pending = io_uring_sq_ready(&ring);
  if (pending) {
    const int result = io_uring_submit(&ring);
    // Liburing has already published the prepared tail even on an error.
    // The shared SQ head is the consumed prefix, including on short enters.
    if (ring.flags & IORING_SETUP_SQPOLL)
      submissions.observe_flush(ring.sq.sqe_head);
    else
      submissions.observe(pending, io_uring_sq_ready(&ring), result);
    if (result < 0 && !retry_enter(result)) {
      control_failure("SQ submission", -result);
    }
  }
  check_loss(ring);
}

bool ring_owner::progress() noexcept {
  const auto enter = [this](io_uring &ring) {
    const int result = io_uring_get_events(&ring);
    check_loss(ring);
    if (result < 0 && !retry_enter(result))
      control_failure("GETEVENTS progress", -result);
    return result >= 0;
  };
  const bool control = enter(ring_);
  const bool storage = !storage_live_ || enter(storage_);
  return control && storage;
}

bool ring_owner::consume_one() noexcept {
  if (batch_) {
    if (consume_one(ring_, false))
      return true;
    poll::batch_issuer::completion event{};
    if (!batch_->consume(event))
      return false;
    service_->complete(event.id, event.flags, event.result);
    return true;
  }
  if (storage_live_ && prefer_storage_ && consume_one(storage_, true)) {
    prefer_storage_ = false;
    return true;
  }
  if (consume_one(ring_, false)) {
    prefer_storage_ = true;
    return true;
  }
  return storage_live_ && !prefer_storage_ && consume_one(storage_, true);
}

bool ring_owner::consume_one(io_uring &ring, bool storage) noexcept {
  // Do not call peek_cqe here: some liburing paths make an implicit kernel
  // progress call on an empty CQ. The dedicated phase owns such entries.
  if (!io_uring_cq_ready(&ring)) {
    return false;
  }
  io_uring_cqe *entry = nullptr;
  if (io_uring_peek_batch_cqe(&ring, &entry, 1) != 1) {
    control_failure("CQ entry missing");
  }
  const auto identity = entry->user_data;
  const auto flags = entry->flags;
  const auto result = entry->res;
  io_uring_cqe_seen(&ring, entry);
  if ((identity & native_id_bit) && service_) {
    if (storage != ((identity & storage_lane_bit) != 0))
      control_failure("unexpected CQ ring");
    if (storage) {
      if (!storage_outstanding_)
        control_failure("unaccounted storage completion");
      --storage_outstanding_;
    }
    service_->complete(identity & ~storage_lane_bit, flags, result);
    return true;
  }
  if (storage)
    control_failure("non-native storage completion");
  if ((identity & (native_id_bit | client_id_bit)) == client_id_bit &&
      client_) {
    client_->complete({identity, flags, result});
    return true;
  }
  if ((identity & (native_id_bit | client_id_bit | registration_id_bit)) ==
      registration_id_bit) {
    registrations_.complete(identity, flags, result);
    notified_.publish(); // Revisit control work unblocked by the tag.
    return true;
  }
  if ((identity & (native_id_bit | client_id_bit | registration_id_bit |
                   device_id_bit)) == device_id_bit) {
    discard_provider_.complete(identity, flags, result);
    notified_.publish(); // Revisit result and access release before parking.
    return true;
  }
  if (identity == poll_id_ && poll_live_ && flags == 0) {
    poll_live_ = false;
    if (result == -ECANCELED && retiring_)
      return true;
    if (result != POLLIN)
      control_failure("wake poll result", result);
    drain_notifier();
    ++wake_events_;
    return true;
  }
  if (identity == wake_cancel && cancel_live_ && flags == 0) {
    cancel_live_ = false;
    if (result != 0 && result != -ENOENT && result != -EALREADY) {
      control_failure("wake cancel result", result);
    }
    return true;
  }
  control_failure("invalid CQ identity or flags");
}

turn_result ring_owner::run_one(owner_work &work, bool *did_work) noexcept {
  check_owner();
  if (!started_ || closed_ || retiring_ || in_turn_) {
    control_failure("invalid owner turn");
  }
  check_loss(ring_);
  if (storage_live_)
    check_loss(storage_);
  in_turn_ = true;
  if (batch_)
    batch_->begin_turn();
  client_first_ = !client_first_;
  bool progressed = false;
  bool serviced = false;
  bool delivered = false;
  run_cycle(config_.budgets, [&](phase current) noexcept {
    switch (current) {
    case phase::commands:
      if (commands_.service_one()) {
        serviced = true;
        return true;
      }
      return false;
    case phase::cq:
      if (consume_one()) {
        serviced = true;
        return true;
      }
      return false;
    case phase::submit:
      if (!poll_live_ && !prepare_poll()) {
        control_failure("no SQE for reserved wake poll");
      }
      submit(ring_, submissions_);
      if (batch_)
        batch_->flush();
      if (storage_live_)
        submit(storage_, storage_submissions_);
      return true;
    case phase::getevents:
      progressed = progress();
      return true;
    default: {
      const bool did_service =
          (client_first_ && client_ && client_->service_one(current)) ||
          (service_ && service_->service_one(current)) ||
          (!client_first_ && client_ && client_->service_one(current)) ||
          work.service_one(current);
      serviced |= did_service;
      if (current == phase::delivery && did_service)
        delivered = true;
      return did_service;
    }
    }
  });
  if (did_work)
    *did_work = serviced;

  auto deadline = work.deadline();
  if (service_) {
    const auto native_deadline = service_->deadline();
    if (native_deadline && (!deadline || *native_deadline < *deadline))
      deadline = native_deadline;
  }
  if (client_) {
    const auto client_deadline = client_->deadline();
    if (client_deadline && (!deadline || *client_deadline < *deadline))
      deadline = client_deadline;
  }
  if (delivered || commands_sealed_ || !progressed || !poll_live_ ||
      storage_outstanding_ || io_uring_sq_ready(&ring_) ||
      io_uring_cq_ready(&ring_) || io_uring_cq_has_overflow(&ring_)) {
    in_turn_ = false;
    return turn_result::active;
  }
#ifdef SCHED_FLOW_TEST_BATCH_SELECTION
  if (batch_)
    test_before_reverse_park();
#endif
  if (batch_)
    batch_owner_armed_.exchange(true, std::memory_order_acq_rel);
  const auto disarm_batch_owner = [this] {
    if (batch_)
      batch_owner_armed_.exchange(false, std::memory_order_acq_rel);
  };
  // Recheck the completion bridge after arming. New completions and
  // actionable ACKs can claim a write to the live owner poll. External
  // stop and mailbox publications retain their independent wake path.
  if ((batch_ &&
       (batch_->completions_pending() || io_uring_cq_ready(&ring_))) ||
      notified_.take() || commands_.pending() ||
      (service_ && service_->pending()) || (client_ && client_->pending()) ||
      work.pending()) {
    disarm_batch_owner();
    in_turn_ = false;
    return turn_result::active;
  }
  const auto now = clock::now();
  if (deadline && *deadline <= now) {
    disarm_batch_owner();
    in_turn_ = false;
    return turn_result::deadline;
  }

  bool stopped = false;
  if (batch_) {
    std::uint64_t cancel_ticket{};
    stopped = service_->stop_pending(cancel_ticket);
    // A crossing already published is actionable now. Otherwise the helper
    // can claim the arm when the next prefix reaches the registered ticket.
    if (batch_->await_publication(cancel_ticket)) {
      disarm_batch_owner();
      in_turn_ = false;
      return turn_result::active;
    }
  }

  io_uring_cqe *entry = nullptr;
  int waited = 0;
  if (deadline) {
    const auto remaining = *deadline - now;
    const auto batch = config_.polling.minimum_wait;
    auto timeout = kernel_timeout(remaining);
    if (batch_ && !stopped)
      batch_->permit(*deadline);
    if (!batch_ && batch.completions && batch.delay < remaining) {
      waited = poll::wait(ring_, batch.completions,
                          static_cast<unsigned>(batch.delay.count()), timeout);
    } else {
      waited = io_uring_wait_cqe_timeout(&ring_, &entry, &timeout);
    }
  } else {
    waited = io_uring_wait_cqe(&ring_, &entry);
  }
  disarm_batch_owner();
  in_turn_ = false;
  check_loss(ring_);
  if (waited == 0) {
    return turn_result::wake; // The bounded CQ phase adopts it next turn.
  }
  if (waited == -ETIME) {
    return turn_result::deadline;
  }
  if (retry_enter(waited)) {
    return turn_result::interrupted;
  }
  control_failure("GETEVENTS wait", -waited);
}

std::uint64_t ring_owner::wake_events() const noexcept {
  check_owner();
  return wake_events_;
}

void ring_owner::seal_commands() noexcept {
  check_owner();
  if (!commands_sealed_) {
    if (batch_)
      batch_->inhibit();
    commands_.seal();
    commands_sealed_ = true;
  }
}

close_result ring_owner::try_close() noexcept {
  check_owner();
  if (in_turn_) {
    control_failure("close inside owner turn");
  }
  if (closed_) {
    return close_result::closed;
  }
  if (!started_) {
    closed_ = true;
    return close_result::closed;
  }
  seal_commands();
  registrations_.seal();
  if (!commands_.drained()) {
    return close_result::commands_pending;
  }
  if ((service_ && !service_->quiescent()) ||
      (client_ && !client_->quiescent()) || device_active_bytes() != 0) {
    return close_result::service_pending;
  }
  publishers_.seal();
  if (!publishers_.drained()) {
    return close_result::publishers_pending;
  }
  if (!retiring_) {
    retiring_ = true;
    if (poll_live_) {
      auto *sqe = io_uring_get_sqe(&ring_);
      if (!sqe) {
        control_failure("no SQE for reserved wake cancellation");
      }
      io_uring_prep_cancel64(sqe, poll_id_, 0);
      io_uring_sqe_set_data64(sqe, wake_cancel);
      cancel_live_ = true;
    }
  }
  for (unsigned i = 0; i != config_.budgets.cq && consume_one(); ++i) {
  }
  submit(ring_, submissions_);
  if (storage_live_)
    submit(storage_, storage_submissions_);
  if (!progress() || poll_live_ || cancel_live_ || io_uring_sq_ready(&ring_) ||
      io_uring_cq_ready(&ring_) || io_uring_cq_has_overflow(&ring_) ||
      registrations_.draining() ||
      (storage_live_ &&
       (storage_outstanding_ || io_uring_sq_ready(&storage_) ||
        io_uring_cq_ready(&storage_) || io_uring_cq_has_overflow(&storage_)))) {
    return close_result::native_pending;
  }
  if (registrations_.shutdown() == registration_shutdown::draining)
    return close_result::native_pending;
  online_.store(false, std::memory_order_release);
  release_native();
  closed_ = true;
  return close_result::closed;
}

} // namespace sched_flow::io::uring

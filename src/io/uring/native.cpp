#include "native.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <limits>
#include <numeric>
#include <utility>

namespace sched_flow::io::uring {
// Epochs belong to the owner, independently of any connected waiter.
struct native_sync_epoch {
  native_resource *resource{};
  native_sync_epoch *next{};
  std::uint64_t logical{};
  std::uint64_t key{};
  operation_kind kind{};
  std::uint8_t priority{};
  std::uint64_t entered{};
  unsigned waiters{1};
  std::uint64_t target{};
  std::uint64_t ticket{};
};

namespace {
constexpr unsigned byte_bits = 40;
constexpr std::uint64_t byte_mask = (std::uint64_t{1} << byte_bits) - 1;
constexpr std::uint64_t operation_unit = byte_mask + 1;
constexpr unsigned operation_mask = 255;
constexpr unsigned turn_shift = byte_bits + 8;
constexpr std::uint64_t usage_mask = (std::uint64_t{1} << turn_shift) - 1;
constexpr unsigned committed = 1U << 8U;
constexpr unsigned reason_mask = committed - 1U;
constexpr auto max_offset =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

bool is_sync(operation_kind kind) noexcept {
  return kind == operation_kind::sync_data || kind == operation_kind::sync_all;
}

effect_state prefix_effects(std::uint64_t confirmed) noexcept {
  return confirmed ? effect_state::confirmed_prefix : effect_state::none;
}

unsigned used_operations(std::uint64_t state) noexcept {
  return static_cast<unsigned>(state >> byte_bits) & operation_mask;
}

bool has_room(std::uint64_t state, device_limit limit, std::uint64_t bytes,
              unsigned owner) noexcept {
  const auto turn = state >> turn_shift;

  return (!turn || turn == owner) &&
         used_operations(state) < limit.operations &&
         bytes <= limit.bytes - (state & byte_mask);
}
} // namespace

auto next_context_generation() noexcept -> std::uint64_t {
  static std::atomic<std::uint64_t> last{};

  auto generation = last.load(std::memory_order_relaxed);
  for (;;) {
    if (generation == std::numeric_limits<std::uint64_t>::max())
      control_failure("native context generation exhausted");
    if (last.compare_exchange_weak(generation, generation + 1,
                                   std::memory_order_relaxed))
      return generation + 1;
  }
}

void submission_progress::observe(unsigned before, unsigned after,
                                  int result) noexcept {
  if (after > before ||
      (result >= 0 && static_cast<unsigned>(result) != before - after))
    control_failure("irreconcilable SQ submission", result);

  qualified_ = ticket(before - after);
}

void submission_progress::observe_flush(unsigned tail) noexcept {
  qualified_ = ticket(tail - flushed_);
  flushed_ = tail;
}

std::uint64_t submission_progress::ticket(unsigned pending) const noexcept {
  if (qualified_ > std::numeric_limits<std::uint64_t>::max() - pending)
    control_failure("SQ ticket exhausted");

  return qualified_ + pending;
}

bool submission_progress::published(std::uint64_t ticket) const noexcept {
  return ticket != 0 && ticket <= qualified_;
}

device_group::device_group(device_limit limit,
                           std::initializer_list<native_port *> participants)
    : limit_(limit), owned_participants_(participants),
      participants_(owned_participants_), state_(local_account_.state_) {
  validate();
}

device_group::device_group(device_limit limit, native_port &port) noexcept
    : limit_(limit), single_(&port), participants_(&single_, 1),
      state_(local_account_.state_) {
  validate();
}

device_group::device_group(device_limit limit, native_port &port,
                           account &storage) noexcept
    : limit_(limit), single_(&port), participants_(&single_, 1),
      state_(storage.state_) {
  validate();
}

auto device_group::account::usage() const noexcept -> device_limit {
  const auto state = state_.load(std::memory_order_acquire);
  return {used_operations(state), state & byte_mask};
}

void device_group::validate() const noexcept {
  if (!limit_.operations || limit_.operations > operation_mask ||
      !limit_.bytes || limit_.bytes > byte_mask || participants_.empty() ||
      participants_.size() > std::numeric_limits<std::uint16_t>::max()) {
    control_failure("invalid device limits");
  }
  for (auto it = participants_.begin(); it != participants_.end(); ++it) {
    if (!*it || std::find(participants_.begin(), it, *it) != it)
      control_failure("invalid device participant");
  }
}

unsigned device_group::index(native_port const &port) const noexcept {
  const auto found =
      std::find(participants_.begin(), participants_.end(), &port);
  if (found == participants_.end())
    control_failure("port absent from device group");

  return static_cast<unsigned>(found - participants_.begin()) + 1U;
}

bool device_group::fits(std::uint64_t bytes, unsigned owner) const noexcept {
  return has_room(state_.load(std::memory_order_acquire), limit_, bytes, owner);
}

bool device_group::try_turn(unsigned owner) noexcept {
  auto state = state_.load(std::memory_order_relaxed);

  return !(state >> turn_shift) &&
         state_.compare_exchange_strong(
             state, state | (static_cast<std::uint64_t>(owner) << turn_shift),
             std::memory_order_acq_rel, std::memory_order_relaxed);
}

bool device_group::try_acquire(std::uint64_t bytes, unsigned owner) noexcept {
  auto state = state_.load(std::memory_order_relaxed);

  return has_room(state, limit_, bytes, owner) &&
         state_.compare_exchange_strong(state, state + operation_unit + bytes,
                                        std::memory_order_acq_rel,
                                        std::memory_order_relaxed);
}

void device_group::release(std::uint64_t bytes) noexcept {
  const auto old =
      state_.fetch_sub(operation_unit + bytes, std::memory_order_release);
  if (!used_operations(old) || (old & byte_mask) < bytes)
    control_failure("device accounting underflow");

  notify();
}

void device_group::release_turn(unsigned owner) noexcept {
  const auto old = state_.fetch_and(usage_mask, std::memory_order_release);
  if ((old >> turn_shift) != owner)
    control_failure("device turn owner mismatch");

  notify();
}

void device_group::notify() const noexcept {
  for (auto *port : participants_)
    port->wake();
}

native_resource::~native_resource() {
  if (descriptor_.number >= 0)
    control_failure("resource destroyed with native ownership");
}

native_transfer::native_transfer(native_resource &resource,
                                 mutable_buffer bytes, std::uint64_t offset,
                                 completion done, void *context,
                                 transfer_options options) noexcept
    : resource_(resource), buffer_(bytes), read_address_(bytes.data()),
      kind_(operation_kind::read), offset_(offset), done_(done),
      context_(context), options_(options),
      lifetime_(notification(resource), {this, finish}) {}

native_transfer::native_transfer(native_resource &resource, const_buffer bytes,
                                 std::uint64_t offset, completion done,
                                 void *context,
                                 transfer_options options) noexcept
    : resource_(resource), buffer_(bytes), read_address_(nullptr),
      kind_(operation_kind::write), offset_(offset), done_(done),
      context_(context), options_(options),
      lifetime_(notification(resource), {this, finish}) {}

native_transfer::native_transfer(native_resource &resource, operation_kind sync,
                                 completion done, void *context,
                                 transfer_options options) noexcept
    : resource_(resource), read_address_(nullptr), kind_(sync), offset_(0),
      done_(done), context_(context), options_(options),
      lifetime_(notification(resource), {this, finish}) {
  if (!is_sync(sync) || !resource.file_)
    control_failure("invalid file synchronization request");
}

native_transfer::native_transfer(native_resource &resource, fixed_buffer buffer,
                                 memory::buffer_lease access,
                                 operation_kind kind, std::uint64_t offset,
                                 completion done, void *context,
                                 transfer_options options) noexcept
    : resource_(resource), fixed_buffer_(buffer), access_(std::move(access)),
      buffer_(access_.bytes()), read_address_(nullptr), kind_(kind),
      offset_(offset), done_(done), context_(context), options_(options),
      lifetime_(notification(resource), {this, finish}) {
  if ((kind_ != operation_kind::read && kind_ != operation_kind::write) ||
      options_.exact)
    control_failure("invalid fixed transfer kind");
  if (kind_ == operation_kind::read) {
    if (const auto writable = access_.writable_bytes())
      read_address_ = writable->data();
  }
}

control::operation_control::notification
native_transfer::notification(native_resource &resource) noexcept {
  if (!resource.service_)
    control_failure("transfer constructed before resource attachment");

  return {&resource.service_->port_, wake};
}

void native_transfer::adopt(void *record) noexcept {
  auto &self = *static_cast<native_transfer *>(record);

  self.service_->adopt(self);
}

void native_transfer::finish(void *record) noexcept {
  auto &self = *static_cast<native_transfer *>(record);

  self.done_(self.context_, self.terminal_);
}

void native_transfer::wake(void *context, control::progress) noexcept {
  static_cast<native_port *>(context)->wake();
}

void native_transfer::notify_stop(void *record) noexcept {
  auto &self = *static_cast<native_transfer *>(record);

  self.service_->stop(self);
}

void native_transfer::record_stop(stop_reason reason) noexcept {
  auto flags = control_.load(std::memory_order_relaxed);
  while (!(flags & reason_mask) &&
         !control_.compare_exchange_weak(
             flags, flags | static_cast<unsigned>(reason),
             std::memory_order_acq_rel, std::memory_order_relaxed)) {
  }
}

stop_reason native_transfer::reason() const noexcept {
  return static_cast<stop_reason>(control_.load(std::memory_order_acquire) &
                                  reason_mask);
}

native_close::native_close(native_resource &resource, completion done,
                           void *context) noexcept
    : resource_(&resource), done_(done), context_(context) {}

native_close::~native_close() {
  if (quota_ && started_)
    control_failure("started close destroyed before delivery");
  if (quota_)
    quota_->release();
}

native_close native_service::retired_;

native_service::native_service(native_port &port, device_group &device,
                               native_limits limits)
    : port_(port), device_(device), limits_(limits),
      owner_slot_(device.index(port)), thread_(std::this_thread::get_id()),
      operations_(limits.operations), sync_reservations_(limits.operations),
      payloads_(limits.payloads), timers_(limits.timers),
      deliveries_(limits.deliveries), close_waiters_(limits.close_waiters),
      owned_callbacks_(std::in_place, limits.stop_callbacks),
      callbacks_(*owned_callbacks_), owned_records_(limits.operations),
      sync_epochs_(limits.operations), owned_resources_(limits.resources),
      records_(owned_records_), resources_(owned_resources_) {
  bind();
}

native_service::native_service(native_port &port, device_group &device,
                               native_limits limits, static_backing &backing,
                               native_callback_retirement &callbacks) noexcept
    : port_(port), device_(device), limits_(limits),
      owner_slot_(device.index(port)), thread_(std::this_thread::get_id()),
      operations_(limits.operations), sync_reservations_(0),
      payloads_(limits.payloads), timers_(limits.timers),
      deliveries_(limits.deliveries), close_waiters_(limits.close_waiters),
      callbacks_(callbacks), records_(backing.records),
      resources_(backing.resources) {
  bind();
}

void native_service::bind() noexcept {
  auto const &limits = limits_;

  if (!limits.operations || !limits.resources || !limits.native_requests ||
      !limits.deliveries || !limits.close_waiters || !limits.bypass_limit ||
      !limits.foreground_weight || !limits.background_weight ||
      !limits.context_generation || limits.operations != records_.size() ||
      limits.resources != resources_.size() ||
      std::max({limits.operations, limits.payloads, limits.timers,
                limits.deliveries, limits.close_waiters}) >
          publication_gate::max_capacity) {
    control_failure("invalid native limits");
  }

  port_.bind(this);
}

native_service::~native_service() {
  check_owner();
  if (!quiescent() || !close_waiters_.empty())
    control_failure("native service destroyed before retirement");

  port_.bind(nullptr);
}

void native_service::check_owner() const noexcept {
  if (std::this_thread::get_id() != thread_)
    control_failure("native service outside owner thread");
}

bool native_service::attach(native_resource &resource,
                            native_descriptor descriptor,
                            std::optional<positional_file> file,
                            std::shared_ptr<void> attachment) noexcept {
  check_owner();

  if (resource.service_ || descriptor.number < 0)
    control_failure("invalid resource attachment");

  const auto *registrations = port_.registrations();
  if (descriptor.kind == descriptor_kind::direct && registrations &&
      registrations->config_.files)
    return false;

  if (file && (!file->max_request ||
               file->max_request > std::numeric_limits<int>::max() ||
               !file->memory_alignment || !file->offset_alignment))
    control_failure("invalid file transfer limits");

  const auto slot = std::find(resources_.begin(), resources_.end(), nullptr);
  if (slot == resources_.end())
    return false;

  resource.service_ = this;
  resource.descriptor_ = descriptor;
  resource.file_ = file;
  resource.attachment_ = std::move(attachment);
  *slot = &resource;

  return true;
}

bool native_service::reserve(native_close &waiter) noexcept {
  if (!waiter.resource_ || waiter.resource_->service_ != this ||
      !waiter.done_ || waiter.quota_ || waiter.started_)
    control_failure("invalid close waiter reservation");

  if (!close_waiters_.try_acquire())
    return false;

  waiter.quota_ = &close_waiters_;

  return true;
}

start_result native_service::post(native_transfer &op) noexcept {
  if (op.service_ || op.resource_.service_ != this || !op.done_)
    control_failure("invalid native transfer post");

  if (!op.resource_.transfers_.try_acquire())
    return start_result::closing;

  const std::array quotas{
      &operations_, is_sync(op.kind_) ? &sync_reservations_ : nullptr,
      op.buffer_.empty() ? nullptr : &payloads_,
      op.options_.deadline ? &timers_ : nullptr, &deliveries_};

  auto acquired = quotas.begin();
  for (; acquired != quotas.end(); ++acquired) {
    if (*acquired && !(*acquired)->try_acquire())
      break;
  }
  if (acquired == quotas.end()) {
    const bool stop_possible =
        op.options_.stop.construct || op.options_.stop_token.stop_possible();
    if (stop_possible) {
      if (auto reservation = callbacks_.try_reserve())
        op.callback_.emplace(std::move(*reservation));
    }
    if (!stop_possible || op.callback_) {
      auto publisher = op.lifetime_.try_publish();
      if (publisher.status() != control::admission::accepted)
        control_failure("operation publication accounting");

      op.work_.emplace(publisher.take_work());

      op.service_ = this;
      if (port_.post(op.command_))
        return start_result::accepted; // The publisher guards its own tail.
      op.service_ = nullptr;
      op.work_.reset();
      op.callback_.reset();
    }
  }
  while (acquired != quotas.begin()) {
    if (auto *quota = *--acquired)
      quota->release();
  }

  op.resource_.transfers_.release();

  port_.wake(); // A concurrent close may be waiting for this reservation.
  return start_result::capacity;
}

void native_service::stop(native_transfer &op, stop_reason reason) noexcept {
  op.record_stop(reason);

  port_.wake();
}

void native_service::start(native_close &waiter) noexcept {
  if (waiter.quota_ != &close_waiters_ || waiter.started_)
    control_failure("unreserved close start");

  waiter.started_ = true;
  auto &resource = *waiter.resource_;

  resource.transfers_.seal();
  resource.cleanup_.store(true, std::memory_order_release);

  auto *head = resource.waiters_.load(std::memory_order_acquire);
  do {
    if (head == &retired_) {
      deliver_close(waiter);
      return;
    }

    waiter.next_ = head;
  } while (!resource.waiters_.compare_exchange_weak(
      head, &waiter, std::memory_order_acq_rel, std::memory_order_acquire));

  port_.wake();
}

void native_service::request_cleanup(native_resource &resource) noexcept {
  if (resource.service_ != this)
    control_failure("cleanup of foreign resource");

  resource.transfers_.seal();
  resource.cleanup_.store(true, std::memory_order_release);

  port_.wake();
}

std::optional<native_descriptor>
native_service::take_recovery(native_resource &resource) noexcept {
  check_owner();
  if (resource.service_ != this || !resource.recovery_)
    return std::nullopt;

  resource.recovery_ = false;

  return std::exchange(resource.descriptor_, {-1, descriptor_kind::ordinary});
}

void native_service::adopt(native_transfer &op) noexcept {
  check_owner();

  const auto slot = std::find_if(records_.begin(), records_.end(),
                                 [](auto const &r) { return !r.op; });
  if (slot == records_.end())
    control_failure("logical operation accounting");

  slot->op = &op;
  slot->logical = next_logical();
  slot->entered = device_.admissions_.load(std::memory_order_relaxed);

  if (op.callback_) {
    const auto stop = op.options_.stop;

    if (stop.construct) {
      op.callback_->register_external(
          stop.construct(stop.context, native_transfer::notify_stop, &op),
          stop.destroy);
    } else {
      op.callback_->register_callback(op.options_.stop_token,
                                      {&op, native_transfer::notify_stop});
    }
  }

  if (is_sync(op.kind_))
    adopt_sync(*slot);
  else if (op.resource_.file_ && op.kind_ == operation_kind::write)
    op.resource_.last_write_ = slot->logical;
}

void native_service::adopt_sync(record &r) noexcept {
  auto &op = *r.op;

  auto &file = op.resource_;

  auto *tail = file.sync_tail_;

  const auto key = op.options_.ordering_key;

  if (file.transfers_.is_sealed())
    op.record_stop(stop_reason::shutdown);

  if (op.options_.deadline && *op.options_.deadline <= clock::now())
    op.record_stop(stop_reason::deadline);

  if (const auto reason = op.reason(); reason != stop_reason::none) {
    sync_reservations_.release();
    stop_waiting(r, reason);

    return;
  }
  // Share only when the mode, preference and covered work are unchanged.
  if (tail && tail->kind == op.kind_ && tail->key == key &&
      tail->priority == op.options_.priority &&
      file.last_write_ < tail->logical &&
      (!key || std::none_of(
                   records_.begin(), records_.end(),
                   [&](auto const &other) {
                     return other.op && !other.outcome &&
                            other.logical > tail->logical &&
                            !is_sync(other.op->kind_) &&
                            &other.op->resource_ == &file &&
                            other.op->options_.ordering_key == key;
                   }))) {
    r.sync = tail;
    ++tail->waiters;

    sync_reservations_.release();

    if (tail->target) {
      unsigned expected = 0;
      if (!op.control_.compare_exchange_strong(expected, committed,
                                               std::memory_order_acq_rel))
        stop_waiting(r, op.reason());
    }

    return;
  }

  const auto slot =
      std::find_if(sync_epochs_.begin(), sync_epochs_.end(),
                   [](auto const &epoch) { return !epoch.resource; });
  if (slot == sync_epochs_.end())
    control_failure("file synchronization reservation accounting");

  *slot = {&file,    nullptr, r.logical, key, op.kind_, op.options_.priority,
           r.entered};
  r.sync = &*slot;

  if (tail)
    tail->next = r.sync;
  else
    file.sync_head_ = r.sync;

  file.sync_tail_ = r.sync;
}

std::uint64_t native_service::next_logical() noexcept {
  // The socket service uses the upper half of the same identity domain.
  if (logical_ == native_id_bit - 1)
    control_failure("logical identity exhausted");

  return ++logical_;
}

std::uint64_t native_service::identity() noexcept {
  if (sequence_ == storage_lane_bit - 1)
    control_failure("native identity exhausted");

  return native_id_bit | ++sequence_;
}

io_error native_service::error(record const &r, std::error_code code,
                               effect_state effects,
                               stop_reason reason) const noexcept {
  return {code,
          r.op->kind_,
          {limits_.context_generation, limits_.owner_index, r.logical,
           r.target ? r.target : r.last_target},
          r.confirmed,
          effects,
          reason};
}

bool native_service::control() noexcept {
  for (auto *resource : resources_) {
    if (!resource || resource->close_id_ || resource->sync_head_ ||
        !resource->cleanup_.load(std::memory_order_acquire) ||
        !resource->transfers_.drained())
      continue;
    if (auto *registrations = port_.registrations()) {
      const auto step = registrations->close_file(*resource);
      if (step == registration_table::file_close::progressed)
        return true;
      if (step == registration_table::file_close::waiting)
        continue;
    }

    io_uring_sqe sqe{};

    const auto descriptor = resource->descriptor_;

    if (descriptor.kind == descriptor_kind::direct)
      io_uring_prep_close_direct(&sqe,
                                 static_cast<unsigned>(descriptor.number));
    else
      io_uring_prep_close(&sqe, descriptor.number);

    sqe.user_data = identity();

    const auto ticket = port_.commit(sqe, true);
    if (!ticket)
      return false;

    resource->close_logical_ = next_logical();
    resource->close_id_ = sqe.user_data;
    resource->close_ticket_ = *ticket;

    return true;
  }

  for (auto &r : records_) {
    if (!r.op || r.outcome)
      continue;

    auto &op = *r.op;

    if (op.resource_.transfers_.is_sealed())
      op.record_stop(stop_reason::shutdown);

    const auto reason = op.reason();
    if (reason == stop_reason::none)
      continue;
    if (!r.target) {
      stop_waiting(r, reason);
      return true;
    }

    if (r.target_retired || r.cancel || !port_.can_cancel(r.target_ticket) ||
        !port_.published(r.target_ticket))
      continue;

    io_uring_sqe sqe{};
    io_uring_prep_cancel64(&sqe, r.target, 0);

    sqe.user_data = identity();

    const auto ticket = port_.commit(sqe, true);
    if (!ticket)
      return false;

    r.cancel = sqe.user_data;
    r.cancel_ticket = *ticket;

    return true;
  }

  return false;
}

void native_service::stop_waiting(record &r, stop_reason reason) noexcept {
  drop_turn(r);

  if (auto *epoch = std::exchange(r.sync, nullptr)) {
    --epoch->waiters;
    // Detaching never cancels a committed shared request. Report its possible
    // effects only if this waiter had joined its commitment.
    if (r.op->control_.load(std::memory_order_acquire) & committed) {
      const auto code = reason == stop_reason::deadline
                            ? std::errc::timed_out
                            : std::errc::operation_canceled;
      r.outcome = io_error{std::make_error_code(code),
                           epoch->kind,
                           {limits_.context_generation, limits_.owner_index,
                            epoch->logical, epoch->target},
                           0,
                           effect_state::unknown,
                           reason};

      return;
    }
  }

  if (reason == stop_reason::deadline)
    r.outcome =
        error(r, std::errc::timed_out, prefix_effects(r.confirmed), reason);
  else if (reason == stop_reason::shutdown || r.confirmed)
    r.outcome = error(r, std::errc::operation_canceled,
                      prefix_effects(r.confirmed), reason);
  else
    r.outcome = stopped{};
}

bool native_service::expire() noexcept {
  const auto now = clock::now();

  for (auto &r : records_) {
    if (!r.op || r.outcome || r.op->reason() != stop_reason::none)
      continue;

    const auto at = r.op->options_.deadline;
    if (at && *at <= now) {
      r.op->record_stop(stop_reason::deadline);

      more_control_ = true;

      return true;
    }
  }

  return false;
}

std::optional<clock::time_point> native_service::deadline() const noexcept {
  std::optional<clock::time_point> nearest;

  for (auto const &r : records_) {
    if (!r.op || r.outcome || r.op->reason() != stop_reason::none)
      continue;

    const auto at = r.op->options_.deadline;
    if (at && (!nearest || *at < *nearest))
      nearest = at;
  }

  return nearest;
}

bool native_service::blocked_by_order(record const &r) const noexcept {
  const auto key = r.op->options_.ordering_key;
  auto const &op = *r.op;

  for (auto *epoch = op.resource_.sync_head_;
       epoch && epoch->logical < r.logical; epoch = epoch->next) {
    if (op.kind_ == operation_kind::write || (key && key == epoch->key))
      return true;
  }

  if (!key && (!op.resource_.file_ || op.buffer_.empty()))
    return false;

  return std::any_of(records_.begin(), records_.end(), [&](auto const &older) {
    if (!older.op || older.outcome || older.logical >= r.logical ||
        &older.op->resource_ != &op.resource_)
      return false;

    auto const &first = *older.op;
    if (key && first.options_.ordering_key == key)
      return true;
    if (!op.resource_.file_ || op.buffer_.empty() || first.buffer_.empty() ||
        (op.kind_ == operation_kind::read &&
         first.kind_ == operation_kind::read))
      return false;

    return first.offset_ <= op.offset_
               ? op.offset_ - first.offset_ < first.buffer_.size()
               : first.offset_ - op.offset_ < op.buffer_.size();
  });
}

bool native_service::sync_ready(native_sync_epoch const &epoch) const noexcept {
  return std::none_of(records_.begin(), records_.end(), [&](auto const &older) {
    if (!older.op || older.logical >= epoch.logical ||
        &older.op->resource_ != epoch.resource)
      return false;
    // Delivery records failures before releasing the covered write.
    return older.op->kind_ == operation_kind::write ||
           (!older.outcome && epoch.key && !is_sync(older.op->kind_) &&
            older.op->options_.ordering_key == epoch.key);
  });
}

void native_service::finish_sync(native_sync_epoch &epoch,
                                 transfer_outcome outcome) noexcept {
  auto &file = *epoch.resource;

  if (file.sync_head_ != &epoch)
    control_failure("retired a non-head file synchronization epoch");

  if (sync_turn_ == &epoch) {
    sync_turn_ = nullptr;

    device_.release_turn(owner_slot_);
  }

  for (auto &r : records_) {
    if (r.sync == &epoch) {
      const auto reason = r.op->reason();
      if (!epoch.target && reason != stop_reason::none) {
        stop_waiting(r, reason);
        continue;
      }

      r.sync = nullptr;
      r.outcome = outcome;
    }
  }

  file.sync_head_ = epoch.next;

  if (!file.sync_head_)
    file.sync_tail_ = nullptr;

  epoch = {};

  sync_reservations_.release();

  more_control_ = true;
}

bool native_service::try_admit_sync(native_sync_epoch &epoch) noexcept {
  auto &file = *epoch.resource;

  if (!device_.try_acquire(0, owner_slot_))
    return false;
  if (!file.transfers_.authorize()) {
    device_.release(0);
    return true; // Retry via the sealed resource path without a CQE.
  }

  const auto now = clock::now();

  for (auto &r : records_) {
    if (r.sync != &epoch)
      continue;

    auto &op = *r.op;

    if (op.options_.deadline && *op.options_.deadline <= now)
      op.record_stop(stop_reason::deadline);

    unsigned expected = 0;
    if (!op.control_.compare_exchange_strong(expected, committed,
                                             std::memory_order_acq_rel))
      stop_waiting(r, op.reason());
  }

  if (!epoch.waiters) {
    device_.release(0);
    finish_sync(epoch, transfer_result{});

    return true;
  }

  io_uring_sqe sqe{};
  io_uring_prep_fsync(
      &sqe, file.descriptor_.number,
      epoch.kind == operation_kind::sync_data ? IORING_FSYNC_DATASYNC : 0);
  if (file.descriptor_.kind == descriptor_kind::direct)
    sqe.flags |= IOSQE_FIXED_FILE;
  sqe.user_data = identity();

  const auto ticket = port_.commit(sqe, false);
  if (!ticket) {
    for (auto &r : records_)
      if (r.sync == &epoch)
        r.op->control_.fetch_and(reason_mask, std::memory_order_release);

    device_.release(0);

    return false;
  }

  epoch.target = sqe.user_data;
  epoch.ticket = *ticket;
  ++active_;

  device_.admissions_.fetch_add(1, std::memory_order_relaxed);

  if (sync_turn_ == &epoch) {
    sync_turn_ = nullptr;

    device_.release_turn(owner_slot_);
  }

  return true;
}

bool native_service::valid_range(native_transfer const &op) const noexcept {
  auto const size = op.buffer_.size();

  return op.offset_ <= max_offset && size <= max_offset - op.offset_ &&
         (op.resource_.file_.has_value() ||
          (size <= device_.limit_.bytes &&
           size <= std::numeric_limits<int>::max()));
}

std::uint64_t native_service::request_size(record const &r) const noexcept {
  auto const &op = *r.op;

  const auto remaining = op.buffer_.size() - r.confirmed;
  if (!op.resource_.file_)
    return remaining;

  const auto file = *op.resource_.file_;

  const auto offset = op.offset_ + r.confirmed;

  const auto address =
      reinterpret_cast<std::uintptr_t>(op.buffer_.data() + r.confirmed);
  if (address % file.memory_alignment || offset % file.offset_alignment ||
      remaining % file.offset_alignment)
    return 0;

  const auto cap = std::min(device_.limit_.bytes, file.max_request);
  if (remaining <= cap)
    return remaining;
  // Splitting at a common multiple preserves both the next address alignment
  // and the next file offset/length alignment.
  const auto step = op.options_.exact
                        ? std::lcm<std::uint64_t>(file.memory_alignment,
                                                  file.offset_alignment)
                        : file.offset_alignment;

  return cap - cap % step;
}

bool native_service::admit() noexcept {
  const auto now = clock::now();

  const auto admissions = device_.admissions_.load(std::memory_order_relaxed);

  native_sync_epoch *sync = nullptr;

  native_sync_epoch *aged_sync = nullptr;

  for (auto *file : resources_) {
    auto *epoch = file ? file->sync_head_ : nullptr;
    if (!epoch || epoch->target)
      continue;
    if (!epoch->waiters) {
      finish_sync(*epoch, transfer_result{});
      return true;
    }
    if (file->transfers_.is_sealed()) {
      finish_sync(*epoch,
                  io_error{std::make_error_code(std::errc::operation_canceled),
                           epoch->kind,
                           {limits_.context_generation, limits_.owner_index,
                            epoch->logical, 0},
                           0,
                           effect_state::none,
                           stop_reason::shutdown});

      return true;
    }

    if (!sync_ready(*epoch))
      continue;
    if (file->write_failure_ &&
        file->write_failure_->identity.logical_id < epoch->logical) {
      finish_sync(*epoch, *file->write_failure_);
      return true;
    }
    if (!sync || epoch->priority > sync->priority ||
        (epoch->priority == sync->priority && epoch->logical < sync->logical))
      sync = epoch;
    if (admissions - epoch->entered >= limits_.bypass_limit &&
        (!aged_sync || epoch->logical < aged_sync->logical))
      aged_sync = epoch;
  }

  std::array<record *, 2> candidates{};

  record *aged = nullptr;

  for (auto &r : records_) {
    if (!r.op || r.outcome || r.target || is_sync(r.op->kind_))
      continue;

    auto &op = *r.op;

    if (op.resource_.transfers_.is_sealed())
      op.record_stop(stop_reason::shutdown);

    if (op.options_.deadline && *op.options_.deadline <= now)
      op.record_stop(stop_reason::deadline);

    if (op.reason() != stop_reason::none) {
      more_control_ = true;
      continue;
    }

    if (blocked_by_order(r))
      continue;

    auto invalid_fixed = std::errc{};

    if (op.fixed_buffer_) {
      auto *registrations = port_.registrations();
      invalid_fixed =
          registrations &&
                  op.resource_.descriptor_.kind == descriptor_kind::ordinary
              ? registrations->validate(*op.fixed_buffer_, op.access_,
                                        op.kind_ == operation_kind::read)
              : std::errc::not_supported;
    }

    const bool valid = valid_range(op);
    r.request_size =
        valid && invalid_fixed == std::errc{} && !op.buffer_.empty()
            ? request_size(r)
            : 0;

    if (!r.request_size) {
      if (!op.resource_.transfers_.authorize()) {
        op.record_stop(stop_reason::shutdown);

        more_control_ = true;

        continue;
      }

      unsigned expected = 0;
      if (op.control_.compare_exchange_strong(expected, committed,
                                              std::memory_order_acq_rel)) {
        drop_turn(r);
        if (invalid_fixed != std::errc{})
          r.outcome = error(r, invalid_fixed, effect_state::none);
        else if (!valid)
          r.outcome =
              error(r, std::errc::value_too_large, prefix_effects(r.confirmed));
        else if (op.buffer_.empty())
          r.outcome = transfer_result{};
        else {
          const auto code =
              r.confirmed ? make_error_code(file_errc::unaligned_direct_suffix)
                          : std::make_error_code(std::errc::invalid_argument);
          r.outcome = error(r, code, prefix_effects(r.confirmed));
        }

        return true;
      }

      more_control_ = true;

      continue;
    }

    if (admissions - r.entered >= limits_.bypass_limit &&
        (!aged || r.logical < aged->logical))
      aged = &r;

    if (!device_.fits(r.request_size, owner_slot_))
      continue;

    const auto traffic = static_cast<unsigned>(op.options_.traffic);
    if (traffic >= candidates.size())
      control_failure("invalid traffic class");

    auto &choice = candidates[traffic];

    if (!choice || op.options_.priority > choice->op->options_.priority ||
        (op.options_.priority == choice->op->options_.priority &&
         r.logical < choice->logical))
      choice = &r;
  }

  if (!turn_ && !sync_turn_ && (aged || aged_sync) &&
      device_.try_turn(owner_slot_)) {
    if (aged_sync && (!aged || aged_sync->logical < aged->logical))
      sync_turn_ = aged_sync;
    else
      turn_ = aged;
  }

  if (active_ >= limits_.native_requests)
    return false;

  if (turn_)
    return try_admit(*turn_);

  if (sync_turn_)
    return try_admit_sync(*sync_turn_);

  for (unsigned attempt = 0; attempt != candidates.size(); ++attempt) {
    auto *choice = candidates[class_index_];

    const bool choose_sync =
        class_index_ == 0 && sync &&
        (!choice || sync->priority > choice->op->options_.priority ||
         (sync->priority == choice->op->options_.priority &&
          sync->logical < choice->logical));
    if (choose_sync ? try_admit_sync(*sync) : choice && try_admit(*choice)) {
      const auto weight = class_index_ == 0 ? limits_.foreground_weight
                                            : limits_.background_weight;
      if (++class_served_ == weight) {
        class_index_ ^= 1U;
        class_served_ = 0;
      }

      return true;
    }

    class_index_ ^= 1U;
    class_served_ = 0;
  }

  return false;
}

bool native_service::try_admit(record &r) noexcept {
  auto &op = *r.op;

  const auto size = r.request_size;
  if (op.reason() != stop_reason::none ||
      !device_.try_acquire(size, owner_slot_))
    return false;

  io_uring_sqe sqe{};

  const auto descriptor = op.resource_.descriptor_;
  const auto file = op.resource_.fixed_;
  const auto offset = op.offset_ + r.confirmed;

  const auto length = static_cast<unsigned>(size);

  if (op.fixed_buffer_) {
    const auto index = static_cast<int>(op.fixed_buffer_->index);
    if (op.kind_ == operation_kind::read)
      io_uring_prep_read_fixed(&sqe, descriptor.number, op.read_address_,
                               length, offset, index);
    else
      io_uring_prep_write_fixed(&sqe, descriptor.number, op.buffer_.data(),
                                length, offset, index);
  } else {
    const auto fd =
        file.generation ? static_cast<int>(file.index) : descriptor.number;
    if (op.kind_ == operation_kind::read)
      io_uring_prep_read(&sqe, fd, op.read_address_ + r.confirmed, length,
                         offset);
    else
      io_uring_prep_write(&sqe, fd, op.buffer_.data() + r.confirmed, length,
                          offset);
  }
  if (!op.fixed_buffer_ &&
      (file.generation || descriptor.kind == descriptor_kind::direct))
    sqe.flags |= IOSQE_FIXED_FILE;
  if (!op.resource_.transfers_.authorize())
    op.record_stop(stop_reason::shutdown);

  if (op.options_.deadline && *op.options_.deadline <= clock::now())
    op.record_stop(stop_reason::deadline);

  unsigned expected = 0;
  if (!op.control_.compare_exchange_strong(expected, committed,
                                           std::memory_order_acq_rel)) {
    device_.release(size);

    more_control_ = true;

    return false;
  }

  if (op.fixed_buffer_ &&
      !port_.registrations()->acquire(*op.fixed_buffer_, r.buffer_access,
                                      op.buffer_.first(length),
                                      op.kind_ == operation_kind::read)) {
    device_.release(size);
    drop_turn(r);
    r.outcome =
        error(r, std::errc::device_or_resource_busy, effect_state::none);

    return true;
  }

  observe(r, transfer_transition::eligible, size);
  sqe.user_data = identity();

  const auto ticket = port_.commit(sqe, false);
  if (!ticket) {
    if (op.fixed_buffer_)
      port_.registrations()->release(*op.fixed_buffer_, r.buffer_access);

    op.control_.fetch_and(reason_mask, std::memory_order_release);

    device_.release(size);

    return false;
  }

  r.target = sqe.user_data;
  r.target_ticket = *ticket;
  ++active_;

  device_.admissions_.fetch_add(1, std::memory_order_relaxed);
  drop_turn(r);
  observe(r, transfer_transition::committed, size);

  return true;
}

void native_service::observe(record const &r, transfer_transition transition,
                             std::uint64_t charge, int result) noexcept {
  auto const &op = *r.op;

  const auto native_id = transition == transfer_transition::eligible
                             ? 0
                             : (r.target ? r.target : r.last_target);
  if (const auto &observer = op.options_.observer; observer.notify)
    observer.notify(observer.context,
                    {transition,
                     {limits_.context_generation, limits_.owner_index,
                      r.logical, native_id},
                     charge,
                     active_,
                     op.reason(),
                     result});
}

void native_service::drop_turn(record &r) noexcept {
  if (turn_ == &r) {
    turn_ = nullptr;

    device_.release_turn(owner_slot_);
  }
}

void native_service::retire_target(record &r, int result) noexcept {
  const auto size = r.request_size;
  if (result > 0 && static_cast<unsigned>(result) > size)
    control_failure("target result exceeds transfer length", result);

  r.target_retired = true;

  device_.release(size);
  observe(r, transfer_transition::result, size, result);

  const bool read = r.op->kind_ == operation_kind::read;

  if (result > 0) {
    r.confirmed += static_cast<unsigned>(result);

    if (!r.op->options_.exact || r.confirmed == r.op->buffer_.size())
      r.outcome = transfer_result{r.confirmed};
    else if (!r.cancel_ticket)
      advance_suffix(r);

    return;
  }
  if (!result && read) {
    if (r.op->options_.exact)
      r.outcome = error(r, make_error_code(file_errc::unexpected_eof),
                        prefix_effects(r.confirmed), r.op->reason());
    else
      r.outcome = transfer_result{0, end_condition::end_of_stream};

    return;
  }
  if (!result && r.op->resource_.file_) {
    r.outcome = error(r, make_error_code(file_errc::no_progress),
                      prefix_effects(r.confirmed), r.op->reason());

    return;
  }

  const auto reason = r.op->reason();
  if (result == -ECANCELED && reason == stop_reason::deadline) {
    r.outcome = error(r, std::errc::timed_out, effect_state::unknown, reason);
    return;
  }
  auto failure = error(r, std::errc::io_error, effect_state::unknown, reason);

  if (result < 0)
    failure.code = std::error_code{-result, std::generic_category()};

  r.outcome = failure;
}

void native_service::advance_suffix(record &r) noexcept {
  // Both events capable of naming this target have retired. Keep the
  // logical payload and range, and arbitrate stop again for the next SQE.
  --active_;
  r.last_target = r.target;
  r.target = r.target_ticket = r.cancel = 0;
  r.target_retired = false;
  r.entered = device_.admissions_.load(std::memory_order_relaxed);
  r.op->control_.fetch_and(reason_mask, std::memory_order_release);
}

void native_service::complete(std::uint64_t id, unsigned flags,
                              int result) noexcept {
  check_owner();

  if (!(id & native_id_bit) || flags ||
      result == std::numeric_limits<int>::min())
    control_failure("invalid native completion fields", result);
  for (auto &r : records_) {
    if (r.target == id) {
      if (r.target_retired || !port_.published(r.target_ticket))
        control_failure("unexpected target completion", result);

      retire_target(r, result);

      return;
    }
    if (r.cancel == id) {
      if (!r.cancel_ticket || !port_.published(r.cancel_ticket) ||
          (result != 0 && result != -ENOENT && result != -EALREADY))
        control_failure("unexpected cancel completion", result);
      r.cancel_ticket = 0;

      if (r.target_retired && !r.outcome)
        advance_suffix(r);

      return;
    }
  }
  for (auto &epoch : sync_epochs_) {
    if (epoch.target != id)
      continue;

    if (!port_.published(epoch.ticket) || result > 0)
      control_failure("unexpected file synchronization completion", result);

    --active_;

    device_.release(0);
    if (!result)
      finish_sync(epoch, transfer_result{});
    else
      finish_sync(epoch,
                  io_error{std::error_code{-result, std::generic_category()},
                           epoch.kind,
                           {limits_.context_generation, limits_.owner_index,
                            epoch.logical, epoch.target},
                           0,
                           effect_state::unknown});

    return;
  }

  const auto found =
      std::find_if(resources_.begin(), resources_.end(),
                   [=](auto *r) { return r && r->close_id_ == id; });
  if (found == resources_.end() || !port_.published((*found)->close_ticket_) ||
      result > 0)
    control_failure("unexpected close completion", result);

  auto &resource = **found;
  *found = nullptr;

  finish_close(resource, result);
}

void native_service::finish_close(native_resource &resource,
                                  int result) noexcept {
  auto attachment = std::move(resource.attachment_);

  const int failure = result < 0 ? -result : resource.fixed_close_error_;
  if (failure) {
    resource.close_error_ =
        io_error{std::error_code{failure, std::generic_category()},
                 operation_kind::close,
                 {limits_.context_generation, limits_.owner_index,
                  resource.close_logical_, resource.close_id_},
                 0,
                 effect_state::unknown,
                 stop_reason::none};
  }
  // A canceled close may not have executed. Keep the claim for reconciliation
  // rather than blindly acting on a numeric fd that could now be reused.
  resource.recovery_ = result == -ECANCELED ||
                       (resource.descriptor_.kind == descriptor_kind::direct &&
                        result < 0 && result != -EBADF);
  if (attachment && resource.recovery_)
    control_failure("owned file close did not retire descriptor", result);

  if (!resource.recovery_)
    resource.descriptor_.number = -1;

  auto *waiter =
      resource.waiters_.exchange(&retired_, std::memory_order_acq_rel);
  while (waiter) {
    auto *next = waiter->next_;
    waiter->next_ = std::exchange(ready_close_, waiter);
    waiter = next;
  }
}

void native_service::deliver_close(native_close &waiter) noexcept {
  const auto result = waiter.resource_->close_error_;
  auto *quota = std::exchange(waiter.quota_, nullptr);
  const auto done = waiter.done_;
  auto *context = waiter.context_;

  quota->release();

  done(context, result);
}

bool native_service::deliver() noexcept {
  if (ready_close_) {
    auto *waiter = ready_close_;
    ready_close_ = waiter->next_;
    deliver_close(*waiter);

    return true;
  }

  for (auto &r : records_) {
    if (!r.outcome || r.cancel_ticket)
      continue;

    auto &op = *r.op;

    if (op.work_) {
      op.lifetime_.seal();
      op.work_.reset();
    }

    if (auto drain = op.lifetime_.try_take_drain()) {
      if (op.callback_) {
        observe(r, transfer_transition::callback_retiring);

        std::move(*op.callback_).retire(std::move(*drain));
        op.callback_.reset();
      } else {
        std::move(*drain).complete();
      }
    }

    auto finalizer = op.lifetime_.try_take_finalizer();
    if (!finalizer)
      continue;

    op.terminal_ = *r.outcome;
    auto &file = op.resource_;

    if (op.kind_ == operation_kind::write && file.file_ &&
        (!file.write_failure_ ||
         r.logical < file.write_failure_->identity.logical_id)) {
      if (auto *failure = std::get_if<io_error>(&op.terminal_))
        file.write_failure_ = *failure;
      else if (!op.buffer_.empty() &&
               std::holds_alternative<stopped>(op.terminal_))
        file.write_failure_ = error(r, std::errc::operation_canceled,
                                    effect_state::none, op.reason());
    }

    if (r.target)
      --active_;

    if (!op.buffer_.empty())
      payloads_.release();

    if (op.options_.deadline)
      timers_.release();

    file.transfers_.release();

    more_control_ = true;

    deliveries_.release();
    operations_.release();

    observe(r, transfer_transition::retired);
    if (r.target && op.fixed_buffer_)
      port_.registrations()->release(*op.fixed_buffer_, r.buffer_access);

    op.access_.reset();

    r = {};

    std::move(*finalizer).deliver();

    return true;
  }

  return false;
}

bool native_service::service_one(phase current) noexcept {
  check_owner();
  switch (current) {
  case phase::control:
    return more_control_ = control();
  case phase::deadlines:
    return more_deadlines_ = expire();
  case phase::admission:
    return more_admission_ = admit();
  case phase::delivery:
    return more_delivery_ = deliver();
  default:
    return false;
  }
}

bool native_service::pending() const noexcept {
  return more_control_ || more_deadlines_ || more_admission_ ||
         more_delivery_ ||
         std::any_of(records_.begin(), records_.end(), [&](auto const &r) {
           return r.target && !r.target_retired && !r.outcome && !r.cancel &&
                  port_.can_cancel(r.target_ticket) &&
                  port_.published(r.target_ticket) &&
                  (r.op->reason() != stop_reason::none ||
                   r.op->resource_.transfers_.is_sealed());
         });
}

bool native_service::stop_pending(std::uint64_t &cancel_ticket) const noexcept {
  bool stopped = false;

  for (auto const &r : records_) {
    if (!r.op || r.outcome || r.target_retired ||
        (r.op->reason() == stop_reason::none &&
         !r.op->resource_.transfers_.is_sealed()))
      continue;

    stopped = true;

    if (r.target && !r.cancel && port_.can_cancel(r.target_ticket) &&
        (!cancel_ticket || r.target_ticket < cancel_ticket))
      cancel_ticket = r.target_ticket;
  }

  return stopped;
}

bool native_service::quiescent() const noexcept {
  return operations_.empty() && sync_reservations_.empty() && !ready_close_ &&
         !active_ && !turn_ && !sync_turn_ &&
         std::all_of(resources_.begin(), resources_.end(),
                     [](auto *resource) { return !resource; });
}

void native_service::require_cleanup_requested() const noexcept {
  check_owner();

  if (std::any_of(resources_.begin(), resources_.end(), [](auto *resource) {
        return resource && !resource->transfers_.is_sealed();
      }))
    control_failure("file context destroyed with an open handle");
}

std::uint64_t native_service::completion_burst() const noexcept {
  // Every active target can have one cancel. Each attached resource has at
  // most one close, and the ring reserves two entries for its wake family.
  return std::uint64_t{2} * limits_.native_requests + limits_.resources + 2;
}
} // namespace sched_flow::io::uring

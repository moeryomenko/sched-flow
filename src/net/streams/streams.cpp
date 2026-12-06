#include "streams.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <utility>

namespace sched_flow::net::linux_native {

auto provided_buffer::observe(io::uring::client_event cqe) noexcept
    -> io::uring::receive::event {
  if (bundle) {
    const auto decoded = bundle->observe(cqe);
    if (!decoded)
      io::uring::control_failure("invalid receive bundle CQE", cqe.result);

    completion = *decoded;

    return {};
  }

  const auto event =
      publication.observe({cqe.flags, cqe.result}, id, bytes.size(),
                          on_event != nullptr, incremental);
  if (!allocation.owner || !event)
    io::uring::control_failure("invalid selected receive buffer", cqe.result);

  return *event;
}

} // namespace sched_flow::net::linux_native

namespace sched_flow::net::detail {
namespace native = linux_native;
namespace ring = io::uring;

namespace {
auto stream_error(int code, io::operation_kind kind,
                  io::stop_reason reason = {}) noexcept -> io::io_error {
  return {{code, std::generic_category()}, kind,  {}, 0,
          io::effect_state::none,          reason};
}
} // namespace

// Each slot has a singleton buffer ring. An armed request can select only the
// publication whose event and slice credits it reserves.
class stream_buffers {
public:
  explicit stream_buffers(ring::ring_owner &owner) noexcept
      : stream_buffers(
            owner,
            std::make_index_sequence<ring::ring_owner::provided_groups>{}) {}

  auto start(receive_profile requested) noexcept -> std::expected<void, int> {
    profile_ = requested;

    bundled_ = owner_.bundles_enabled();
    if (bundled_ && requested != receive_profile::one_shot)
      ring::control_failure("receive bundles require one-shot streams");

    for (auto &entry : slots_) {
      if (const auto status = open(entry); !status) {
        for (auto &opened : slots_) {
          if (std::exchange(opened.published_ring, nullptr))
            owner_.close_buffer_group(opened.native.group);
        }

        return status;
      }
    }

    return {};
  }

  [[nodiscard]] auto profile() const noexcept { return profile_; }
  [[nodiscard]] bool bundled() const noexcept { return bundled_; }

  [[nodiscard]] bool available() const noexcept {
    return std::ranges::any_of(
        slots_, [&](auto const &slot) { return available(slot); });
  }

  [[nodiscard]] auto
  acquire(native::provided_buffer::event_callback callback) noexcept
      -> std::expected<native::provided_buffer *, int> {
    const auto entry = std::ranges::find_if(
        slots_, [&](auto const &slot) { return available(slot); });
    if (entry == slots_.end())
      ring::control_failure("receive publication without capacity");

    auto &slot = *entry;

    if (!slot.published_ring) {
      if (const auto status = open(slot); !status)
        return std::unexpected(status.error());
    }

    slot.assigned = true;

    if (bundled_) {
      publish_bundle(slot);
      return &slot.native;
    }

    slot.native.on_event =
        profile_ == receive_profile::one_shot ? nullptr : callback;

    if (!slot.backing) {
      // The old target and any cancel ACK retired before assigned was cleared.
      // The account's idle check above requires every old slice to have
      // retired.
      memory::reservation reserved;

      const auto length =
          slot.native.incremental ? ring::receive::incremental_bytes : capacity;

      const memory::reserve_request request{&slot.unit, slot.storage, length};
      if (!account_.try_reserve(std::span{&request, 1},
                                std::span{&reserved, 1}))
        ring::control_failure("stream buffer credit lost");

      slot.backing = reserved.materialize();

      const auto bytes = slot.backing.writable_bytes();
      if (!bytes || bytes->size() != length)
        ring::control_failure("invalid receive buffer capacity");

      slot.native.bytes = *bytes;
      slot.native.allocation = slot.backing.identity();
      io_uring_buf_ring_add(slot.published_ring, bytes->data(), length,
                            slot.native.id, 0, 0);
      io_uring_buf_ring_advance(slot.published_ring, 1);
    }

    return &slot.native;
  }

  [[nodiscard]] auto slice(native::provided_buffer &buffer, std::size_t offset,
                           std::size_t length,
                           std::shared_ptr<stream_buffers> const &keep) noexcept
      -> received_chunk {
    auto &slot = checked_slot(buffer);

    if (!length || offset > buffer.publication.cursor ||
        length > buffer.publication.cursor - offset)
      ring::control_failure("invalid completed receive range");

    auto lease =
        memory::const_buffer_lease::slice(slot.backing, offset, length);
    if (!lease)
      ring::control_failure("invalid receive slice");

    return received_chunk{keep, std::move(*lease)};
  }

  void finish(native::provided_buffer &buffer) noexcept {
    auto &slot = checked_slot(buffer);

    if (buffer.publication.selected || buffer.incremental) {
      if (!buffer.publication.released) {
        // The target and its cancellation have retired, but a partly
        // consumed entry can remain offered. Unregister to acquire the
        // separate native-release barrier before retiring this publication.
        owner_.close_buffer_group(buffer.group);

        slot.published_ring = nullptr;
      }

      slot.backing.reset();

      buffer.bytes = {};
      buffer.allocation = {};
      buffer.publication = {};
    }
    // An unselected ordinary entry remains published without an ID or
    // generation change.
    buffer.on_event = nullptr;
    slot.assigned = false;
  }

  [[nodiscard]] auto
  finish_bundle(native::provided_buffer &buffer, bool deliver,
                std::shared_ptr<stream_buffers> const &keep) noexcept
      -> std::array<std::optional<received_chunk>,
                    ring::receive_bundle_entries> {
    if (buffer.group >= slots_.size())
      ring::control_failure("invalid receive bundle group");

    auto &slot = slots_[buffer.group];

    auto &group = slot.bundle;

    if (!slot.assigned || &slot.native != &buffer ||
        buffer.completion.size > group.offered)
      ring::control_failure("unowned receive bundle");

    if (buffer.completion.final &&
        owner_.buffer_group_head(buffer.group) !=
            static_cast<std::uint16_t>(group.head + buffer.completion.size))
      ring::control_failure("receive bundle CQE disagrees with group head");

    std::array<std::optional<received_chunk>, ring::receive_bundle_entries>
        chunks{};

    for (unsigned i = 0; i != buffer.completion.size; ++i) {
      const auto [id, position, length] = buffer.completion.slices[i];
      if (position != (group.head & bundle_mask) ||
          id != bundle_ids[position] || !group.backing[position])
        ring::control_failure("unowned receive bundle slice");
      if (deliver && length) {
        auto lease = memory::const_buffer_lease::slice(group.backing[position],
                                                       0, length);
        if (!lease)
          ring::control_failure("invalid receive bundle slice");

        chunks[i] = received_chunk{keep, std::move(*lease)};
      }

      group.backing[position].reset();
      --group.offered;
      ++group.head;
    }

    buffer.bundle.reset();
    buffer.completion = {};
    slot.assigned = false;

    return chunks;
  }

private:
  struct slot;
  [[nodiscard]] auto checked_slot(native::provided_buffer &buffer) noexcept
      -> slot & {
    if (buffer.group >= slots_.size())
      ring::control_failure("invalid receive buffer group");

    auto &slot = slots_[buffer.group];

    if (!slot.assigned || &slot.native != &buffer || !slot.backing ||
        slot.backing.identity() != buffer.allocation)
      ring::control_failure("unowned receive publication");

    return slot;
  }

public:
  void returned() noexcept {
    // The backing may outlive the context. Shutdown seals and drains this gate
    // before allowing the ring owner to disappear.
    if (returns_.try_acquire()) {
      static_cast<void>(owner_.notify());
      returns_.release();
    }
  }

  [[nodiscard]] bool seal_returns() noexcept {
    returns_.seal();
    return returns_.drained();
  }

  void retire() noexcept {
    // ring_owner has unregistered the groups and retired all target/cancel
    // events. Any delivered slices still retain their backing independently.
    for (auto &entry : slots_) {
      if (entry.assigned)
        ring::control_failure("retiring active receive buffer");

      entry.published_ring = nullptr;
      entry.native.bytes = {};
      entry.native.allocation = {};
      entry.backing.reset();

      for (auto &lease : entry.bundle.backing)
        lease.reset();
    }
  }

private:
  static constexpr unsigned capacity = 4096;
  static constexpr unsigned bundle_mask = ring::receive_bundle_entries - 1;
  static constexpr std::array<std::uint16_t, ring::receive_bundle_entries>
      bundle_ids{47, 19};
  struct bundle_storage {
    explicit bundle_storage(memory::root_account &account) noexcept
        : units{memory::unit_slot{account}, memory::unit_slot{account}} {}

    std::array<memory::unit_slot, ring::receive_bundle_entries> units;
    std::array<std::array<std::byte, capacity>, ring::receive_bundle_entries>
        bytes;
    std::array<memory::buffer_lease, ring::receive_bundle_entries> backing;
    std::uint16_t head{};
    unsigned offered{};
  };
  struct slot {
    slot(memory::root_account &account, std::uint16_t index) noexcept
        : unit(account), native{index, index}, bundle(account) {}

    memory::unit_slot unit;
    std::array<std::byte, capacity> storage;
    native::provided_buffer native;
    io_uring_buf_ring *published_ring{};
    memory::buffer_lease backing;
    bundle_storage bundle;
    bool assigned{};
  };

  [[nodiscard]] bool available(slot const &entry) const noexcept {
    if (entry.assigned)
      return false;

    auto const &group = entry.bundle;

    return bundled_
               ? group.offered || group.units[group.head & bundle_mask].idle()
               : entry.backing || entry.unit.idle();
  }

  void publish_bundle(slot &entry) noexcept {
    auto &group = entry.bundle;

    for (; group.offered != ring::receive_bundle_entries; ++group.offered) {
      const auto position = (group.head + group.offered) & bundle_mask;
      if (!group.units[position].idle())
        break;

      memory::reservation reserved;

      const memory::reserve_request request{&group.units[position],
                                            group.bytes[position], capacity};
      if (!account_.try_reserve(std::span{&request, 1},
                                std::span{&reserved, 1}))
        ring::control_failure("receive bundle buffer credit lost");

      group.backing[position] = reserved.materialize();

      const auto bytes = group.backing[position].writable_bytes();
      if (!bytes || bytes->size() != capacity)
        ring::control_failure("invalid receive bundle buffer");

      io_uring_buf_ring_add(entry.published_ring, bytes->data(), capacity,
                            bundle_ids[position], bundle_mask, 0);
      io_uring_buf_ring_advance(entry.published_ring, 1);
    }

    std::array<ring::bundle_buffer, ring::receive_bundle_entries> order{};
    for (unsigned i = 0; i != group.offered; ++i)
      order[i] = {bundle_ids[(group.head + i) & bundle_mask], capacity};

    entry.native.bundle.emplace(std::span{order}.first(group.offered),
                                group.head);
  }

  auto open(slot &entry) noexcept -> std::expected<void, int> {
    entry.native.incremental =
        profile_ == receive_profile::incremental_multishot;

    auto opened = owner_.open_buffer_group(
        entry.native.group,
        entry.native.incremental ? ring::receive::incremental_registration : 0U,
        bundled_ ? ring::receive_bundle_entries : 1);
    if (!opened)
      return std::unexpected(opened.error());

    entry.published_ring = *opened;

    return {};
  }

  template <std::size_t... Indices>
  stream_buffers(ring::ring_owner &owner,
                 std::index_sequence<Indices...>) noexcept
      : owner_(owner),
        slots_{slot{account_, static_cast<std::uint16_t>(Indices)}...} {
    if (!account_.configure(capacity * slots_.size() *
                                ring::receive_bundle_entries,
                            capacity, 1))
      ring::control_failure("invalid stream buffer account");
  }

  ring::ring_owner &owner_;
  ring::publication_gate returns_{ring::publication_gate::max_capacity};
  memory::root_account account_;
  std::array<slot, ring::ring_owner::provided_groups> slots_;
  receive_profile profile_{};
  bool bundled_{};
};

stream_state::stream_state(std::shared_ptr<socket_control> socket, bool accept)
    : source(std::move(socket)), accepting(accept) {
  if (accepting)
    spare_accept.emplace(accept_credit{
        {},
        std::make_shared<socket_control>(socket_control{source->link, {}})});
}

auto stream_state::end() const noexcept -> socket_outcome {
  if (accepting)
    return std::optional<accepted_socket>{};

  return std::optional<received_chunk>{};
}

auto stream_state::handle(std::shared_ptr<stream_state> self) const noexcept
    -> socket_outcome {
  if (accepting)
    return accept_stream{std::move(self)};

  return receive_stream{std::move(self)};
}

auto stream_state::operation_kind() const noexcept -> io::operation_kind {
  return accepting ? io::operation_kind::accept : io::operation_kind::receive;
}

void stream_state::enqueue(socket_outcome result) noexcept {
  if (size == queue.size())
    ring::control_failure("stream delivery credit lost");

  queue[(head + size++) % queue.size()] = std::move(result);
}

auto stream_state::dequeue() noexcept -> socket_outcome {
  auto result = std::exchange(queue[head], std::monostate{});
  head = (head + 1) % queue.size();
  --size;

  return result;
}

void stream_state::discard() noexcept {
  closing = true;

  while (size)
    static_cast<void>(dequeue());

  spare_accept.reset();
}

void stream_state::lane_retired(void *context, bool discard_tail) noexcept {
  auto &self = *static_cast<stream_state *>(context);

  if (discard_tail)
    self.discard();

  self.retired = true;
}

bool stream_state::receive_event(void *context, ring::receive::event event,
                                 int result, io::request_identity id) noexcept {
  auto &self = *static_cast<stream_state *>(context);

  if (self.closing || self.terminal)
    return false;

  auto &buffer = *self.inflight_buffer;
  if (event.fragment_exhausted) {
    self.terminal = stream_error(ENOBUFS, self.operation_kind());
    self.terminal->effects = io::effect_state::unknown;
    self.terminal->identity = id;

    return true;
  }
  if (event.length) {
    self.enqueue(std::optional{
        self.buffers->slice(buffer, event.offset, event.length, self.buffers)});
  } else if (result == 0) {
    self.eof = true;
  } else if (result != -ENOBUFS || !buffer.publication.selected) {
    self.terminal = stream_error(-result, self.operation_kind());
    self.terminal->identity = id;
  }
  return event.request_more && !event.length;
}

void stream_state::native_done(void *context, native::outcome result) noexcept {
  auto &self = *static_cast<stream_state *>(context);

  auto const *transfer = std::get_if<io::transfer_result>(&result);

  if (auto *buffer = std::exchange(self.inflight_buffer, nullptr)) {
    if (buffer->bundle) {
      auto chunks = self.buffers->finish_bundle(
          *buffer, transfer && !self.closing, self.buffers);
      for (auto &chunk : chunks) {
        if (chunk)
          self.enqueue(std::move(chunk));
      }
    } else {
      if (transfer && transfer->bytes && !self.closing)
        self.enqueue(std::optional{
            self.buffers->slice(*buffer, 0, transfer->bytes, self.buffers)});

      self.buffers->finish(*buffer);
    }
  }

  auto accepted_control = std::move(self.inflight_accept);

  if (self.closing || self.terminal ||
      std::holds_alternative<std::monostate>(result))
    return;
  if (auto *accepted = std::get_if<native::accepted_socket>(&result)) {
    accepted_control->socket = std::move(accepted->socket);
    self.enqueue(std::optional{accepted_socket{
        socket_access::handle(std::move(accepted_control)), accepted->peer}});
  } else if (transfer) {
    self.eof = transfer->end == io::end_condition::end_of_stream;
  } else if (auto *error = std::get_if<io::io_error>(&result)) {
    self.terminal = *error;
  } else if (std::holds_alternative<native::stopped>(result)) {
    self.terminal = stream_error(ECANCELED, self.operation_kind(),
                                 io::stop_reason::shutdown);
  } else {
    ring::control_failure("invalid native stream result");
  }
}

bool stream_state::consumer_ready() const noexcept {
  return consumer &&
         (size || terminal || eof || closing ||
          consumer->stop.load(std::memory_order_acquire) ||
          (consumer->deadline && *consumer->deadline <= ring::clock::now()));
}

auto stream_state::consume(stream_waiter const &waiter) noexcept
    -> socket_outcome {
  if (!closing && close_requested.load(std::memory_order_acquire))
    discard();
  // The stop observation is the delivery decision. Before it wins the event
  // belongs to the stream; once committed the result survives callback
  // teardown.
  if (waiter.stop.load(std::memory_order_acquire))
    return stopped{};
  if (waiter.deadline && *waiter.deadline <= ring::clock::now())
    return stream_error(ETIMEDOUT, operation_kind(), io::stop_reason::deadline);
  if (size)
    return dequeue();

  if (!closing && terminal)
    return *terminal;

  return end();
}

void stream_state::deliver() noexcept {
  auto *waiter = std::exchange(consumer, nullptr);
  waiter->done(waiter->context, consume(*waiter));
}

stream_service::stream_service(ring::ring_owner &owner,
                               native::socket_service &sockets)
    : sockets_(sockets), buffers_(std::make_shared<stream_buffers>(owner)) {}

auto stream_service::start(receive_profile profile) noexcept
    -> std::expected<void, int> {
  return buffers_->start(profile);
}

auto stream_service::profile() const noexcept -> receive_profile {
  return buffers_->profile();
}

auto stream_service::open(std::shared_ptr<stream_state> stream) noexcept
    -> socket_outcome {
  const auto empty =
      std::ranges::find_if(streams_, [](auto const &slot) { return !slot; });
  if (empty == streams_.end())
    return stream_error(ENOBUFS, stream->operation_kind());
  auto lane =
      sockets_.claim_stream_lane(stream->source->socket, stream->accepting,
                                 stream_state::lane_retired, stream.get());
  if (!lane)
    return lane.error();

  stream->lane = std::move(*lane);
  if (!stream->accepting)
    stream->buffers = buffers_;

  *empty = stream;

  return stream->handle(std::move(stream));
}

auto stream_service::attach(stream_state &stream, stream_waiter &waiter,
                            std::optional<accept_credit> credit) noexcept
    -> std::optional<socket_outcome> {
  if (stream.consumer)
    return stream_error(EBUSY, stream.operation_kind());
  if (stream.retired)
    return stream.closing ? stream.end() : stream.consume(waiter);

  stream.consumer = &waiter;

  if (credit && !stream.spare_accept && !stream.closing && !stream.terminal)
    stream.spare_accept = std::move(credit);

  return std::nullopt;
}

bool stream_service::can_admit(stream_state const &stream) const noexcept {
  return !stream.closing && sockets_.lane_open(stream.lane) &&
         !stream.terminal && !stream.eof &&
         (!stream.accepting &&
                  (profile() == receive_profile::incremental_multishot ||
                   buffers_->bundled())
              ? stream.size == 0
              : stream.size < 2) &&
         (stream.accepting
              ? !stream.inflight_accept && stream.spare_accept.has_value()
              : !stream.inflight_buffer && buffers_->available());
}

bool stream_service::should_discard(stream_state const &stream) const noexcept {
  return !stream.closing && !sockets_.lane_open(stream.lane) &&
         (stream.close_requested.load(std::memory_order_acquire) ||
          sockets_.lane_discard(stream.lane));
}

void stream_service::admit(stream_state &stream) noexcept {
  const auto post = [&](native::operation request) {
    const auto posted =
        sockets_.post(std::move(request), stream_state::native_done, &stream);
    if (!posted)
      stream_state::native_done(&stream, posted.error());
  };

  if (stream.accepting) {
    if (!stream.spare_accept)
      ring::control_failure("accept stream admission without credit");

    auto credit = std::move(*stream.spare_accept);
    stream.spare_accept.reset();
    stream.inflight_accept = std::move(credit.result);
    post(native::accept(stream.lane, std::move(credit.native)));
  } else if (auto buffer = buffers_->acquire(stream_state::receive_event)) {
    stream.inflight_buffer = *buffer;
    post(native::receive_some(stream.lane, **buffer));
  } else {
    stream.terminal = stream_error(buffer.error(), stream.operation_kind());
    sockets_.fail_stream(stream.lane);
  }
}

bool stream_service::service_one(ring::phase phase) noexcept {
  if (phase == ring::phase::admission) {
    for (std::size_t i = 0; i != streams_.size(); ++i) {
      const auto slot = (admission_cursor_ + i) % streams_.size();
      if (auto &stream = streams_[slot]; stream && can_admit(*stream)) {
        admission_cursor_ = (slot + 1) % streams_.size();
        admit(*stream);

        return true;
      }
    }
  } else if (phase == ring::phase::delivery) {
    for (auto &slot : streams_) {
      auto stream = slot;
      if (!stream)
        continue;
      if (should_discard(*stream))
        stream->discard();
      if (stream->retired && !stream->size && !stream->inflight_accept &&
          !stream->inflight_buffer) {
        slot.reset();

        stream->buffers.reset();
        if (stream->consumer)
          stream->deliver();

        return true;
      }
      if (stream->consumer_ready()) {
        stream->deliver();
        return true;
      }
    }
  }

  return false;
}

bool stream_service::pending() const noexcept {
  return std::ranges::any_of(streams_, [&](auto const &stream) {
    return stream && (stream->consumer_ready() || can_admit(*stream) ||
                      should_discard(*stream) ||
                      (stream->retired && !stream->size &&
                       !stream->inflight_accept && !stream->inflight_buffer));
  });
}

bool stream_service::has_waiters() const noexcept {
  return std::ranges::any_of(
      streams_, [](auto const &stream) { return stream && stream->consumer; });
}

bool stream_service::has_streams() const noexcept {
  return std::ranges::any_of(streams_,
                             [](auto const &stream) { return bool(stream); });
}

auto stream_service::deadline() const noexcept -> native::deadline {
  native::deadline next;
  for (auto const &stream : streams_) {
    if (stream && stream->consumer && stream->consumer->deadline &&
        (!next || *stream->consumer->deadline < *next))
      next = stream->consumer->deadline;
  }

  return next;
}

bool stream_service::seal_returns() noexcept {
  return buffers_->seal_returns();
}

void stream_service::retire_buffers() noexcept {
  buffers_->retire();

  for (auto &stream : streams_) {
    if (stream) {
      stream->discard();

      stream->buffers.reset();

      stream.reset();
    }
  }
}
} // namespace sched_flow::net::detail

namespace sched_flow::net {
received_chunk::received_chunk(std::shared_ptr<detail::stream_buffers> buffers,
                               memory::const_buffer_lease lease) noexcept
    : buffers_(std::move(buffers)), lease_(std::move(lease)) {}

auto received_chunk::operator=(received_chunk const &other) noexcept
    -> received_chunk & {
  return *this = received_chunk(other);
}

auto received_chunk::operator=(received_chunk &&other) noexcept
    -> received_chunk & {
  if (this != &other) {
    // Release the lease while the old account and storage are still retained.
    auto old = std::move(*this);

    buffers_ = std::move(other.buffers_);
    lease_ = std::move(other.lease_);
  }

  return *this;
}

received_chunk::~received_chunk() {
  const auto unit = lease_.identity().owner;
  lease_ = {};

  if (unit && unit->idle())
    buffers_->returned();
}
} // namespace sched_flow::net

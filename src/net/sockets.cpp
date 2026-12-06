#include "sockets.hpp"

#include "bundle/suffix.hpp"

#include "native_endpoint.hpp"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <stdexcept>
#include <utility>

namespace sched_flow::net::linux_native {
using io::linux_native::decode_endpoint;
using io::linux_native::encode_endpoint;
using io::linux_native::native_endpoint;
using io::uring::clock;
using io::uring::control_failure;

namespace {
enum class socket_phase : std::uint8_t {
  created,
  connecting,
  established,
  send_half_closed,
  closing,
  closed
};

enum class native_step : std::uint8_t {
  transfer,
  readiness,
  connect_ready,
  connect_status
};

auto system_error(int code, io::operation_kind kind) noexcept -> io::io_error {
  return {{code, std::generic_category()}, kind, {}, 0, io::effect_state::none};
}

auto family(endpoint const &address) noexcept -> address_family {
  return address.ipv4() ? address_family::ipv4 : address_family::ipv6;
}

auto sockaddr_pointer(native_endpoint &address) noexcept -> sockaddr * {
  return reinterpret_cast<sockaddr *>(&address.storage);
}

auto decode(native_endpoint const &address) noexcept
    -> std::optional<endpoint> {
  if (address.size > sizeof(address.storage))
    return std::nullopt;

  const auto decoded = decode_endpoint(address.bytes());
  if (!decoded)
    return std::nullopt;

  return *decoded;
}
} // namespace

struct detail::socket_state {
  ~socket_state() {
    if (fd >= 0)
      static_cast<void>(::close(fd));
  }

  socket_service *service{};
  socket_service::role kind{};
  address_family family{};
  int fd = -1;
  std::size_t slot{};
  socket_phase phase = socket_phase::created;
  unsigned pending{};
  bool shutdown_pending{};
  bool stream_receive{};
  bool stream_failed{};
  bool preserve_stream_tail{};
  socket_service::lane_retirement stream_retired{};
  void *stream_context{};
  bool ip = true;
  bool zero_copy_eligible{};
  io::uring::ring_owner *ring{};
  std::shared_ptr<io::uring::publication_gate> close_quota;
  std::atomic<close_waiter *> waiters{};
  std::optional<io::io_error> close_error;
};

close_waiter close_waiter::retired_;

close_waiter::close_waiter(socket_handle const &socket, completion done,
                           void *context)
    : resource_(socket.state_), done_(done), context_(context) {
  if (!done_)
    control_failure("invalid socket close completion");

  if (resource_) {
    auto quota = resource_->close_quota;
    if (!quota->try_acquire())
      throw std::system_error(std::make_error_code(std::errc::no_buffer_space));

    quota_ = std::move(quota);
  }
}

close_waiter::~close_waiter() {
  if (quota_ && started_)
    control_failure("started socket close destroyed before delivery");
  if (quota_)
    quota_->release();
}

void close_waiter::start() noexcept {
  if (std::exchange(started_, true))
    control_failure("socket close started twice");

  auto resource = resource_;
  if (!resource) {
    done_(context_, system_error(EBADF, io::operation_kind::close));
    return;
  }
  auto *ring = resource->ring;

  auto *head = resource->waiters.load(std::memory_order_acquire);
  do {
    if (head == &retired_) {
      deliver();
      return;
    }

    next_ = head;
  } while (!resource->waiters.compare_exchange_weak(
      head, this, std::memory_order_acq_rel, std::memory_order_acquire));
  // The waiter can finish as soon as it is published. Only the caller's
  // independently-lived ring and the local resource guard remain in use.
  static_cast<void>(ring->notify());
}

void close_waiter::deliver() noexcept {
  const auto error = resource_->close_error;

  auto *done = done_;

  auto *context = context_;

  auto quota = std::move(quota_);
  resource_.reset();

  quota->release();

  done(context, error ? outcome{*error} : outcome{std::monostate{}});
}

struct socket_service::direct_batch {
  io::uring::direct_accept::batch slots;
  direct_accept_result result;
  std::uint64_t maintenance{};
  bool closing_slot{};
};

struct socket_service::record {
  record(operation op, io::request_identity id, completion complete,
         void *context, std::atomic<bool> const *requested) noexcept
      : op(std::move(op)), id(id), done(complete), context(context),
        requested(requested) {}

  operation op;
  io::request_identity id;
  completion done;
  void *context;
  std::atomic<bool> const *requested;
  native_endpoint address;
  iovec vector{};
  msghdr message{};
  std::optional<outcome> result;
  std::size_t progress{};
  unsigned offered{};
  io::stop_reason stop{};
  native_step step{};
  std::uint64_t target{};
  std::uint64_t target_ticket{};
  std::uint64_t last_target{};
  std::uint64_t cancel{};
  io::uring::send_lifetime send_memory;
  std::optional<direct_batch> direct;
  bool target_zero_copy{};
  bool cancel_sent{};
  bool committed{};
  bool managing{};
  int management_fd = -1;
  int management_result{};
};

// A single in-flight management slot. The logical records own all input,
// output and descriptor lifetimes across worker publication and return.
class socket_service::management {
public:
  explicit management(io::uring::ring_owner &ring)
      : ring_(ring), worker_([this] { run(); }) {}
  ~management() {
    if (busy_)
      std::terminate();

    stopping_.store(true, std::memory_order_relaxed);
    wake();
    worker_.join();
  }

  bool available() const noexcept { return !busy_; }
  bool ready() const noexcept {
    return returned_.load(std::memory_order_acquire) != nullptr;
  }

  void post(record &op) noexcept {
    busy_ = true;

    work_.store(&op, std::memory_order_release);
    wake();
  }

  auto take() noexcept -> record * {
    auto *op = returned_.exchange(nullptr, std::memory_order_acq_rel);
    if (op)
      busy_ = false;

    return op;
  }

private:
  void wake() noexcept {
    pending_.store(true, std::memory_order_release);
    pending_.notify_one();
  }

  void run() noexcept {
    for (;;) {
      pending_.wait(false, std::memory_order_acquire);

      pending_.store(false, std::memory_order_relaxed);
      if (stopping_.load(std::memory_order_relaxed))
        return;

      auto *op = work_.exchange(nullptr, std::memory_order_acquire);
      if (!op)
        std::terminate();

      op->management_result = invoke_management(*op);
      returned_.store(op, std::memory_order_release);
      // The owner can free the record as soon as the return is published.
      static_cast<void>(ring_.notify());
    }
  }

  io::uring::ring_owner &ring_;
  std::atomic<record *> work_{};
  std::atomic<record *> returned_{};
  std::atomic<bool> pending_{};
  std::atomic<bool> stopping_{};
  bool busy_{};
  std::jthread worker_;
};

operation::operation(action kind, deadline limit)
    : kind_(kind), socket_(std::make_shared<detail::socket_state>()),
      deadline_(limit) {}

auto make_tcp_socket(address_family family, deadline limit) -> operation {
  operation op{operation::action::make_tcp, limit};

  op.family_ = family;

  return op;
}

auto make_udp_socket(address_family family, deadline limit) -> operation {
  operation op{operation::action::make_udp, limit};

  op.family_ = family;

  return op;
}

auto listen(endpoint local, int backlog, deadline limit) -> operation {
  operation op{operation::action::listen, limit};

  op.peer_ = local;
  op.family_ = family(local);
  op.setup_argument_ = backlog;

  return op;
}

auto bind(socket_handle const &socket, endpoint local, deadline limit) noexcept
    -> operation {
  operation op{operation::action::bind, socket, limit};

  op.peer_ = local;

  return op;
}

auto local_endpoint(socket_handle const &socket, deadline limit) noexcept
    -> operation {
  return {operation::action::local_endpoint, socket, limit};
}

auto adopt_stream(int descriptor, deadline limit) -> operation {
  operation op{operation::action::adopt_stream, limit};

  op.setup_argument_ = descriptor;

  return op;
}

auto connect(socket_handle const &socket, endpoint peer,
             deadline limit) noexcept -> operation {
  operation op{operation::action::connect, socket, limit};

  op.peer_ = peer;

  return op;
}

auto accept(socket_handle const &socket, deadline limit) -> operation {
  operation op{operation::action::accept, socket, limit};

  op.accepted_ = std::make_shared<detail::socket_state>();

  return op;
}

auto accept_direct(socket_handle const &socket, deadline limit) -> operation {
  operation op{operation::action::accept_direct, socket, limit};

  for (auto &credit : op.direct_sockets_)
    credit = std::make_shared<detail::socket_state>();

  return op;
}

accept_reservation::accept_reservation()
    : resource_(std::make_shared<detail::socket_state>()) {}

auto accept(receive_lane const &lane, accept_reservation reservation) noexcept
    -> operation {
  return operation{lane, std::move(reservation)};
}

auto receive_some(socket_handle const &socket, io::mutable_buffer bytes,
                  deadline limit) noexcept -> operation {
  operation op{operation::action::receive_some, socket, limit};

  op.output_ = bytes;

  return op;
}

auto receive_some(receive_lane const &lane, io::mutable_buffer bytes,
                  deadline limit) noexcept -> operation {
  operation op{lane, limit};

  op.output_ = bytes;

  return op;
}

auto receive_some(receive_lane const &lane, provided_buffer &buffer) noexcept
    -> operation {
  operation op{lane, deadline{}};

  op.provided_ = &buffer;

  return op;
}

auto receive_exactly(socket_handle const &socket, io::mutable_buffer bytes,
                     deadline limit) noexcept -> operation {
  operation op{operation::action::receive_exactly, socket, limit};

  op.output_ = bytes;

  return op;
}

auto send_some(socket_handle const &socket, io::const_buffer bytes,
               deadline limit, bool prefer_zero_copy) noexcept -> operation {
  operation op{operation::action::send_some, socket, limit};

  op.input_ = bytes;
  op.prefer_zero_copy_send_ = prefer_zero_copy;

  return op;
}

auto send_owned(socket_handle const &socket, memory::const_buffer_lease lease,
                deadline limit, bool prefer_zero_copy) noexcept -> operation {
  auto op = send_some(socket, lease.bytes(), limit, prefer_zero_copy);
  op.owned_.emplace(std::move(lease));

  return op;
}

auto send_all(socket_handle const &socket, io::const_buffer bytes,
              deadline limit, bool prefer_zero_copy) noexcept -> operation {
  operation op{operation::action::send_all, socket, limit};

  op.input_ = bytes;
  op.prefer_zero_copy_send_ = prefer_zero_copy;

  return op;
}

auto send_bundle(socket_handle const &socket,
                 std::span<memory::const_buffer_lease const> buffers,
                 deadline limit, bool prefer_zero_copy) noexcept -> operation {
  operation op{operation::action::send_bundle, socket, limit};

  op.bundle_size_ = buffers.size();
  op.prefer_zero_copy_send_ = prefer_zero_copy;

  if (buffers.size() <= op.bundle_input_.size())
    std::ranges::copy(buffers, op.bundle_input_.begin());

  return op;
}

auto receive_from(socket_handle const &socket, io::mutable_buffer bytes,
                  deadline limit) noexcept -> operation {
  operation op{operation::action::receive_from, socket, limit};

  op.output_ = bytes;

  return op;
}

auto send_to(socket_handle const &socket, io::const_buffer bytes, endpoint peer,
             deadline limit) noexcept -> operation {
  operation op{operation::action::send_to, socket, limit};

  op.input_ = bytes;
  op.peer_ = peer;

  return op;
}

auto shutdown_send(socket_handle const &socket, deadline limit) noexcept
    -> operation {
  return {operation::action::shutdown_send, socket, limit};
}

socket_service::socket_service(io::uring::ring_owner &ring,
                               socket_limits limits)
    : ring_(ring), limits_(limits), owner_(std::this_thread::get_id()),
      send_requests_(limits.send_notifications) {
  if (!limits_.operations || !limits_.lane_depth ||
      limits_.lane_depth > limits_.operations || !limits_.resources ||
      limits_.native_requests < native_by_lane_.size() ||
      limits_.native_requests > limits_.operations ||
      !limits_.stream_segment_bytes || limits_.stream_segment_bytes > INT_MAX ||
      !limits_.datagram_bytes || limits_.datagram_bytes > INT_MAX ||
      !limits_.close_waiters ||
      limits_.close_waiters > io::uring::publication_gate::max_capacity ||
      !limits_.context_generation)
    throw std::invalid_argument("invalid socket service limits");
  records_.resize(limits_.operations);
  resources_.resize(limits_.resources);
  close_quota_ =
      std::make_shared<io::uring::publication_gate>(limits_.close_waiters);
  management_ = std::make_unique<management>(ring_);
  ring_.bind_client(this);
}

socket_service::~socket_service() { ring_.bind_client(nullptr); }

void socket_service::check_owner() const noexcept {
  if (std::this_thread::get_id() != owner_)
    control_failure("socket operation outside owner thread");
}

bool socket_service::owns(detail::socket_state const *state) const noexcept {
  return state && state->service == this &&
         (state->phase == socket_phase::closed ||
          (state->slot < resources_.size() &&
           resources_[state->slot].lock().get() == state));
}

bool socket_service::reserve(
    std::shared_ptr<detail::socket_state> const &state) noexcept {
  const auto free = std::ranges::find_if(
      resources_, [](auto const &slot) { return slot.expired(); });
  if (free == resources_.end())
    return false;

  state->service = this;
  state->ring = &ring_;
  state->close_quota = close_quota_;
  state->slot = static_cast<std::size_t>(free - resources_.begin());
  *free = state;

  return true;
}

namespace {
auto inspect_stream(int descriptor, native_endpoint &peer) noexcept -> int {
  int type{};

  socklen_t type_size = sizeof(type);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_TYPE, &type, &type_size) < 0)
    return -errno;
  const auto status = ::fcntl(descriptor, F_GETFL);
  if (status < 0)
    return -errno;
  const auto flags = ::fcntl(descriptor, F_GETFD);
  if (flags < 0)
    return -errno;
  linger linger_option{};

  socklen_t linger_size = sizeof(linger_option);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_LINGER, &linger_option,
                   &linger_size) < 0)
    return -errno;
  if (type != SOCK_STREAM || !(static_cast<unsigned>(status) & O_NONBLOCK) ||
      !(static_cast<unsigned>(flags) & FD_CLOEXEC) || linger_option.l_onoff)
    return -EINVAL;
  peer.size = sizeof(peer.storage);
  if (::getpeername(descriptor, sockaddr_pointer(peer), &peer.size) < 0)
    return -errno;
  return descriptor;
}
} // namespace

auto socket_service::claim_receive_lane(socket_handle const &socket) noexcept
    -> std::expected<receive_lane, io::io_error> {
  return claim_stream_lane(socket, false, nullptr, nullptr);
}

auto socket_service::claim_stream_lane(socket_handle const &socket,
                                       bool accepting, lane_retirement retired,
                                       void *context) noexcept
    -> std::expected<receive_lane, io::io_error> {
  check_owner();

  const auto operation =
      accepting ? io::operation_kind::accept : io::operation_kind::receive;

  auto state = socket.state_;
  if (!owns(state.get()) ||
      state->waiters.load(std::memory_order_acquire) != nullptr ||
      (accepting ? state->kind != role::listener
                 : (state->kind != role::stream ||
                    (state->phase != socket_phase::established &&
                     state->phase != socket_phase::send_half_closed))))
    return std::unexpected(system_error(ENOTCONN, operation));
  if (state->stream_receive ||
      std::ranges::any_of(records_, [&](auto const &slot) {
        return slot && slot->op.socket_ == state &&
               direction(slot->op.kind_) == lane::receive;
      }))
    return std::unexpected(system_error(EBUSY, operation));
  state->stream_receive = true;
  state->stream_retired = retired;
  state->stream_context = context;

  return receive_lane{std::move(state)};
}

bool socket_service::lane_open(receive_lane const &lane) const noexcept {
  check_owner();

  return lane.socket_ && !shutting_down_ && !lane.socket_->stream_failed &&
         lane.socket_->phase != socket_phase::closing &&
         lane.socket_->phase != socket_phase::closed &&
         lane.socket_->waiters.load(std::memory_order_acquire) == nullptr;
}

bool socket_service::lane_discard(receive_lane const &lane) const noexcept {
  check_owner();

  const auto &state = *lane.socket_;

  if (state.phase == socket_phase::closed)
    return !state.preserve_stream_tail;

  return shutting_down_ || !state.stream_failed ||
         state.waiters.load(std::memory_order_acquire) != nullptr;
}

void socket_service::fail_stream(receive_lane const &lane) noexcept {
  check_owner();

  lane.socket_->stream_failed = true;
}

bool socket_service::has_public_operations() const noexcept {
  check_owner();

  return ready_close_ || std::ranges::any_of(records_, [](auto const &slot) {
           return slot && !slot->op.stream_receive_;
         });
}

auto socket_service::direction(action op) noexcept -> lane {
  switch (op) {
  case action::make_tcp:
  case action::make_udp:
  case action::listen:
  case action::bind:
  case action::local_endpoint:
  case action::adopt_stream:
  case action::connect:
    return lane::setup;
  case action::accept:
  case action::accept_direct:
  case action::receive_some:
  case action::receive_exactly:
  case action::receive_from:
    return lane::receive;
  case action::send_some:
  case action::send_all:
  case action::send_bundle:
  case action::send_to:
  case action::shutdown_send:
    return lane::send;
  }

  control_failure("invalid socket action");
}

auto socket_service::kind(action op) noexcept -> io::operation_kind {
  switch (op) {
  case action::make_tcp:
  case action::make_udp:
    return io::operation_kind::open;
  case action::listen:
  case action::bind:
  case action::local_endpoint:
  case action::adopt_stream:
    return io::operation_kind::provider_management;
  case action::connect:
    return io::operation_kind::connect;
  case action::accept:
  case action::accept_direct:
    return io::operation_kind::accept;
  case action::receive_some:
  case action::receive_exactly:
    return io::operation_kind::receive;
  case action::send_some:
  case action::send_all:
  case action::send_bundle:
    return io::operation_kind::send;
  case action::receive_from:
    return io::operation_kind::receive_datagram;
  case action::send_to:
    return io::operation_kind::send_datagram;
  case action::shutdown_send:
    return io::operation_kind::shutdown_send;
  }

  control_failure("invalid socket action");
}

bool socket_service::creates_resource(action type) noexcept {
  return type == action::make_tcp || type == action::make_udp ||
         type == action::listen || type == action::adopt_stream;
}

bool socket_service::uses_management(record const &op) noexcept {
  const auto type = op.op.kind_;

  return creates_resource(type) || type == action::bind ||
         type == action::local_endpoint ||
         op.step == native_step::connect_status;
}

auto socket_service::post(operation op, completion done, void *context,
                          std::atomic<bool> const *requested) noexcept
    -> std::expected<io::request_identity, io::io_error> {
  check_owner();

  const auto reject = [type = kind(op.kind_)](int code) {
    return std::unexpected(system_error(code, type));
  };
  if (!ring_.client_accepting())
    return reject(ECANCELED);
  auto *state = op.socket_.get();
  const bool creates = creates_resource(op.kind_);
  if (!done || !state || (!creates && !owns(state)) ||
      state->phase == socket_phase::closing ||
      state->phase == socket_phase::closed)
    return reject(EBADF);
  if (state->stream_failed ||
      state->waiters.load(std::memory_order_acquire) != nullptr)
    return reject(ECANCELED);

  const auto dir = direction(op.kind_);
  if (creates) {
    if (op.kind_ == action::listen && op.setup_argument_ <= 0)
      return reject(EINVAL);
    if (op.kind_ == action::adopt_stream) {
      if (op.setup_argument_ < 0)
        return reject(EBADF);
      if (std::ranges::any_of(resources_,
                              [&](auto const &slot) {
                                const auto open = slot.lock();
                                return open && open->fd == op.setup_argument_;
                              }) ||
          std::ranges::any_of(records_, [&](auto const &slot) {
            return slot && slot->op.kind_ == action::adopt_stream &&
                   slot->op.setup_argument_ == op.setup_argument_;
          }))
        return reject(EBUSY);
    } else if (op.family_ != address_family::ipv4 &&
               op.family_ != address_family::ipv6) {
      return reject(EAFNOSUPPORT);
    }
  } else if (op.kind_ == action::local_endpoint) {
    if (state->fd < 0 || !state->ip)
      return reject(EBADF);
  } else if (op.kind_ == action::bind) {
    if (state->phase != socket_phase::created || state->pending != 0 ||
        state->family != family(op.peer_))
      return reject(EINVAL);
  } else if (op.kind_ == action::connect) {
    if (state->kind != role::stream || state->phase != socket_phase::created ||
        state->family != family(op.peer_))
      return reject(EINVAL);
  } else if (op.kind_ == action::accept || op.kind_ == action::accept_direct) {
    if (state->kind != role::listener ||
        (op.kind_ == action::accept && !op.accepted_))
      return reject(EINVAL);
    if (op.stream_receive_ != state->stream_receive)
      return reject(EBUSY);
    if (op.kind_ == action::accept_direct && !ring_.direct_accept_enabled())
      return reject(EOPNOTSUPP);
  } else if (op.kind_ == action::send_to || op.kind_ == action::receive_from) {
    if (state->kind != role::datagram ||
        (op.kind_ == action::send_to && state->family != family(op.peer_)))
      return reject(EINVAL);
    if (std::max(op.input_.size(), op.output_.size()) > limits_.datagram_bytes)
      return reject(EMSGSIZE);
  } else {
    if (state->kind != role::stream ||
        (state->phase != socket_phase::established &&
         state->phase != socket_phase::send_half_closed))
      return reject(ENOTCONN);
    if (dir == lane::receive && op.stream_receive_ != state->stream_receive)
      return reject(EBUSY);
    if (op.provided_) {
      const auto size = op.provided_->bundle ? op.provided_->bundle->total()
                                             : op.provided_->bytes.size();
      if (!size || size > limits_.stream_segment_bytes)
        return reject(EINVAL);
    }
    if (op.owned_ && !*op.owned_)
      return reject(EINVAL);
    if (op.kind_ == action::send_bundle) {
      if (!ring_.bundles_enabled())
        return reject(EOPNOTSUPP);
      if (op.prefer_zero_copy_send_ || !op.bundle_size_ ||
          op.bundle_size_ > op.bundle_input_.size())
        return reject(EINVAL);
      const auto buffers = std::span{op.bundle_input_}.first(op.bundle_size_);

      std::size_t total = 0;
      for (auto const &buffer : buffers) {
        if (buffer.bytes().empty())
          return reject(EINVAL);
        if (buffer.bytes().size() > limits_.stream_segment_bytes ||
            buffer.bytes().size() > INT_MAX - total)
          return reject(EMSGSIZE);
        total += buffer.bytes().size();
      }
    }
    if (dir == lane::send &&
        (op.kind_ == action::shutdown_send || op.kind_ == action::send_bundle ||
         !op.input_.empty()) &&
        (state->phase == socket_phase::send_half_closed ||
         state->shutdown_pending))
      return reject(EPIPE);
  }

  const auto queued = std::ranges::count_if(records_, [&](auto const &slot) {
    return slot && slot->op.socket_.get() == state &&
           direction(slot->op.kind_) == dir;
  });
  const auto free =
      std::ranges::find_if(records_, [](auto const &slot) { return !slot; });
  if (queued >= limits_.lane_depth || free == records_.end())
    return reject(EAGAIN);
  if (logical_id_ == io::uring::native_id_bit - 1)
    return reject(EOVERFLOW);
  if (creates && !reserve(op.socket_))
    return reject(ENOBUFS);
  if (op.accepted_ && !reserve(op.accepted_))
    return reject(ENOBUFS);
  if (op.kind_ == action::accept_direct) {
    for (auto const &credit : op.direct_sockets_) {
      if (!reserve(credit))
        return reject(ENOBUFS);
    }
  }

  if (op.kind_ == action::connect)
    state->phase = socket_phase::connecting;
  if (op.kind_ == action::shutdown_send)
    state->shutdown_pending = true;

  ++state->pending;

  io::request_identity id{limits_.context_generation, limits_.owner_index,
                          io::uring::native_id_bit | ++logical_id_, 0};
  free->emplace(std::move(op), id, done, context, requested);

  return id;
}

bool socket_service::cancel(io::request_identity id) noexcept {
  check_owner();

  for (auto &slot : records_) {
    if (slot && slot->id == id && !slot->result &&
        slot->stop == io::stop_reason::none) {
      slot->stop = io::stop_reason::requested;
      return true;
    }
  }

  return false;
}

void socket_service::seal(detail::socket_state &state) noexcept {
  const int fd = std::exchange(state.fd, -1);
  state.phase = socket_phase::closed;
  resources_[state.slot].reset();
  // Linux releases the descriptor even on EINTR. Never retry its number.
  if (fd >= 0 && ::close(fd) < 0) {
    state.close_error = system_error(errno, io::operation_kind::close);
    state.close_error->effects = io::effect_state::unknown;
  }
  const bool automatic_stream_close =
      state.stream_failed && !shutting_down_ &&
      state.waiters.load(std::memory_order_acquire) == nullptr;
  if (state.stream_retired && !automatic_stream_close)
    std::exchange(state.stream_retired, nullptr)(state.stream_context, true);
  // Publish the cached result after actual close and ordinary stream discard.
  // An automatic failure may retain slices unless a close waiter joined it.
  auto *waiter = state.waiters.exchange(&close_waiter::retired_,
                                        std::memory_order_acq_rel);
  if (state.stream_retired) {
    state.preserve_stream_tail = !waiter;
    std::exchange(state.stream_retired, nullptr)(state.stream_context,
                                                 !state.preserve_stream_tail);
  }

  while (waiter) {
    auto *next = waiter->next_;
    waiter->next_ = std::exchange(ready_close_, waiter);
    waiter = next;
  }
}

void socket_service::request_shutdown() noexcept {
  check_owner();

  shutting_down_ = true;

  while (close_one()) {
  }
}

bool socket_service::requires_close(
    detail::socket_state const &state) const noexcept {
  return state.fd >= 0 && state.phase != socket_phase::closing &&
         (shutting_down_ || state.stream_failed ||
          state.waiters.load(std::memory_order_acquire) != nullptr);
}

bool socket_service::close_pending() const noexcept {
  return std::ranges::any_of(resources_, [&](auto const &slot) {
    const auto state = slot.lock();
    return state && requires_close(*state);
  });
}

bool socket_service::close_one() noexcept {
  for (auto &resource : resources_) {
    const auto state = resource.lock();
    if (!state || !requires_close(*state))
      continue;

    state->phase = socket_phase::closing;
    if (!state->pending) {
      seal(*state);
    } else {
      for (auto &slot : records_) {
        if (slot && slot->op.socket_ == state && !slot->result &&
            slot->stop == io::stop_reason::none) {
          observe_stop(*slot);

          if (slot->stop == io::stop_reason::none)
            slot->stop = io::stop_reason::shutdown;
        }
      }
    }

    return true;
  }

  return false;
}

auto socket_service::error(record const &op, int code, io::effect_state effects,
                           std::uint64_t native) const noexcept
    -> io::io_error {
  return error(op, std::error_code{code, std::generic_category()}, effects,
               native);
}

auto socket_service::error(record const &op, std::error_code code,
                           io::effect_state effects,
                           std::uint64_t native) const noexcept
    -> io::io_error {
  auto id = op.id;

  id.native_id = native;

  return {code, kind(op.op.kind_), id, op.progress, effects, op.stop};
}

bool socket_service::at_lane_head(record const &op,
                                  bool for_admission) const noexcept {
  return std::ranges::none_of(records_, [&](auto const &slot) {
    return slot && slot->id.logical_id < op.id.logical_id &&
           slot->op.socket_ == op.op.socket_ &&
           (direction(slot->op.kind_) == direction(op.op.kind_) ||
            slot->op.kind_ == action::bind) &&
           !(for_admission &&
             slot->send_memory.releases_order(slot->result.has_value()));
  });
}

bool socket_service::uses_zero_copy(record const &op) const noexcept {
  return op.step == native_step::transfer && op.op.prefer_zero_copy_send_ &&
         op.op.socket_->zero_copy_eligible && !op.op.input_.empty() &&
         ring_.zero_copy_send_enabled();
}

bool socket_service::can_admit(record const &op) const noexcept {
  return !op.cancel &&
         (op.op.kind_ != action::accept_direct ||
          (!op.committed && !direct_active_)) &&
         (uses_management(op) ? management_->available()
                              : has_native_credit(direction(op.op.kind_))) &&
         (!uses_zero_copy(op) || send_requests_.available()) &&
         (op.op.kind_ != action::send_bundle || !send_batch_) &&
         at_lane_head(op, true);
}

bool socket_service::can_deliver(record const &op) const noexcept {
  return !op.target && !op.cancel && op.send_memory.reusable() &&
         (!op.committed || at_lane_head(op));
}

bool socket_service::has_native_credit(lane direction) const noexcept {
  // Keep a credit available for each idle class. A socket waiting for input
  // must not consume the last send credit.
  const auto idle = std::ranges::count(native_by_lane_, 0U);
  const bool own_idle =
      native_by_lane_[static_cast<std::size_t>(direction)] == 0;
  const auto reserved = static_cast<unsigned>(idle) - (own_idle ? 1U : 0U);

  return native_active_ < limits_.native_requests - reserved;
}

std::uint64_t socket_service::next_native() noexcept {
  if (native_id_ == io::uring::client_id_bit - 1)
    control_failure("socket native identity exhausted");

  return io::uring::client_id_bit | ++native_id_;
}

void socket_service::stop_without_target(record &op) noexcept {
  if (!op.committed && op.stop != io::stop_reason::deadline) {
    op.result = stopped{};
    return;
  }

  const auto effects = op.op.kind_ == action::connect && op.committed
                           ? io::effect_state::unknown
                       : op.progress ? io::effect_state::confirmed_prefix
                                     : io::effect_state::none;
  op.result =
      error(op, op.stop == io::stop_reason::deadline ? ETIMEDOUT : ECANCELED,
            effects, op.last_target);
}

bool socket_service::stop_one() noexcept {
  for (auto &slot : records_) {
    if (!slot || slot->result)
      continue;

    auto &op = *slot;

    observe_stop(op);

    if (op.stop == io::stop_reason::none &&
        !(op.direct && op.direct->slots.has_connection()))
      continue;

    if (op.managing)
      continue;

    if (!op.target) {
      if (op.direct)
        continue; // An already-final target still owns its cleanup tail.
      stop_without_target(op);

      return true;
    }

    if (op.cancel_sent || !ring_.client_published(op.target_ticket))
      continue;

    io_uring_sqe sqe{};
    io_uring_prep_cancel64(&sqe, op.target, 0);

    io_uring_sqe_set_data64(&sqe, next_native());
    if (ring_.commit_client(sqe, true)) {
      if (op.direct && !op.direct->slots.cancel_started())
        control_failure("invalid direct accept cancellation");

      op.cancel = sqe.user_data;
      op.cancel_sent = true;

      return true;
    }

    return false;
  }

  return false;
}

void socket_service::observe_stop(record &op) noexcept {
  if (op.stop == io::stop_reason::none && op.requested &&
      op.requested->load(std::memory_order_acquire))
    op.stop = io::stop_reason::requested;
}

auto socket_service::invoke_management(record &op) noexcept -> int {
  const auto &request = op.op;

  const auto type = request.kind_;
  if (op.step == native_step::connect_status) {
    int status{};

    socklen_t size = sizeof(status);
    if (::getsockopt(op.management_fd, SOL_SOCKET, SO_ERROR, &status, &size) <
        0)
      return -errno;
    return -status;
  }
  if (type == action::bind) {
    auto address = encode_endpoint(request.peer_);
    return ::bind(op.management_fd, sockaddr_pointer(address), address.size) < 0
               ? -errno
               : 0;
  }
  if (type == action::local_endpoint) {
    op.address.size = sizeof(op.address.storage);
    return ::getsockname(op.management_fd, sockaddr_pointer(op.address),
                         &op.address.size) < 0
               ? -errno
               : 0;
  }
  if (type == action::adopt_stream)
    return inspect_stream(request.setup_argument_, op.address);
  if (!creates_resource(type))
    control_failure("invalid socket management operation");

  const auto domain =
      request.family_ == address_family::ipv4 ? AF_INET : AF_INET6;
  const auto style = type == action::make_udp ? SOCK_DGRAM : SOCK_STREAM;
  constexpr auto flags = static_cast<unsigned>(SOCK_NONBLOCK | SOCK_CLOEXEC);
  const auto fd = ::socket(
      domain, static_cast<int>(static_cast<unsigned>(style) | flags), 0);
  if (fd < 0)
    return -errno;
  if (type == action::listen) {
    auto address = encode_endpoint(request.peer_);
    if (::bind(fd, sockaddr_pointer(address), address.size) < 0 ||
        ::listen(fd, request.setup_argument_) < 0) {
      const auto failure = errno;
      static_cast<void>(::close(fd));

      return -failure;
    }
  }
  return fd;
}

bool socket_service::collect_management() noexcept {
  auto *op = management_->take();
  if (!op)
    return false;

  const auto result = op->management_result;
  const auto type = op->op.kind_;
  op->managing = false;
  if (op->step == native_step::connect_status) {
    op->step = native_step::transfer;
    finish_native(*op, op->last_target, result);
  } else if (result < 0) {
    op->result = error(*op, -result, io::effect_state::none);
  } else if (type == action::local_endpoint) {
    if (const auto local = decode(op->address))
      op->result = *local;
    else
      op->result = error(*op, EAFNOSUPPORT, io::effect_state::none);
  } else if (type == action::bind) {
    op->result = std::monostate{};
  } else {
    auto &socket = *op->op.socket_;

    socket.fd = result;
    socket.family = op->op.family_;

    socket.kind = type == action::make_udp ? role::datagram : role::stream;

    socket.zero_copy_eligible = type == action::make_tcp;
    if (type == action::listen) {
      socket.kind = role::listener;
      socket.phase = socket_phase::established;
    } else if (type == action::adopt_stream) {
      socket.phase = socket_phase::established;

      const auto peer = decode(op->address);

      socket.ip = peer.has_value();
      if (peer)
        socket.family = family(*peer);
    }

    op->result = socket_handle{op->op.socket_};
  }
  return true;
}

bool socket_service::admit_one() noexcept {
  for (auto &slot : records_) {
    if (slot && slot->direct && !slot->result && !slot->direct->maintenance &&
        !slot->target && !slot->cancel)
      return advance_direct(*slot, *slot->direct);
  }

  record *next = nullptr;
  for (auto &slot : records_) {
    if (slot && !slot->result && !slot->target && !slot->managing &&
        slot->stop == io::stop_reason::none && can_admit(*slot) &&
        (!next || slot->id.logical_id < next->id.logical_id))
      next = &*slot;
  }

  if (!next)
    return false;

  auto &op = *next;

  observe_stop(op);

  if (op.stop == io::stop_reason::none &&
      (shutting_down_ || op.op.socket_->stream_failed ||
       op.op.socket_->waiters.load(std::memory_order_acquire) != nullptr))
    op.stop = io::stop_reason::shutdown;

  if (op.stop != io::stop_reason::none) {
    stop_without_target(op);
    return true;
  }

  if (op.op.deadline_ && clock::now() >= *op.op.deadline_) {
    op.stop = io::stop_reason::deadline;

    stop_without_target(op);

    return true;
  }

  const auto &request = op.op;

  const auto type = request.kind_;
  if (type == action::send_bundle)
    return admit_send_bundle(op);

  const auto fd = request.socket_->fd;
  if (uses_management(op)) {
    op.management_fd = fd;
    op.managing = true;
    op.committed = true;

    management_->post(op);

    return true;
  }

  io_uring_sqe sqe{};

  const bool zero_copy = uses_zero_copy(op);
  if (op.step != native_step::transfer) {
    const auto events = direction(type) == lane::receive ? POLLIN : POLLOUT;
    io_uring_prep_poll_add(&sqe, fd, events);
  } else {
    const auto receive =
        type == action::receive_some || type == action::receive_exactly;

    const auto send = type == action::send_some || type == action::send_all;
    if ((receive && request.output_.empty() && !request.provided_) ||
        (send && request.input_.empty())) {
      op.result = io::transfer_result{};
      return true;
    }
    switch (type) {
    case action::make_tcp:
    case action::make_udp:
    case action::listen:
    case action::bind:
    case action::local_endpoint:
    case action::adopt_stream:
      control_failure("socket management submitted as a native transfer");
    case action::connect:
      op.address = encode_endpoint(request.peer_);
      io_uring_prep_connect(&sqe, fd, sockaddr_pointer(op.address),
                            op.address.size);

      break;
    case action::accept:
      op.address = {};
      op.address.size = sizeof(op.address.storage);
      io_uring_prep_accept(&sqe, fd, sockaddr_pointer(op.address),
                           &op.address.size, SOCK_NONBLOCK | SOCK_CLOEXEC);
      break;
    case action::accept_direct:
      io::uring::direct_accept::prepare(sqe, fd);

      break;
    case action::receive_some:
    case action::receive_exactly:
      if (auto *provided = request.provided_) {
        op.offered = provided->bundle
                         ? provided->bundle->total()
                         : static_cast<unsigned>(provided->bytes.size());
        if (provided->on_event) {
          io::uring::receive::prepare_multishot(sqe, fd, {provided->group});
          if (!io::uring::receive::valid_multishot(sqe))
            control_failure("invalid multishot receive SQE");
        } else {
          provided->completion = {};
          io_uring_prep_recv(&sqe, fd, nullptr,
                             provided->bundle ? 0 : op.offered, 0);
#ifdef IORING_RECVSEND_BUNDLE
          if (provided->bundle)
            sqe.ioprio |= IORING_RECVSEND_BUNDLE;
#endif
          sqe.flags |= IOSQE_BUFFER_SELECT;
          sqe.buf_group = provided->group;
        }
        break;
      }
      op.offered = static_cast<unsigned>(std::min<std::size_t>(
          request.output_.size() - op.progress, limits_.stream_segment_bytes));
      io_uring_prep_recv(&sqe, fd, request.output_.data() + op.progress,
                         op.offered, MSG_DONTWAIT);
      break;
    case action::send_some:
    case action::send_all:
      op.offered = static_cast<unsigned>(std::min<std::size_t>(
          request.input_.size() - op.progress, limits_.stream_segment_bytes));
      if (zero_copy)
        io_uring_prep_send_zc(&sqe, fd, request.input_.data() + op.progress,
                              op.offered, MSG_DONTWAIT | MSG_NOSIGNAL, 0);
      else
        io_uring_prep_send(&sqe, fd, request.input_.data() + op.progress,
                           op.offered, MSG_DONTWAIT | MSG_NOSIGNAL);
      break;
    case action::send_bundle:
      control_failure("bundle submitted as an ordinary transfer");
    case action::receive_from:
      op.address = {};
      op.address.size = sizeof(op.address.storage);
      op.vector = {request.output_.data(), request.output_.size()};
      op.message = {};
      op.message.msg_name = sockaddr_pointer(op.address);
      op.message.msg_namelen = op.address.size;
      op.message.msg_iov = &op.vector;
      op.message.msg_iovlen = 1;
      io_uring_prep_recvmsg(&sqe, fd, &op.message, MSG_DONTWAIT | MSG_TRUNC);
      break;
    case action::send_to:
      op.address = encode_endpoint(request.peer_);
      // POSIX iovec uses void* for both directions; sendmsg only reads it.
      op.vector = {const_cast<std::byte *>(request.input_.data()),
                   request.input_.size()};
      op.message = {};
      op.message.msg_name = sockaddr_pointer(op.address);
      op.message.msg_namelen = op.address.size;
      op.message.msg_iov = &op.vector;
      op.message.msg_iovlen = 1;
      io_uring_prep_sendmsg(&sqe, fd, &op.message, MSG_DONTWAIT | MSG_NOSIGNAL);
      break;
    case action::shutdown_send:
      io_uring_prep_shutdown(&sqe, fd, SHUT_WR);
      break;
    }
  }
  io_uring_sqe_set_data64(&sqe, next_native());
  if (const auto ticket = ring_.commit_client(sqe, false)) {
    // Admission found a free slot; the same owner records it before submit.
    if (zero_copy)
      send_requests_.track(sqe.user_data, op.send_memory);

    if (type == action::accept_direct) {
      op.direct.emplace();

      direct_active_ = true;
    }

    op.target = sqe.user_data;
    op.target_zero_copy = zero_copy;
    op.target_ticket = *ticket;
    op.cancel_sent = false;
    op.committed = true;
    ++native_active_;
    ++native_by_lane_[static_cast<std::size_t>(direction(type))];

    return true;
  }

  return false;
}

bool socket_service::advance_direct(record &op, direct_batch &batch) noexcept {
  if (const auto slot = batch.slots.next_slot()) {
    io_uring_sqe sqe{};
    if (batch.closing_slot)
      io_uring_prep_close_direct(&sqe, *slot);
    else
      io_uring_prep_fixed_fd_install(&sqe, static_cast<int>(*slot), 0);

    io_uring_sqe_set_data64(&sqe, next_native());
    if (!ring_.commit_client(sqe, true))
      return false;

    batch.maintenance = sqe.user_data;

    return true;
  }

  if (!batch.slots.reusable())
    control_failure("direct accept cleanup advanced before retirement");

  auto &result = batch.result;
  const int native_error = batch.slots.error();
  if (native_error && (native_error != ECANCELED || !result.size) &&
      !result.tail_error) {
    const int code =
        native_error == ECANCELED && op.stop == io::stop_reason::deadline
            ? ETIMEDOUT
            : native_error;
    result.tail_error =
        error(op, code, io::effect_state::unknown, op.last_target);
  }
  if (result.size)
    op.result = std::move(result);
  else if (result.tail_error)
    op.result = *result.tail_error;
  else
    control_failure("direct accept retired without a result");

  return true;
}

void socket_service::complete_direct(record &op, direct_batch &batch,
                                     io::uring::client_event event) noexcept {
  const auto slot = batch.slots.next_slot();
  if (!slot || event.flags)
    control_failure("unexpected direct accept maintenance event", event.result);

  batch.maintenance = 0;

  if (batch.closing_slot) {
    if (event.result != 0 || !batch.slots.closed(*slot))
      control_failure("direct accept slot close failed", event.result);

    batch.closing_slot = false;

    return;
  }

  batch.closing_slot = true;

  if (event.result < 0) {
    if (!batch.result.tail_error)
      batch.result.tail_error =
          error(op, -event.result, io::effect_state::unknown, event.identity);

    return;
  }

  auto &accepted = op.op.direct_sockets_[*slot];

  accepted->fd = event.result;
  accepted->family = op.op.socket_->family;
  accepted->kind = role::stream;
  accepted->zero_copy_eligible = true;
  accepted->phase = socket_phase::established;
  batch.result.sockets[batch.result.size++] =
      socket_handle{std::move(accepted)};
}

bool socket_service::admit_send_bundle(record &op) noexcept {
#ifdef IORING_RECVSEND_BUNDLE
  namespace ring = io::uring;

  constexpr auto group = ring::ring_owner::send_bundle_group;

  const auto entries = ring_.send_bundle_capacity();

  const auto opened = ring_.open_buffer_group(group, 0, entries);
  if (!opened) {
    op.result = error(op, opened.error(), io::effect_state::none);
    return true;
  }

  io_uring_sqe sqe{};
  io_uring_prep_send(&sqe, op.op.socket_->fd, nullptr, 0,
                     MSG_DONTWAIT | MSG_NOSIGNAL);
  sqe.ioprio |= IORING_RECVSEND_BUNDLE;
  sqe.flags |= IOSQE_BUFFER_SELECT;
  sqe.buf_group = group;

  io_uring_sqe_set_data64(&sqe, next_native());

  const auto ticket = ring_.commit_client(sqe, false);
  if (!ticket) {
    ring_.close_buffer_group(group);
    return false;
  }

  std::array<ring::bundle_buffer, ring::send_bundle_segments> order{};

  unsigned count = 0;

  for (auto const &lease :
       std::span{op.op.bundle_input_}.first(op.op.bundle_size_)) {
    auto bytes = lease.bytes();
    const auto size = static_cast<unsigned>(bytes.size());

    const auto extent = entries == ring::send_bundle_segments
                            ? ring::send_segment_extent(size)
                            : size;
    while (!bytes.empty()) {
      if (count == entries)
        control_failure("send segment budget exceeded");

      const auto length = std::min(extent, static_cast<unsigned>(bytes.size()));

      const auto id = static_cast<std::uint16_t>(53 + count);
      order[count] = {id, length};
      // Segment views share the immutable original lease; the target and
      // cancel retain every lease until the group has been unregistered.
      io_uring_buf_ring_add(*opened, const_cast<std::byte *>(bytes.data()),
                            length, id, static_cast<int>(entries - 1),
                            static_cast<int>(count));
      bytes = bytes.subspan(length);
      ++count;
    }
  }

  send_batch_.emplace(std::span{order}.first(count), 0);
  io_uring_buf_ring_advance(*opened, static_cast<int>(count));

  op.target = sqe.user_data;
  op.target_ticket = *ticket;
  op.committed = true;
  ++native_active_;
  ++native_by_lane_[static_cast<std::size_t>(lane::send)];

  return true;
#else
  static_cast<void>(op);
  control_failure("bundle option enabled without native interfaces");
#endif
}

void socket_service::finish_send_bundle(
    record &op, io::uring::client_event event) noexcept {
  if (!send_batch_)
    control_failure("missing active send bundle");

  auto &batch = *send_batch_;

  const auto decoded = batch.observe(event);
  if (!decoded)
    control_failure("invalid send bundle completion", event.result);

  op.progress = batch.confirmed();

  if (!decoded->final)
    return;
  // A positive short terminal reports the prefix once; the remaining
  // logical sends (including the partial entry) are never re-submitted here.
  if (event.result >= 0 && op.progress) {
    bundle_send_result result{.bytes = op.progress};
    result.unsent_count = io::uring::retain_send_suffix(
        std::span{op.op.bundle_input_}.first(op.op.bundle_size_),
        batch.confirmed(), result.unsent);
    op.result = std::move(result);
  } else {
    op.result = error(op, event.result < 0 ? -event.result : EIO,
                      io::effect_state::unknown, event.identity);
  }
}

void socket_service::finish_native(record &op, std::uint64_t native,
                                   int result) noexcept {
  const auto type = op.op.kind_;
  const auto prefix =
      op.progress ? io::effect_state::confirmed_prefix : io::effect_state::none;
  if (op.step != native_step::transfer && result > 0) {
    if (static_cast<unsigned>(result) & POLLNVAL)
      control_failure("socket poll encountered an invalid owned descriptor");
    // A nonblocking connect's SO_ERROR lookup runs on the management lane.
    op.step = op.step == native_step::connect_ready
                  ? native_step::connect_status
                  : native_step::transfer;

    return;
  } else if (op.step != native_step::transfer && result == 0) {
    control_failure("socket poll delivered no readiness events");
  }

  if (result < 0) {
    if (op.step == native_step::transfer &&
        (result == -EAGAIN || result == -EWOULDBLOCK) &&
        (!op.op.provided_ || (!op.op.provided_->bundle &&
                              !op.op.provided_->publication.selected)) &&
        type != action::connect && type != action::shutdown_send) {
      op.step = native_step::readiness;
    } else if (type == action::connect &&
               (result == -EINPROGRESS || result == -EALREADY)) {
      op.step = native_step::connect_ready;
    } else {
      const auto effects =
          type == action::connect || type == action::shutdown_send
              ? io::effect_state::unknown
              : prefix;
      op.result = error(op, -result, effects, native);
    }
    return;
  }

  switch (type) {
  case action::make_tcp:
  case action::make_udp:
  case action::listen:
  case action::bind:
  case action::local_endpoint:
  case action::adopt_stream:
  case action::send_bundle:
    control_failure("unexpected native result for socket management");
  case action::connect:
  case action::shutdown_send:
    if (result != 0)
      control_failure("unexpected socket control result", result);

    op.result = std::monostate{};

    return;
  case action::accept: {
    auto &accepted = op.op.accepted_;

    accepted->fd = result;

    const auto peer = decode(op.address);
    if (!peer) {
      seal(*accepted);
      op.result = error(op, EAFNOSUPPORT, io::effect_state::unknown, native);
      return;
    }
    accepted->family = family(*peer);
    accepted->kind = role::stream;
    accepted->zero_copy_eligible = true;
    accepted->phase = socket_phase::established;
    op.result = accepted_socket{socket_handle{std::move(accepted)}, *peer};

    return;
  }
  case action::accept_direct:
    control_failure("direct accept used the one-shot decoder");
  case action::receive_from: {
    op.address.size = op.message.msg_namelen;

    const auto original = static_cast<std::size_t>(result);
    const auto copied = std::min(original, op.op.output_.size());
    const bool truncated =
        (static_cast<unsigned>(op.message.msg_flags) & MSG_TRUNC) != 0;
    if (truncated != (original > copied))
      control_failure("inconsistent UDP truncation result", result);

    const auto peer = decode(op.address);
    if (!peer) {
      op.progress = copied;
      op.result = error(op, EAFNOSUPPORT, io::effect_state::unknown, native);
      return;
    }
    op.result = datagram_result{copied, original, *peer, truncated};

    return;
  }
  case action::send_to:
    if (static_cast<std::size_t>(result) != op.op.input_.size())
      control_failure("partial datagram send", result);

    op.result = io::transfer_result{static_cast<std::uint64_t>(result)};

    return;
  case action::receive_some:
  case action::receive_exactly:
  case action::send_some:
  case action::send_all:
    break;
  }

  if (static_cast<unsigned>(result) > op.offered)
    control_failure("oversized stream result", result);

  const auto receiving = direction(type) == lane::receive;
  if (result == 0) {
    if (type == action::receive_some)
      op.result = io::transfer_result{0, io::end_condition::end_of_stream};
    else
      op.result =
          receiving
              ? error(op, io::make_error_code(io::file_errc::unexpected_eof),
                      prefix, native)
              : error(op, EIO, prefix, native);
    return;
  }
  op.progress += static_cast<unsigned>(result);

  if (type == action::send_some || type == action::receive_some ||
      op.progress == (receiving ? op.op.output_.size() : op.op.input_.size()))
    op.result = io::transfer_result{op.progress};
}

void socket_service::complete(io::uring::client_event event) noexcept {
  const auto [id, flags, result] = event;
  if (flags & IORING_CQE_F_NOTIF) {
    if (send_requests_.observe(event) != io::uring::send_event::notification)
      control_failure("unknown socket notification identity");

    return;
  }
  for (auto &slot : records_) {
    if (!slot)
      continue;

    auto &op = *slot;

    if (op.direct && op.direct->maintenance == id) {
      complete_direct(op, *op.direct, event);
      return;
    }

    const auto release_credit = [&] {
      --native_active_;
      --native_by_lane_[static_cast<std::size_t>(direction(op.op.kind_))];
    };
    if (op.target == id) {
      // SOCK_NONEMPTY is an informational hint for receive and accept.
      // It does not retain the request or authorize another operation.
      const auto type = op.op.kind_;
      const auto hints =
          op.step == native_step::transfer &&
                  (type == action::receive_some ||
                   type == action::receive_exactly ||
                   type == action::receive_from || type == action::accept)
              ? IORING_CQE_F_SOCK_NONEMPTY
              : 0U;
      if (op.direct) {
        if (!op.direct->slots.target({result, flags}))
          control_failure("unexpected direct accept target event", result);
        if (flags & IORING_CQE_F_MORE)
          return;
      } else if (type == action::send_bundle) {
        finish_send_bundle(op, event);

        if (!op.result)
          return;
      } else if (op.target_zero_copy) {
        if (send_requests_.observe(event) != io::uring::send_event::transfer)
          control_failure("untracked zero-copy send result");
      } else if (op.step == native_step::transfer && op.op.provided_) {
        auto &buffer = *op.op.provided_;

        const auto observed = buffer.observe(event);

        if (buffer.on_event) {
          auto identity = op.id;

          identity.native_id = id;

          if (buffer.on_event(op.context, observed, result, identity))
            op.op.socket_->stream_failed = true;

          if (observed.request_more)
            return;

          op.result = std::monostate{};
        }
      } else if (flags & ~hints) {
        control_failure("unexpected socket target flags",
                        static_cast<int>(flags));
      }
      op.target = 0;

      if (!op.cancel)
        release_credit();

      op.last_target = id;
      if (!op.result && !op.direct)
        finish_native(op, id, result);

      return;
    }
    if (op.cancel == id) {
      if (flags != 0)
        control_failure("unexpected socket cancel flags",
                        static_cast<int>(flags));
      if (result != 0 && result != -EALREADY && result != -ENOENT)
        control_failure("socket cancel result", result);
      if (op.direct && !op.direct->slots.cancel_done({result, flags}))
        control_failure("unexpected direct accept cancellation result", result);

      op.cancel = 0;

      if (!op.target)
        release_credit();

      return;
    }
  }
  control_failure("unknown socket completion identity");
}

bool socket_service::deliver_one() noexcept {
  if (ready_close_) {
    auto *waiter = ready_close_;
    ready_close_ = waiter->next_;
    waiter->deliver();

    return true;
  }

  for (auto &slot : records_) {
    if (!slot || !slot->result || !can_deliver(*slot))
      continue;

    auto &op = *slot;

    auto result = std::move(*op.result);
    auto state = op.op.socket_;
    auto *done = op.done;
    auto *context = op.context;

    if (op.op.kind_ == action::connect &&
        state->phase != socket_phase::closing) {
      if (std::holds_alternative<std::monostate>(result))
        state->phase = socket_phase::established;
      else if (op.committed)
        seal(*state);
      else
        state->phase = socket_phase::created;
    }
    if (op.op.kind_ == action::shutdown_send) {
      state->shutdown_pending = false;
      if (state->phase != socket_phase::closing &&
          (std::holds_alternative<std::monostate>(result) || op.committed))
        state->phase = socket_phase::send_half_closed;
    }

    const bool drain_before_close =
        op.op.provided_ && op.op.provided_->on_event;

    if (op.direct)
      direct_active_ = false;

    if (op.op.kind_ == action::send_bundle && op.committed) {
      // The final target and any cancellation have retired. Unregistration
      // ends ownership of even the buffers that produced no selected CQE.
      constexpr auto group = io::uring::ring_owner::send_bundle_group;

      const auto removed = ring_.buffer_group_head(group);
      if (!send_batch_ || removed < send_batch_->consumed() ||
          removed > send_batch_->published())
        control_failure("send bundle CQE disagrees with group head");

      ring_.close_buffer_group(group);
      send_batch_.reset();
    }

    slot.reset();

    const bool closing =
        --state->pending == 0 && state->phase == socket_phase::closing;
    if (closing && !drain_before_close)
      seal(*state);

    done(context, std::move(result));

    if (closing && drain_before_close)
      seal(*state);

    return true;
  }

  return false;
}

bool socket_service::service_one(io::uring::phase current) noexcept {
  switch (current) {
  case io::uring::phase::control:
    return close_one() || stop_one();
  case io::uring::phase::deadlines: {
    const auto now = clock::now();
    for (auto &slot : records_) {
      if (!slot || slot->result || slot->stop != io::stop_reason::none ||
          !slot->op.deadline_ || *slot->op.deadline_ > now)
        continue;

      slot->stop = io::stop_reason::deadline;

      if (!slot->target && !slot->managing && !slot->direct)
        stop_without_target(*slot);

      return true;
    }

    return false;
  }
  case io::uring::phase::admission:
    return admit_one();
  case io::uring::phase::returns:
    return collect_management();
  case io::uring::phase::delivery:
    return deliver_one();
  default:
    return false;
  }
}

bool socket_service::pending() noexcept {
  if (ready_close_ || management_->ready() || close_pending())
    return true;

  return std::ranges::any_of(records_, [&](auto const &slot) {
    if (!slot || slot->managing)
      return false;
    if (slot->result)
      return can_deliver(*slot);
    if (slot->direct) {
      if (!slot->target)
        return !slot->cancel && !slot->direct->maintenance;

      return !slot->cancel_sent && (slot->stop != io::stop_reason::none ||
                                    slot->direct->slots.has_connection());
    }
    if (!slot->target)
      return slot->stop != io::stop_reason::none || can_admit(*slot);

    return slot->stop != io::stop_reason::none && !slot->cancel_sent;
  });
}

auto socket_service::deadline() noexcept -> std::optional<clock::time_point> {
  std::optional<clock::time_point> next;
  for (auto const &slot : records_) {
    if (slot && !slot->result && slot->stop == io::stop_reason::none &&
        slot->op.deadline_ && (!next || *slot->op.deadline_ < *next))
      next = slot->op.deadline_;
  }

  return next;
}

bool socket_service::quiescent() const noexcept {
  return !ready_close_ && !close_pending() && native_active_ == 0 &&
         std::ranges::none_of(
             records_, [](auto const &slot) { return slot.has_value(); });
}

std::uint64_t socket_service::completion_burst() const noexcept {
  // One target and one cancellation per record. Wake is counted by the ring.
  return 2ULL * limits_.native_requests + (ring_.direct_accept_configured()
                                               ? io::uring::direct_accept::slots
                                               : 0U);
}

unsigned socket_service::send_notification_capacity() const noexcept {
  return limits_.send_notifications;
}

} // namespace sched_flow::net::linux_native

#include "sockets.hpp"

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

enum class native_step : std::uint8_t { transfer, readiness, connect_ready };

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
  bool ip = true;
  completion closed{};
  void *close_context{};
  std::optional<io::io_error> close_error;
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
  bool cancel_sent{};
  bool committed{};
};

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

auto receive_exactly(socket_handle const &socket, io::mutable_buffer bytes,
                     deadline limit) noexcept -> operation {
  operation op{operation::action::receive_exactly, socket, limit};
  op.output_ = bytes;
  return op;
}

auto send_some(socket_handle const &socket, io::const_buffer bytes,
               deadline limit) noexcept -> operation {
  operation op{operation::action::send_some, socket, limit};
  op.input_ = bytes;
  return op;
}

auto send_owned(socket_handle const &socket, memory::const_buffer_lease lease,
                deadline limit) noexcept -> operation {
  operation op{operation::action::send_some, socket, limit};
  op.input_ = lease.bytes();
  op.owned_.emplace(std::move(lease));
  return op;
}

auto send_all(socket_handle const &socket, io::const_buffer bytes,
              deadline limit) noexcept -> operation {
  operation op{operation::action::send_all, socket, limit};
  op.input_ = bytes;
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
    : ring_(ring), limits_(limits), owner_(std::this_thread::get_id()) {
  if (!limits_.operations || !limits_.lane_depth ||
      limits_.lane_depth > limits_.operations || !limits_.resources ||
      limits_.native_requests < native_by_lane_.size() ||
      limits_.native_requests > limits_.operations ||
      !limits_.stream_segment_bytes || limits_.stream_segment_bytes > INT_MAX ||
      !limits_.datagram_bytes || limits_.datagram_bytes > INT_MAX ||
      !limits_.context_generation)
    throw std::invalid_argument("invalid socket service limits");
  records_.resize(limits_.operations);
  resources_.resize(limits_.resources);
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
  state->slot = static_cast<std::size_t>(free - resources_.begin());
  *free = state;
  return true;
}

auto socket_service::make(address_family domain, role kind)
    -> std::expected<socket_handle, io::io_error> {
  check_owner();
  if (!ring_.client_setup_allowed())
    return std::unexpected(system_error(EBUSY, io::operation_kind::open));
  if (domain != address_family::ipv4 && domain != address_family::ipv6)
    return std::unexpected(
        system_error(EAFNOSUPPORT, io::operation_kind::open));
  auto state = std::make_shared<detail::socket_state>();
  if (!reserve(state))
    return std::unexpected(system_error(ENOBUFS, io::operation_kind::open));
  const auto type = kind == role::datagram ? SOCK_DGRAM : SOCK_STREAM;
  constexpr auto flags = static_cast<unsigned>(SOCK_NONBLOCK | SOCK_CLOEXEC);
  state->fd =
      ::socket(domain == address_family::ipv4 ? AF_INET : AF_INET6,
               static_cast<int>(static_cast<unsigned>(type) | flags), 0);
  if (state->fd < 0)
    return std::unexpected(system_error(errno, io::operation_kind::open));
  state->kind = kind;
  state->family = domain;
  return socket_handle{std::move(state)};
}

auto socket_service::make_tcp_socket(address_family domain)
    -> std::expected<socket_handle, io::io_error> {
  return make(domain, role::stream);
}

auto socket_service::make_udp_socket(address_family domain)
    -> std::expected<socket_handle, io::io_error> {
  return make(domain, role::datagram);
}

auto socket_service::listen(endpoint peer, int backlog)
    -> std::expected<socket_handle, io::io_error> {
  check_owner();
  if (backlog <= 0)
    return std::unexpected(
        system_error(EINVAL, io::operation_kind::provider_management));
  auto socket = make(family(peer), role::listener);
  if (!socket)
    return std::unexpected(socket.error());
  if (const auto bound = bind(*socket, peer); !bound)
    return std::unexpected(bound.error());
  auto &state = *socket->state_;
  if (::listen(state.fd, backlog) < 0)
    return std::unexpected(
        system_error(errno, io::operation_kind::provider_management));
  state.phase = socket_phase::established;
  return socket;
}

auto socket_service::bind(socket_handle const &socket, endpoint local) noexcept
    -> std::expected<void, io::io_error> {
  check_owner();
  auto const *state = socket.state_.get();
  constexpr auto operation = io::operation_kind::provider_management;
  if (!ring_.client_setup_allowed())
    return std::unexpected(system_error(EBUSY, operation));
  if (!owns(state) || state->phase != socket_phase::created ||
      state->pending != 0 || state->family != family(local))
    return std::unexpected(system_error(EINVAL, operation));
  auto address = encode_endpoint(local);
  if (::bind(state->fd, sockaddr_pointer(address), address.size) < 0)
    return std::unexpected(system_error(errno, operation));
  return {};
}

auto socket_service::local_endpoint(socket_handle const &socket) noexcept
    -> std::expected<endpoint, io::io_error> {
  check_owner();
  auto const *state = socket.state_.get();
  constexpr auto operation = io::operation_kind::provider_management;
  if (!ring_.client_setup_allowed())
    return std::unexpected(system_error(EBUSY, operation));
  if (!owns(state) || state->fd < 0 || !state->ip)
    return std::unexpected(system_error(EBADF, operation));
  native_endpoint address{};
  address.size = sizeof(address.storage);
  if (::getsockname(state->fd, sockaddr_pointer(address), &address.size) < 0)
    return std::unexpected(system_error(errno, operation));
  if (const auto local = decode(address))
    return *local;
  return std::unexpected(system_error(EAFNOSUPPORT, operation));
}

auto socket_service::adopt_stream(int descriptor)
    -> std::expected<socket_handle, io::io_error> {
  check_owner();
  constexpr auto operation = io::operation_kind::provider_management;
  if (!ring_.client_setup_allowed())
    return std::unexpected(system_error(EBUSY, operation));
  if (std::ranges::any_of(resources_, [&](auto const &slot) {
        const auto state = slot.lock();
        return state && state->fd == descriptor;
      }))
    return std::unexpected(system_error(EBUSY, operation));
  int type{};
  socklen_t type_size = sizeof(type);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_TYPE, &type, &type_size) < 0)
    return std::unexpected(system_error(errno, operation));
  const auto status = ::fcntl(descriptor, F_GETFL);
  if (status < 0)
    return std::unexpected(system_error(errno, operation));
  const auto flags = ::fcntl(descriptor, F_GETFD);
  if (flags < 0)
    return std::unexpected(system_error(errno, operation));
  linger linger_option{};
  socklen_t linger_size = sizeof(linger_option);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_LINGER, &linger_option,
                   &linger_size) < 0)
    return std::unexpected(system_error(errno, operation));
  if (type != SOCK_STREAM || !(static_cast<unsigned>(status) & O_NONBLOCK) ||
      !(static_cast<unsigned>(flags) & FD_CLOEXEC) || linger_option.l_onoff)
    return std::unexpected(system_error(EINVAL, operation));
  native_endpoint peer{};
  peer.size = sizeof(peer.storage);
  if (::getpeername(descriptor, sockaddr_pointer(peer), &peer.size) < 0)
    return std::unexpected(system_error(errno, operation));
  auto state = std::make_shared<detail::socket_state>();
  if (!reserve(state))
    return std::unexpected(system_error(ENOBUFS, operation));
  const auto address = decode(peer);
  state->kind = role::stream;
  state->ip = address.has_value();
  if (address)
    state->family = family(*address);
  state->phase = socket_phase::established;
  state->fd = descriptor;
  return socket_handle{std::move(state)};
}

auto socket_service::claim_receive_lane(socket_handle const &socket) noexcept
    -> std::expected<receive_lane, io::io_error> {
  check_owner();
  constexpr auto operation = io::operation_kind::receive;
  auto state = socket.state_;
  if (!owns(state.get()) || state->kind != role::stream ||
      (state->phase != socket_phase::established &&
       state->phase != socket_phase::send_half_closed))
    return std::unexpected(system_error(ENOTCONN, operation));
  if (state->stream_receive ||
      std::ranges::any_of(records_, [&](auto const &slot) {
        return slot && slot->op.socket_ == state &&
               direction(slot->op.kind_) == lane::receive;
      }))
    return std::unexpected(system_error(EBUSY, operation));
  state->stream_receive = true;
  return receive_lane{std::move(state)};
}

auto socket_service::direction(action op) noexcept -> lane {
  switch (op) {
  case action::connect:
    return lane::setup;
  case action::accept:
  case action::receive_some:
  case action::receive_exactly:
  case action::receive_from:
    return lane::receive;
  case action::send_some:
  case action::send_all:
  case action::send_to:
  case action::shutdown_send:
    return lane::send;
  }
  control_failure("invalid socket action");
}

auto socket_service::kind(action op) noexcept -> io::operation_kind {
  switch (op) {
  case action::connect:
    return io::operation_kind::connect;
  case action::accept:
    return io::operation_kind::accept;
  case action::receive_some:
  case action::receive_exactly:
    return io::operation_kind::receive;
  case action::send_some:
  case action::send_all:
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
  if (!done || !owns(state) || state->phase == socket_phase::closing ||
      state->phase == socket_phase::closed)
    return reject(EBADF);

  const auto dir = direction(op.kind_);
  if (op.kind_ == action::connect) {
    if (state->kind != role::stream || state->phase != socket_phase::created ||
        state->family != family(op.peer_))
      return reject(EINVAL);
  } else if (op.kind_ == action::accept) {
    if (state->kind != role::listener || !op.accepted_)
      return reject(EINVAL);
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
    if (op.owned_ && !*op.owned_)
      return reject(EINVAL);
    if (dir == lane::send &&
        (op.kind_ == action::shutdown_send || !op.input_.empty()) &&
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
  if (op.accepted_ && !reserve(op.accepted_))
    return reject(ENOBUFS);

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

auto socket_service::seal(detail::socket_state &state) noexcept
    -> std::optional<io::io_error> {
  const int fd = std::exchange(state.fd, -1);
  state.phase = socket_phase::closed;
  resources_[state.slot].reset();
  // Linux releases the descriptor even on EINTR. Never retry its number.
  if (fd >= 0 && ::close(fd) < 0) {
    state.close_error = system_error(errno, io::operation_kind::close);
    state.close_error->effects = io::effect_state::unknown;
  }
  return state.close_error;
}

auto socket_service::close(socket_handle const &socket, completion done,
                           void *context) noexcept
    -> std::expected<void, io::io_error> {
  check_owner();
  auto state = socket.state_;
  if (!owns(state.get()))
    return std::unexpected(system_error(EBADF, io::operation_kind::close));
  if (state->phase == socket_phase::closing) {
    if (done && state->closed)
      return std::unexpected(system_error(EBUSY, io::operation_kind::close));
    if (done) {
      state->closed = done;
      state->close_context = context;
    }
    return {};
  }
  if (!state->pending) {
    const auto error = state->phase == socket_phase::closed ? state->close_error
                                                            : seal(*state);
    if (done)
      done(context, error ? outcome{*error} : outcome{std::monostate{}});
    else if (error)
      return std::unexpected(*error);
    return {};
  }
  state->phase = socket_phase::closing;
  state->closed = done;
  state->close_context = context;
  for (auto &slot : records_) {
    if (slot && slot->op.socket_ == state && !slot->result &&
        slot->stop == io::stop_reason::none)
      slot->stop = io::stop_reason::shutdown;
  }
  return {};
}

auto socket_service::error(record const &op, int code, io::effect_state effects,
                           std::uint64_t native) const noexcept
    -> io::io_error {
  auto id = op.id;
  id.native_id = native;
  return {{code, std::generic_category()},
          kind(op.op.kind_),
          id,
          op.progress,
          effects,
          op.stop};
}

bool socket_service::at_lane_head(record const &op) const noexcept {
  return std::ranges::none_of(records_, [&](auto const &slot) {
    return slot && slot->id.logical_id < op.id.logical_id &&
           slot->op.socket_ == op.op.socket_ &&
           direction(slot->op.kind_) == direction(op.op.kind_);
  });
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
    if (op.stop == io::stop_reason::none)
      continue;
    if (!op.target) {
      stop_without_target(op);
      return true;
    }
    if (op.cancel_sent || !ring_.client_published(op.target_ticket))
      continue;
    io_uring_sqe sqe{};
    io_uring_prep_cancel64(&sqe, op.target, 0);
    io_uring_sqe_set_data64(&sqe, next_native());
    if (ring_.commit_client(sqe, true)) {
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

bool socket_service::admit_one() noexcept {
  record *next = nullptr;
  for (auto &slot : records_) {
    if (slot && !slot->result && !slot->target && !slot->cancel &&
        slot->stop == io::stop_reason::none &&
        has_native_credit(direction(slot->op.kind_)) && at_lane_head(*slot) &&
        (!next || slot->id.logical_id < next->id.logical_id))
      next = &*slot;
  }
  if (!next)
    return false;
  auto &op = *next;
  observe_stop(op);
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
  const auto fd = request.socket_->fd;
  io_uring_sqe sqe{};
  if (op.step != native_step::transfer) {
    const auto events = direction(type) == lane::receive ? POLLIN : POLLOUT;
    io_uring_prep_poll_add(&sqe, fd, events);
  } else {
    const auto receive =
        type == action::receive_some || type == action::receive_exactly;
    const auto send = type == action::send_some || type == action::send_all;
    if ((receive && request.output_.empty()) ||
        (send && request.input_.empty())) {
      op.result = io::transfer_result{};
      return true;
    }
    switch (type) {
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
    case action::receive_some:
    case action::receive_exactly:
      op.offered = static_cast<unsigned>(std::min<std::size_t>(
          request.output_.size() - op.progress, limits_.stream_segment_bytes));
      io_uring_prep_recv(&sqe, fd, request.output_.data() + op.progress,
                         op.offered, MSG_DONTWAIT);
      break;
    case action::send_some:
    case action::send_all:
      op.offered = static_cast<unsigned>(std::min<std::size_t>(
          request.input_.size() - op.progress, limits_.stream_segment_bytes));
      io_uring_prep_send(&sqe, fd, request.input_.data() + op.progress,
                         op.offered, MSG_DONTWAIT | MSG_NOSIGNAL);
      break;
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
    op.target = sqe.user_data;
    op.target_ticket = *ticket;
    op.cancel_sent = false;
    op.committed = true;
    ++native_active_;
    ++native_by_lane_[static_cast<std::size_t>(direction(type))];
    return true;
  }
  return false;
}

void socket_service::finish_native(record &op, std::uint64_t native,
                                   int result) noexcept {
  const auto type = op.op.kind_;
  const auto prefix =
      op.progress ? io::effect_state::confirmed_prefix : io::effect_state::none;
  if (op.step != native_step::transfer && result > 0) {
    if (static_cast<unsigned>(result) & POLLNVAL)
      control_failure("socket poll encountered an invalid owned descriptor");
    const bool connecting = op.step == native_step::connect_ready;
    op.step = native_step::transfer;
    if (!connecting)
      return;
    // The target completed with EINPROGRESS. The readiness result now makes
    // SO_ERROR authoritative, including a refused nonblocking connection.
    int status{};
    socklen_t size = sizeof(status);
    if (::getsockopt(op.op.socket_->fd, SOL_SOCKET, SO_ERROR, &status, &size) <
        0)
      status = errno;
    result = -status;
  } else if (op.step != native_step::transfer && result == 0) {
    control_failure("socket poll delivered no readiness events");
  }

  if (result < 0) {
    if (op.step == native_step::transfer &&
        (result == -EAGAIN || result == -EWOULDBLOCK) &&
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
      static_cast<void>(seal(*accepted));
      op.result = error(op, EAFNOSUPPORT, io::effect_state::unknown, native);
      return;
    }
    accepted->family = family(*peer);
    accepted->kind = role::stream;
    accepted->phase = socket_phase::established;
    op.result = accepted_socket{socket_handle{std::move(accepted)}, *peer};
    return;
  }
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
      op.result = error(op, receiving ? ENODATA : EIO, prefix, native);
    return;
  }
  op.progress += static_cast<unsigned>(result);
  if (type == action::send_some || type == action::receive_some ||
      op.progress == (receiving ? op.op.output_.size() : op.op.input_.size()))
    op.result = io::transfer_result{op.progress};
}

void socket_service::complete(io::uring::client_event event) noexcept {
  const auto [id, flags, result] = event;
  for (auto &slot : records_) {
    if (!slot)
      continue;
    auto &op = *slot;
    const auto release_credit = [&] {
      --native_active_;
      --native_by_lane_[static_cast<std::size_t>(direction(op.op.kind_))];
    };
    if (op.target == id) {
      // SOCK_NONEMPTY is an informational hint on receive CQEs.
      // It neither retains the request nor promises another useful receive.
      const auto type = op.op.kind_;
      const auto allowed = op.step == native_step::transfer &&
                                   (type == action::receive_some ||
                                    type == action::receive_exactly ||
                                    type == action::receive_from)
                               ? IORING_CQE_F_SOCK_NONEMPTY
                               : 0U;
      if (flags & ~allowed)
        control_failure("unexpected socket target flags",
                        static_cast<int>(flags));
      op.target = 0;
      if (!op.cancel)
        release_credit();
      op.last_target = id;
      finish_native(op, id, result);
      return;
    }
    if (op.cancel == id) {
      if (flags != 0)
        control_failure("unexpected socket cancel flags",
                        static_cast<int>(flags));
      if (result != 0 && result != -EALREADY && result != -ENOENT)
        control_failure("socket cancel result", result);
      op.cancel = 0;
      if (!op.target)
        release_credit();
      return;
    }
  }
  control_failure("unknown socket completion identity");
}

bool socket_service::deliver_one() noexcept {
  for (auto &slot : records_) {
    if (!slot || !slot->result || slot->target || slot->cancel ||
        (slot->committed && !at_lane_head(*slot)))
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
        static_cast<void>(seal(*state));
      else
        state->phase = socket_phase::created;
    }
    if (op.op.kind_ == action::shutdown_send) {
      state->shutdown_pending = false;
      if (state->phase != socket_phase::closing &&
          (std::holds_alternative<std::monostate>(result) || op.committed))
        state->phase = socket_phase::send_half_closed;
    }

    slot.reset();
    completion closed = nullptr;
    if (--state->pending == 0 && state->phase == socket_phase::closing) {
      static_cast<void>(seal(*state));
      closed = std::exchange(state->closed, nullptr);
    }
    done(context, std::move(result));
    if (closed)
      closed(state->close_context, state->close_error
                                       ? outcome{*state->close_error}
                                       : outcome{std::monostate{}});
    return true;
  }
  return false;
}

bool socket_service::service_one(io::uring::phase current) noexcept {
  switch (current) {
  case io::uring::phase::control:
    return stop_one();
  case io::uring::phase::deadlines: {
    const auto now = clock::now();
    for (auto &slot : records_) {
      if (!slot || slot->result || slot->stop != io::stop_reason::none ||
          !slot->op.deadline_ || *slot->op.deadline_ > now)
        continue;
      slot->stop = io::stop_reason::deadline;
      if (!slot->target)
        stop_without_target(*slot);
      return true;
    }
    return false;
  }
  case io::uring::phase::admission:
    return admit_one();
  case io::uring::phase::delivery:
    return deliver_one();
  default:
    return false;
  }
}

bool socket_service::pending() noexcept {
  return std::ranges::any_of(records_, [&](auto const &slot) {
    if (!slot)
      return false;
    if (slot->result)
      return !slot->target && !slot->cancel &&
             (at_lane_head(*slot) || !slot->committed);
    if (!slot->target)
      return slot->stop != io::stop_reason::none ||
             (!slot->cancel && has_native_credit(direction(slot->op.kind_)) &&
              at_lane_head(*slot));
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
  return native_active_ == 0 &&
         std::ranges::none_of(
             records_, [](auto const &slot) { return slot.has_value(); });
}

std::uint64_t socket_service::completion_burst() const noexcept {
  // One target and one cancellation per record. Wake is counted by the ring.
  return 2ULL * limits_.native_requests;
}

} // namespace sched_flow::net::linux_native

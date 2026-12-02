#pragma once

#include "accept/batch.hpp"
#include "bundle/batch.hpp"
#include "receive/requests.hpp"
#include "ring.hpp"
#include "send/requests.hpp"

#include <sched-flow/net.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace sched_flow::net::linux_native {

namespace detail {
struct socket_state;
}

class socket_handle {
public:
  socket_handle() noexcept = default;
  socket_handle(socket_handle &&) noexcept = default;
  auto operator=(socket_handle &&) noexcept -> socket_handle & = default;

private:
  friend class operation;
  friend class socket_service;
  friend class close_waiter;
  explicit socket_handle(std::shared_ptr<detail::socket_state> state) noexcept
      : state_(std::move(state)) {}
  std::shared_ptr<detail::socket_state> state_;
};

struct accepted_socket {
  socket_handle socket;
  endpoint peer;
};

struct direct_accept_result {
  std::array<socket_handle, io::uring::direct_accept::slots> sockets;
  unsigned size{};
  std::optional<io::io_error> tail_error;
};

class receive_lane {
public:
  receive_lane() noexcept = default;
  receive_lane(receive_lane &&) noexcept = default;
  auto operator=(receive_lane &&) noexcept -> receive_lane & = default;

private:
  friend class socket_service;
  friend class operation;
  explicit receive_lane(std::shared_ptr<detail::socket_state> socket) noexcept
      : socket_(std::move(socket)) {}
  std::shared_ptr<detail::socket_state> socket_;
};

struct provided_buffer {
  const std::uint16_t group;
  const std::uint16_t id;
  io::mutable_buffer bytes{};
  memory::unit_identity allocation{};
  io::uring::receive::publication publication{};
  bool incremental{};
  using event_callback = bool (*)(void *, io::uring::receive::event, int,
                                  io::request_identity) noexcept;
  event_callback on_event{}; // Non-null only for multishot.
  std::optional<io::uring::receive_bundle_batch> bundle{};
  io::uring::bundle_completion completion{};

  [[nodiscard]] auto observe(io::uring::client_event) noexcept
      -> io::uring::receive::event;
};

class accept_reservation {
public:
  accept_reservation();
  accept_reservation(accept_reservation &&) noexcept = default;
  auto operator=(accept_reservation &&) noexcept
      -> accept_reservation & = default;

private:
  friend class operation;
  std::shared_ptr<detail::socket_state> resource_;
};

struct stopped {};
struct bundle_send_result {
  std::uint64_t bytes{};
  std::array<memory::const_buffer_lease, io::uring::send_bundle_leases>
      unsent{};
  unsigned unsent_count{};
};
using outcome =
    std::variant<std::monostate, io::transfer_result, datagram_result,
                 accepted_socket, socket_handle, endpoint, direct_accept_result,
                 io::io_error, stopped, bundle_send_result>;
using completion = void (*)(void *, outcome) noexcept;
using deadline = std::optional<io::uring::clock::time_point>;

// Its constructor reserves both publication and delivery; start only joins
// the resource's independently reserved cleanup.
class close_waiter {
public:
  close_waiter(socket_handle const &, completion, void *);
  ~close_waiter();
  close_waiter(close_waiter const &) = delete;
  auto operator=(close_waiter const &) -> close_waiter & = delete;
  void start() noexcept;

private:
  friend class socket_service;
  close_waiter() noexcept = default; // Retired list marker.
  void deliver() noexcept;
  static close_waiter retired_;
  std::shared_ptr<detail::socket_state> resource_;
  std::shared_ptr<io::uring::publication_gate> quota_;
  completion done_{};
  void *context_{};
  close_waiter *next_{};
  bool started_{};
};

enum class address_family : std::uint8_t { ipv4, ipv6 };

// Lazy descriptions capture a resource and endpoint; spans remain borrowed.
// One-shot accept allocates its unbound resource/cleanup record here.
class operation {
public:
  operation(operation &&) noexcept = default;
  auto operator=(operation &&) noexcept -> operation & = default;

private:
  enum class action : std::uint8_t {
    make_tcp,
    make_udp,
    listen,
    bind,
    local_endpoint,
    adopt_stream,
    connect,
    accept,
    accept_direct,
    receive_some,
    receive_exactly,
    send_some,
    send_all,
    send_bundle,
    receive_from,
    send_to,
    shutdown_send
  };
  friend class socket_service;
  friend auto make_tcp_socket(address_family, deadline) -> operation;
  friend auto make_udp_socket(address_family, deadline) -> operation;
  friend auto listen(endpoint, int, deadline) -> operation;
  friend auto bind(socket_handle const &, endpoint, deadline) noexcept
      -> operation;
  friend auto local_endpoint(socket_handle const &, deadline) noexcept
      -> operation;
  friend auto adopt_stream(int, deadline) -> operation;
  friend auto connect(socket_handle const &, endpoint, deadline) noexcept
      -> operation;
  friend auto accept(socket_handle const &, deadline) -> operation;
  friend auto accept_direct(socket_handle const &, deadline) -> operation;
  friend auto accept(receive_lane const &, accept_reservation) noexcept
      -> operation;
  friend auto receive_some(socket_handle const &, io::mutable_buffer,
                           deadline) noexcept -> operation;
  friend auto receive_some(receive_lane const &, io::mutable_buffer,
                           deadline) noexcept -> operation;
  friend auto receive_some(receive_lane const &, provided_buffer &) noexcept
      -> operation;
  friend auto receive_exactly(socket_handle const &, io::mutable_buffer,
                              deadline) noexcept -> operation;
  friend auto send_some(socket_handle const &, io::const_buffer, deadline,
                        bool) noexcept -> operation;
  friend auto send_owned(socket_handle const &, memory::const_buffer_lease,
                         deadline, bool) noexcept -> operation;
  friend auto send_all(socket_handle const &, io::const_buffer, deadline,
                       bool) noexcept -> operation;
  friend auto send_bundle(socket_handle const &,
                          std::span<memory::const_buffer_lease const>, deadline,
                          bool) noexcept -> operation;
  friend auto receive_from(socket_handle const &, io::mutable_buffer,
                           deadline) noexcept -> operation;
  friend auto send_to(socket_handle const &, io::const_buffer, endpoint,
                      deadline) noexcept -> operation;
  friend auto shutdown_send(socket_handle const &, deadline) noexcept
      -> operation;

  operation(action kind, socket_handle const &socket, deadline limit) noexcept
      : kind_(kind), socket_(socket.state_), deadline_(limit) {}
  operation(action kind, deadline limit);
  explicit operation(receive_lane const &lane, deadline limit) noexcept
      : operation(action::receive_some, lane, limit) {}
  operation(action kind, receive_lane const &lane, deadline limit) noexcept
      : kind_(kind), socket_(lane.socket_), deadline_(limit),
        stream_receive_(true) {}
  operation(receive_lane const &lane, accept_reservation reserve) noexcept
      : operation(action::accept, lane, {}) {
    accepted_ = std::move(reserve.resource_);
  }
  action kind_;
  std::shared_ptr<detail::socket_state> socket_;
  deadline deadline_;
  endpoint peer_{};
  io::mutable_buffer output_;
  io::const_buffer input_;
  std::optional<memory::const_buffer_lease> owned_;
  std::array<memory::const_buffer_lease, io::uring::send_bundle_leases>
      bundle_input_;
  std::size_t bundle_size_{};
  std::shared_ptr<detail::socket_state> accepted_;
  std::array<std::shared_ptr<detail::socket_state>,
             io::uring::direct_accept::slots>
      direct_sockets_;
  provided_buffer *provided_{};
  bool stream_receive_{};
  bool prefer_zero_copy_send_{};
  address_family family_{};
  int setup_argument_{};
};

[[nodiscard]] auto make_tcp_socket(address_family, deadline = {}) -> operation;
[[nodiscard]] auto make_udp_socket(address_family, deadline = {}) -> operation;
[[nodiscard]] auto listen(endpoint, int backlog, deadline = {}) -> operation;
[[nodiscard]] auto bind(socket_handle const &, endpoint, deadline = {}) noexcept
    -> operation;
[[nodiscard]] auto local_endpoint(socket_handle const &, deadline = {}) noexcept
    -> operation;
// Transfers a checked ordinary stream descriptor only on success.
[[nodiscard]] auto adopt_stream(int descriptor, deadline = {}) -> operation;
[[nodiscard]] auto connect(socket_handle const &, endpoint,
                           deadline = {}) noexcept -> operation;
[[nodiscard]] auto accept(socket_handle const &, deadline = {}) -> operation;
[[nodiscard]] auto accept_direct(socket_handle const &, deadline = {})
    -> operation;
[[nodiscard]] auto accept(receive_lane const &, accept_reservation) noexcept
    -> operation;
[[nodiscard]] auto receive_some(socket_handle const &, io::mutable_buffer,
                                deadline = {}) noexcept -> operation;
[[nodiscard]] auto receive_some(receive_lane const &, io::mutable_buffer,
                                deadline = {}) noexcept -> operation;
[[nodiscard]] auto receive_some(receive_lane const &,
                                provided_buffer &) noexcept -> operation;
[[nodiscard]] auto receive_exactly(socket_handle const &, io::mutable_buffer,
                                   deadline = {}) noexcept -> operation;
[[nodiscard]] auto send_some(socket_handle const &, io::const_buffer,
                             deadline = {},
                             bool prefer_zero_copy = false) noexcept
    -> operation;
[[nodiscard]] auto send_owned(socket_handle const &, memory::const_buffer_lease,
                              deadline = {},
                              bool prefer_zero_copy = false) noexcept
    -> operation;
[[nodiscard]] auto send_all(socket_handle const &, io::const_buffer,
                            deadline = {},
                            bool prefer_zero_copy = false) noexcept
    -> operation;
[[nodiscard]] auto
send_bundle(socket_handle const &, std::span<memory::const_buffer_lease const>,
            deadline = {}, bool prefer_zero_copy = false) noexcept -> operation;
[[nodiscard]] auto receive_from(socket_handle const &, io::mutable_buffer,
                                deadline = {}) noexcept -> operation;
[[nodiscard]] auto send_to(socket_handle const &, io::const_buffer, endpoint,
                           deadline = {}) noexcept -> operation;
[[nodiscard]] auto shutdown_send(socket_handle const &, deadline = {}) noexcept
    -> operation;

struct socket_limits {
  unsigned operations = 12;
  unsigned lane_depth = 4;
  unsigned stream_segment_bytes = 64 * 1024;
  unsigned datagram_bytes = 65535;
  unsigned resources = 32;
  unsigned native_requests = 7;
  unsigned close_waiters = 16;
  std::uint64_t context_generation = 1;
  std::uint32_t owner_index = 0;
  unsigned send_notifications = 8;
};

// Ordinary Linux process descriptors only. All calls are owner-thread-only;
// runtime integration may use the ring mailbox to reach this interface.
class socket_service final : private io::uring::ring_client {
public:
  explicit socket_service(io::uring::ring_owner &, socket_limits = {});
  ~socket_service() override;
  socket_service(socket_service const &) = delete;
  auto operator=(socket_service const &) -> socket_service & = delete;

  // Switch at a quiescent receive boundary. Raw receive stays sealed through
  // socket close; destroying a claim cannot silently discard stream state.
  [[nodiscard]] auto claim_receive_lane(socket_handle const &) noexcept
      -> std::expected<receive_lane, io::io_error>;
  using lane_retirement = void (*)(void *, bool discard) noexcept;
  [[nodiscard]] auto claim_stream_lane(socket_handle const &, bool accepting,
                                       lane_retirement, void *) noexcept
      -> std::expected<receive_lane, io::io_error>;
  [[nodiscard]] bool lane_open(receive_lane const &) const noexcept;
  [[nodiscard]] bool lane_discard(receive_lane const &) const noexcept;
  void fail_stream(receive_lane const &) noexcept;
  [[nodiscard]] bool has_public_operations() const noexcept;

  [[nodiscard]] auto post(operation, completion, void *,
                          std::atomic<bool> const *requested = nullptr) noexcept
      -> std::expected<io::request_identity, io::io_error>;
  [[nodiscard]] bool cancel(io::request_identity) noexcept;
  // Owner-only teardown. Retires live resources as their I/O drains.
  void request_shutdown() noexcept;

private:
  struct record;
  struct direct_batch;
  class management;
  using action = operation::action;
  enum class lane : std::uint8_t { receive, send, setup };
  enum class role : std::uint8_t { stream, datagram, listener };
  friend struct detail::socket_state;

  [[nodiscard]] bool
  reserve(std::shared_ptr<detail::socket_state> const &) noexcept;
  [[nodiscard]] bool owns(detail::socket_state const *) const noexcept;
  void check_owner() const noexcept;
  void seal(detail::socket_state &) noexcept;
  [[nodiscard]] bool
  requires_close(detail::socket_state const &) const noexcept;
  [[nodiscard]] bool close_one() noexcept;
  [[nodiscard]] bool close_pending() const noexcept;

  [[nodiscard]] bool service_one(io::uring::phase) noexcept override;
  [[nodiscard]] bool pending() noexcept override;
  [[nodiscard]] auto deadline() noexcept
      -> std::optional<io::uring::clock::time_point> override;
  [[nodiscard]] bool quiescent() const noexcept override;
  [[nodiscard]] std::uint64_t completion_burst() const noexcept override;
  [[nodiscard]] unsigned send_notification_capacity() const noexcept override;
  void complete(io::uring::client_event) noexcept override;

  [[nodiscard]] static auto direction(action) noexcept -> lane;
  [[nodiscard]] static auto kind(action) noexcept -> io::operation_kind;
  [[nodiscard]] static bool creates_resource(action) noexcept;
  [[nodiscard]] static bool uses_management(record const &) noexcept;
  static auto invoke_management(record &) noexcept -> int;
  [[nodiscard]] bool collect_management() noexcept;
  [[nodiscard]] bool stop_one() noexcept;
  [[nodiscard]] bool admit_one() noexcept;
  [[nodiscard]] bool advance_direct(record &, direct_batch &) noexcept;
  void complete_direct(record &, direct_batch &,
                       io::uring::client_event) noexcept;
  [[nodiscard]] bool deliver_one() noexcept;
  void finish_native(record &, std::uint64_t, int) noexcept;
  void stop_without_target(record &) noexcept;
  static void observe_stop(record &) noexcept;
  [[nodiscard]] bool at_lane_head(record const &,
                                  bool for_admission = false) const noexcept;
  [[nodiscard]] bool can_admit(record const &) const noexcept;
  [[nodiscard]] bool can_deliver(record const &) const noexcept;
  [[nodiscard]] bool uses_zero_copy(record const &) const noexcept;
  [[nodiscard]] bool admit_send_bundle(record &) noexcept;
  void finish_send_bundle(record &, io::uring::client_event) noexcept;
  [[nodiscard]] bool has_native_credit(lane) const noexcept;
  [[nodiscard]] std::uint64_t next_native() noexcept;
  [[nodiscard]] auto error(record const &, int, io::effect_state,
                           std::uint64_t native = 0) const noexcept
      -> io::io_error;
  [[nodiscard]] auto error(record const &, std::error_code, io::effect_state,
                           std::uint64_t native = 0) const noexcept
      -> io::io_error;

  io::uring::ring_owner &ring_;
  const socket_limits limits_;
  const std::thread::id owner_;
  std::vector<std::optional<record>> records_;
  io::uring::send_requests send_requests_;
  std::vector<std::weak_ptr<detail::socket_state>> resources_;
  std::uint64_t logical_id_{};
  std::uint64_t native_id_{};
  bool direct_active_{};
  unsigned native_active_{};
  std::optional<io::uring::send_bundle_batch> send_batch_;
  std::array<unsigned, 3> native_by_lane_{};
  std::unique_ptr<management> management_;
  std::shared_ptr<io::uring::publication_gate> close_quota_;
  close_waiter *ready_close_{};
  bool shutting_down_{};
};

} // namespace sched_flow::net::linux_native

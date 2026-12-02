#pragma once

#include "ring.hpp"

#include <sched-flow/net.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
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
  explicit socket_handle(std::shared_ptr<detail::socket_state> state) noexcept
      : state_(std::move(state)) {}
  std::shared_ptr<detail::socket_state> state_;
};

struct accepted_socket {
  socket_handle socket;
  endpoint peer;
};

class receive_lane {
public:
  receive_lane(receive_lane &&) noexcept = default;
  auto operator=(receive_lane &&) noexcept -> receive_lane & = default;

private:
  friend class socket_service;
  friend class operation;
  explicit receive_lane(std::shared_ptr<detail::socket_state> socket) noexcept
      : socket_(std::move(socket)) {}
  std::shared_ptr<detail::socket_state> socket_;
};

struct stopped {};
using outcome =
    std::variant<std::monostate, io::transfer_result, datagram_result,
                 accepted_socket, io::io_error, stopped>;
using completion = void (*)(void *, outcome) noexcept;
using deadline = std::optional<io::uring::clock::time_point>;

enum class address_family : std::uint8_t { ipv4, ipv6 };

// Lazy descriptions capture a resource and endpoint; spans remain borrowed.
// One-shot accept allocates its unbound resource/cleanup record here.
class operation {
public:
  operation(operation &&) noexcept = default;
  auto operator=(operation &&) noexcept -> operation & = default;

private:
  enum class action : std::uint8_t {
    connect,
    accept,
    receive_some,
    receive_exactly,
    send_some,
    send_all,
    receive_from,
    send_to,
    shutdown_send
  };
  friend class socket_service;
  friend auto connect(socket_handle const &, endpoint, deadline) noexcept
      -> operation;
  friend auto accept(socket_handle const &, deadline) -> operation;
  friend auto receive_some(socket_handle const &, io::mutable_buffer,
                           deadline) noexcept -> operation;
  friend auto receive_some(receive_lane const &, io::mutable_buffer,
                           deadline) noexcept -> operation;
  friend auto receive_exactly(socket_handle const &, io::mutable_buffer,
                              deadline) noexcept -> operation;
  friend auto send_some(socket_handle const &, io::const_buffer,
                        deadline) noexcept -> operation;
  friend auto send_owned(socket_handle const &, memory::const_buffer_lease,
                         deadline) noexcept -> operation;
  friend auto send_all(socket_handle const &, io::const_buffer,
                       deadline) noexcept -> operation;
  friend auto receive_from(socket_handle const &, io::mutable_buffer,
                           deadline) noexcept -> operation;
  friend auto send_to(socket_handle const &, io::const_buffer, endpoint,
                      deadline) noexcept -> operation;
  friend auto shutdown_send(socket_handle const &, deadline) noexcept
      -> operation;

  operation(action kind, socket_handle const &socket, deadline limit) noexcept
      : kind_(kind), socket_(socket.state_), deadline_(limit) {}
  explicit operation(receive_lane const &lane, deadline limit) noexcept
      : kind_(action::receive_some), socket_(lane.socket_), deadline_(limit),
        stream_receive_(true) {}
  action kind_;
  std::shared_ptr<detail::socket_state> socket_;
  deadline deadline_;
  endpoint peer_{};
  io::mutable_buffer output_;
  io::const_buffer input_;
  std::optional<memory::const_buffer_lease> owned_;
  std::shared_ptr<detail::socket_state> accepted_;
  bool stream_receive_{};
};

[[nodiscard]] auto connect(socket_handle const &, endpoint,
                           deadline = {}) noexcept -> operation;
[[nodiscard]] auto accept(socket_handle const &, deadline = {}) -> operation;
[[nodiscard]] auto receive_some(socket_handle const &, io::mutable_buffer,
                                deadline = {}) noexcept -> operation;
[[nodiscard]] auto receive_some(receive_lane const &, io::mutable_buffer,
                                deadline = {}) noexcept -> operation;
[[nodiscard]] auto receive_exactly(socket_handle const &, io::mutable_buffer,
                                   deadline = {}) noexcept -> operation;
[[nodiscard]] auto send_some(socket_handle const &, io::const_buffer,
                             deadline = {}) noexcept -> operation;
[[nodiscard]] auto send_owned(socket_handle const &, memory::const_buffer_lease,
                              deadline = {}) noexcept -> operation;
[[nodiscard]] auto send_all(socket_handle const &, io::const_buffer,
                            deadline = {}) noexcept -> operation;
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
  std::uint64_t context_generation = 1;
  std::uint32_t owner_index = 0;
};

// Ordinary Linux process descriptors only. All calls are owner-thread-only;
// runtime integration may use the ring mailbox to reach this interface.
class socket_service final : private io::uring::ring_client {
public:
  explicit socket_service(io::uring::ring_owner &, socket_limits = {});
  ~socket_service() override;
  socket_service(socket_service const &) = delete;
  auto operator=(socket_service const &) -> socket_service & = delete;

  // Synchronous local setup/metadata for the management caller, outside
  // ring turns. Descriptors are nonblocking, close-on-exec and non-lingering.
  [[nodiscard]] auto make_tcp_socket(address_family)
      -> std::expected<socket_handle, io::io_error>;
  [[nodiscard]] auto make_udp_socket(address_family)
      -> std::expected<socket_handle, io::io_error>;
  [[nodiscard]] auto listen(endpoint, int backlog)
      -> std::expected<socket_handle, io::io_error>;
  [[nodiscard]] auto bind(socket_handle const &, endpoint) noexcept
      -> std::expected<void, io::io_error>;
  [[nodiscard]] auto local_endpoint(socket_handle const &) noexcept
      -> std::expected<endpoint, io::io_error>;
  // Transfers a checked connected ordinary stream descriptor on success.
  [[nodiscard]] auto adopt_stream(int descriptor)
      -> std::expected<socket_handle, io::io_error>;

  // Switch at a quiescent receive boundary. Raw receive stays sealed through
  // socket close; destroying a claim cannot silently discard stream state.
  [[nodiscard]] auto claim_receive_lane(socket_handle const &) noexcept
      -> std::expected<receive_lane, io::io_error>;

  [[nodiscard]] auto post(operation, completion, void *,
                          std::atomic<bool> const *requested = nullptr) noexcept
      -> std::expected<io::request_identity, io::io_error>;
  [[nodiscard]] bool cancel(io::request_identity) noexcept;
  // Seals useful acceptance; the optional waiter completes after retirement.
  // One explicit pending waiter is supported. Last-handle cleanup needs none.
  [[nodiscard]] auto close(socket_handle const &, completion = nullptr,
                           void * = nullptr) noexcept
      -> std::expected<void, io::io_error>;

private:
  struct record;
  using action = operation::action;
  enum class lane : std::uint8_t { receive, send, setup };
  enum class role : std::uint8_t { stream, datagram, listener };
  friend struct detail::socket_state;

  [[nodiscard]] auto make(address_family, role)
      -> std::expected<socket_handle, io::io_error>;
  [[nodiscard]] bool
  reserve(std::shared_ptr<detail::socket_state> const &) noexcept;
  [[nodiscard]] bool owns(detail::socket_state const *) const noexcept;
  void check_owner() const noexcept;
  [[nodiscard]] auto seal(detail::socket_state &) noexcept
      -> std::optional<io::io_error>;

  [[nodiscard]] bool service_one(io::uring::phase) noexcept override;
  [[nodiscard]] bool pending() noexcept override;
  [[nodiscard]] auto deadline() noexcept
      -> std::optional<io::uring::clock::time_point> override;
  [[nodiscard]] bool quiescent() const noexcept override;
  [[nodiscard]] std::uint64_t completion_burst() const noexcept override;
  void complete(io::uring::client_event) noexcept override;

  [[nodiscard]] static auto direction(action) noexcept -> lane;
  [[nodiscard]] static auto kind(action) noexcept -> io::operation_kind;
  [[nodiscard]] bool stop_one() noexcept;
  [[nodiscard]] bool admit_one() noexcept;
  [[nodiscard]] bool deliver_one() noexcept;
  void finish_native(record &, std::uint64_t, int) noexcept;
  void stop_without_target(record &) noexcept;
  static void observe_stop(record &) noexcept;
  [[nodiscard]] bool at_lane_head(record const &) const noexcept;
  [[nodiscard]] bool has_native_credit(lane) const noexcept;
  [[nodiscard]] std::uint64_t next_native() noexcept;
  [[nodiscard]] auto error(record const &, int, io::effect_state,
                           std::uint64_t native = 0) const noexcept
      -> io::io_error;

  io::uring::ring_owner &ring_;
  const socket_limits limits_;
  const std::thread::id owner_;
  std::vector<std::optional<record>> records_;
  std::vector<std::weak_ptr<detail::socket_state>> resources_;
  std::uint64_t logical_id_{};
  std::uint64_t native_id_{};
  unsigned native_active_{};
  std::array<unsigned, 3> native_by_lane_{};
};

} // namespace sched_flow::net::linux_native

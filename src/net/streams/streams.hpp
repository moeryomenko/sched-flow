#pragma once

#include "sockets.hpp"

#include <sched-flow/linux_uring/net.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>

namespace sched_flow::net::detail {

class provider_context;

struct provider_link {
  std::atomic<provider_context *> owner{};
};

struct socket_control {
  std::shared_ptr<provider_link> link;
  linux_native::socket_handle socket;
};

struct socket_access {
  static auto handle(std::shared_ptr<socket_control> control) noexcept {
    return socket_handle{std::move(control)};
  }

  static auto control(socket_handle const &socket) noexcept {
    return socket.control_;
  }

  template <class R = io::transfer_result, bool Stoppable = true>
  static auto sender_with(socket_request request) noexcept {
    return socket_sender<R, Stoppable>{std::move(request)};
  }

  template <class R = io::transfer_result, bool Stoppable = true>
  static auto sender_for(socket_handle const &socket,
                         socket_request request) noexcept {
    request.control = socket.control_;
    return sender_with<R, Stoppable>(std::move(request));
  }

  template <class R, bool Stoppable = true, class Stream>
  static auto sender_for_stream(Stream const &stream,
                                socket_request request) noexcept {
    request.stream = stream.state_;
    return sender_with<R, Stoppable>(std::move(request));
  }
};

struct accept_credit {
  linux_native::accept_reservation native;
  std::shared_ptr<socket_control> result;
};

struct stream_waiter {
  std::atomic<bool> const &stop;
  linux_native::deadline deadline;
  socket_storage::completion done;
  void *context;
};

struct stream_state {
  stream_state(std::shared_ptr<socket_control>, bool accepting);
  [[nodiscard]] auto end() const noexcept -> socket_outcome;
  [[nodiscard]] auto handle(std::shared_ptr<stream_state>) const noexcept
      -> socket_outcome;

  const std::shared_ptr<socket_control> source;
  const bool accepting;
  std::atomic<bool> close_requested{};

private:
  friend class stream_service;
  static void native_done(void *, linux_native::outcome) noexcept;
  static bool receive_event(void *, io::uring::receive::event, int,
                            io::request_identity) noexcept;
  static void lane_retired(void *, bool discard) noexcept;
  void discard() noexcept;
  void enqueue(socket_outcome) noexcept;
  [[nodiscard]] auto dequeue() noexcept -> socket_outcome;
  [[nodiscard]] auto operation_kind() const noexcept -> io::operation_kind;
  [[nodiscard]] auto consumer_ready() const noexcept -> bool;
  [[nodiscard]] auto consume(stream_waiter const &) noexcept -> socket_outcome;
  void deliver() noexcept;

  linux_native::receive_lane lane;
  std::shared_ptr<stream_buffers> buffers;
  std::array<socket_outcome, io::uring::receive::fragment_limit> queue;
  std::size_t head{};
  std::size_t size{};
  std::optional<io::io_error> terminal;
  stream_waiter *consumer{};
  std::optional<accept_credit> spare_accept;
  std::shared_ptr<socket_control> inflight_accept;
  linux_native::provided_buffer *inflight_buffer{};
  bool eof{};
  bool closing{};
  bool retired{};
};

// Each occupied slot holds the stream through its native and socket retirement
// obligations. Only connect allocates the public and native accept credits.
class stream_service {
public:
  stream_service(io::uring::ring_owner &, linux_native::socket_service &);
  [[nodiscard]] auto start(receive_profile = receive_profile::one_shot) noexcept
      -> std::expected<void, int>;
  [[nodiscard]] auto profile() const noexcept -> receive_profile;
  [[nodiscard]] auto open(std::shared_ptr<stream_state>) noexcept
      -> socket_outcome;
  [[nodiscard]] auto attach(stream_state &, stream_waiter &,
                            std::optional<accept_credit>) noexcept
      -> std::optional<socket_outcome>;
  [[nodiscard]] bool service_one(io::uring::phase) noexcept;
  [[nodiscard]] bool pending() const noexcept;
  [[nodiscard]] bool has_waiters() const noexcept;
  [[nodiscard]] bool has_streams() const noexcept;
  [[nodiscard]] auto deadline() const noexcept -> linux_native::deadline;
  [[nodiscard]] bool seal_returns() noexcept;
  void retire_buffers() noexcept;

private:
  [[nodiscard]] bool can_admit(stream_state const &) const noexcept;
  [[nodiscard]] bool should_discard(stream_state const &) const noexcept;
  void admit(stream_state &) noexcept;

  linux_native::socket_service &sockets_;
  std::shared_ptr<stream_buffers> buffers_;
  std::array<std::shared_ptr<stream_state>,
             io::uring::ring_owner::provided_groups>
      streams_{};
  std::size_t admission_cursor_{};
};

} // namespace sched_flow::net::detail

#pragma once

#include <sched-flow/execution.hpp>
#include <sched-flow/io.hpp>
#include <sched-flow/linux_uring.hpp>
#include <sched-flow/net.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow::net {

namespace detail {
struct socket_control;
struct socket_access;
struct stream_state;
class stream_buffers;
template <class Result, bool Stoppable> class socket_sender;
} // namespace detail

enum class address_family : std::uint8_t { ipv4, ipv6 };

// Owns a TCP socket, listener or UDP socket. A sender captures an independent
// reference to the resource. Synchronize moves/destruction of the same handle.
class socket_handle {
public:
  socket_handle() noexcept = default;
  socket_handle(socket_handle &&) noexcept = default;
  auto operator=(socket_handle &&) noexcept -> socket_handle & = default;

  [[nodiscard]] explicit operator bool() const noexcept {
    return static_cast<bool>(control_);
  }

private:
  friend struct detail::socket_access;
  explicit socket_handle(
      std::shared_ptr<detail::socket_control> control) noexcept
      : control_(std::move(control)) {}
  std::shared_ptr<detail::socket_control> control_;
};

struct accepted_socket {
  socket_handle socket;
  endpoint peer;
};

struct direct_accepted_socket {
  socket_handle socket;
  std::optional<endpoint> peer{}; // Explicitly absent in this profile.
};

struct direct_accept_result {
  // The first size entries own sockets in acceptance order.
  std::array<direct_accepted_socket, 2> sockets{};
  std::size_t size{};
  // Preserves an error after partial success. An empty failure uses set_error.
  std::optional<io::io_error> tail_error{};
};

// The first unsent_count entries retain the unsent ranges in logical order.
// Copies retain the same immutable ranges; synchronize access to an object
// that is being moved, changed or destroyed.
struct send_bundle_result {
  std::uint64_t bytes{};
  std::array<memory::const_buffer_lease, 4> unsent{};
  unsigned unsent_count{};
};

struct socket_options {
  std::optional<std::chrono::steady_clock::time_point> deadline{};
  // Used by TCP send_some, send_all and send_owned on an enabled context.
  // Borrowed payloads must remain unchanged until terminal completion.
  bool prefer_zero_copy_send = false;
};

// Ordinary receives produce one immutable slice. Copies retain the same
// publication and can outlive the stream, socket and context.
class received_chunk {
public:
  received_chunk(received_chunk const &) noexcept = default;
  received_chunk(received_chunk &&) noexcept = default;
  auto operator=(received_chunk const &) noexcept -> received_chunk &;
  auto operator=(received_chunk &&) noexcept -> received_chunk &;
  ~received_chunk();

  [[nodiscard]] auto bytes() const noexcept -> std::span<std::byte const> {
    return lease_.bytes();
  }

private:
  friend class detail::stream_buffers;
  received_chunk(std::shared_ptr<detail::stream_buffers>,
                 memory::const_buffer_lease) noexcept;
  std::shared_ptr<detail::stream_buffers> buffers_;
  memory::const_buffer_lease lease_;
};

// Move-only controls for the claimed socket lanes. Close the stream explicitly
// or drain its context. Synchronize moves/destruction of the same handle.
class receive_stream {
public:
  receive_stream() noexcept = default;
  receive_stream(receive_stream &&) noexcept = default;
  auto operator=(receive_stream &&) noexcept -> receive_stream & = default;

private:
  friend struct detail::socket_access;
  friend struct detail::stream_state;
  explicit receive_stream(std::shared_ptr<detail::stream_state> state) noexcept
      : state_(std::move(state)) {}
  std::shared_ptr<detail::stream_state> state_;
};

class accept_stream {
public:
  accept_stream() noexcept = default;
  accept_stream(accept_stream &&) noexcept = default;
  auto operator=(accept_stream &&) noexcept -> accept_stream & = default;

private:
  friend struct detail::socket_access;
  friend struct detail::stream_state;
  explicit accept_stream(std::shared_ptr<detail::stream_state> state) noexcept
      : state_(std::move(state)) {}
  std::shared_ptr<detail::stream_state> state_;
};

// Backend for new TCP receive streams in a Linux owner context.
enum class receive_profile : std::uint8_t {
  one_shot,
  multishot,
  incremental_multishot
};

// Live observations passed to the deployment for this registration attempt.
// The string views are valid only during the callback.
struct hardware_receive_identity {
  io::linux_uring::hardware_receive_config configuration;
  std::uint64_t network_namespace;
  std::uint64_t socket_cookie;
};

// Use a separate deployment object per attempted registration. Calls are
// synchronous on the service owner thread; callbacks must not reenter it.
class hardware_receive_deployment {
public:
  virtual ~hardware_receive_deployment() = default;
  // Authorize this live interface, queue and socket. Attest stable steering,
  // queue exclusivity and the finite CQE32 receive contract for this kernel.
  [[nodiscard]] virtual bool
  authorize(hardware_receive_identity const &) noexcept = 0;
  // Called after the ring closes, including failed registration attempts.
  // Return true only on independent evidence that this attempt has no old
  // device, pool, DMA or refill references to either mapping.
  [[nodiscard]] virtual bool
  device_released(hardware_receive_identity const &) noexcept = 0;
};

// Dedicated, manually driven Linux CQE32 service. One connected TCP socket,
// one queue and one attach attempt. All calls except lease use are confined
// to the constructing thread. See docs/api/hardware-receive.md.
class hardware_receive_service {
  struct state;

public:
  // Move-only immutable slice. It can outlive the service and may be moved
  // to another thread. Synchronize access to the same lease object.
  class lease {
  public:
    lease() noexcept = default;
    lease(lease &&) noexcept;
    auto operator=(lease &&) noexcept -> lease &;
    ~lease();

    [[nodiscard]] auto bytes() const noexcept -> std::span<std::byte const> {
      return bytes_;
    }

  private:
    friend class hardware_receive_service;
    lease(std::shared_ptr<state>, std::atomic<bool> *,
          std::span<std::byte const>) noexcept;
    void reset() noexcept;
    std::shared_ptr<state> state_;
    std::atomic<bool> *held_{};
    std::span<std::byte const> bytes_{};
  };

  struct event {
    lease chunk{};
    bool eof{}; // Empty with eof=false means pending.
  };

  hardware_receive_service();
  hardware_receive_service(hardware_receive_service const &) = delete;
  auto operator=(hardware_receive_service const &)
      -> hardware_receive_service & = delete;
  ~hardware_receive_service();

  // Takes ownership of descriptor only on success. Supply an exclusively
  // owned connected TCP descriptor bound to the configured interface.
  [[nodiscard]] auto
  attach(int descriptor, io::linux_uring::hardware_receive_config const &,
         std::shared_ptr<hardware_receive_deployment>) noexcept
      -> std::expected<void, std::error_code>;
  // Drives refills and receives; does not wait for a packet. Terminal errors
  // seal receive, and EOF can be observed again. Nothing is replayed.
  [[nodiscard]] auto poll() noexcept -> std::expected<event, std::error_code>;
  // Seals receive and returns false while any lease is held. Once all
  // leases are gone, attempts cancel/drain and closes the ring and socket.
  // Retry until independent device release has been observed.
  [[nodiscard]] bool try_close() noexcept;

private:
  std::shared_ptr<state> state_;
};

// Manual owner context for ordinary Linux socket operations. Creation, local
// setup, driving and teardown use one owner thread. Startup never falls back
// to a different provider. See docs/api/net.md for the lifecycle contract.
class linux_uring_context {
public:
  using clock = std::chrono::steady_clock;
  linux_uring_context(linux_uring_context const &) = delete;
  auto operator=(linux_uring_context const &) -> linux_uring_context & = delete;
  ~linux_uring_context();

  // Start after checking live capabilities.
  [[nodiscard]] static auto start_with_capabilities()
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Also requires both strings to match the running kernel's uname identity.
  [[nodiscard]] static auto start(std::string_view kernel_release,
                                  std::string_view kernel_build)
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Explicit opt-in; startup fails if the live probe fails.
  [[nodiscard]] static auto start_direct_accept_with_capabilities()
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Also requires both strings to match the running kernel's uname identity.
  [[nodiscard]] static auto start_direct_accept(std::string_view kernel_release,
                                                std::string_view kernel_build)
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  [[nodiscard]] static auto start_development_probe()
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Requests the experimental TCP SEND_ZC profile; startup still succeeds if
  // the optional opcode or its extra CQ capacity is unavailable.
  [[nodiscard]] static auto start_development_zero_copy_probe()
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Owner-thread only. Reports selection, not kernel qualification or that a
  // specific send avoided copying.
  [[nodiscard]] bool zero_copy_send_enabled() const noexcept;
  // Requests a development-only receive profile. An unsupported profile
  // selects one-shot before any application receive can commit.
  [[nodiscard]] static auto start_development_receive_probe(receive_profile)
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Owner-thread only. Reports the selected backend, not qualification.
  [[nodiscard]] auto receive_stream_profile() const noexcept -> receive_profile;
  // Requests experimental TCP bundles. Ordinary receive streams remain
  // available if the optional profile cannot be selected.
  [[nodiscard]] static auto start_development_bundle_probe()
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // Explicit segmented bundles. Startup fails if live support is unavailable.
  [[nodiscard]] static auto start_bundle()
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  // The equivalent pinned form, also intended for named qualification.
  [[nodiscard]] static auto
  start_bundle_qualification_probe(std::string_view kernel_release,
                                   std::string_view kernel_build)
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  [[nodiscard]] bool bundles_enabled() const noexcept;

  void run_one(clock::time_point latest_wake) noexcept;
  [[nodiscard]] bool try_close() noexcept;

  [[nodiscard]] auto make_tcp_socket(address_family, socket_options = {})
      -> detail::socket_sender<socket_handle, true>;
  [[nodiscard]] auto make_udp_socket(address_family, socket_options = {})
      -> detail::socket_sender<socket_handle, true>;
  [[nodiscard]] auto listen(endpoint local, int backlog, socket_options = {})
      -> detail::socket_sender<socket_handle, true>;
  [[nodiscard]] auto bind(socket_handle const &, endpoint local,
                          socket_options = {}) noexcept
      -> detail::socket_sender<void, true>;
  [[nodiscard]] auto local_endpoint(socket_handle const &,
                                    socket_options = {}) noexcept
      -> detail::socket_sender<endpoint, true>;

private:
  struct state;
  static auto start_configured(std::string_view kernel_release,
                               std::string_view kernel_build,
                               bool direct_accept, bool bundles, bool pinned)
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  static auto start_development(bool enable_zero_copy_send,
                                receive_profile = receive_profile::one_shot,
                                bool enable_bundles = false)
      -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;
  explicit linux_uring_context(receive_profile = receive_profile::one_shot,
                               bool direct_accept = false,
                               bool segmented_bundles = false);
  std::unique_ptr<state> state_;
};

namespace detail {
enum class socket_action : std::uint8_t {
  make_tcp,
  make_udp,
  listen,
  bind,
  local_endpoint,
  connect,
  accept,
  receive_some,
  receive_exactly,
  send_some,
  send_all,
  send_owned,
  send_bundle,
  receive_from,
  send_to,
  shutdown_send,
  close,
  open_receive_stream,
  open_accept_stream,
  next_receive,
  next_accept,
  accept_direct
};

struct socket_request {
  std::shared_ptr<socket_control> control{};
  socket_action action;
  endpoint peer{};
  address_family family{};
  int backlog{};
  io::mutable_buffer output{};
  io::const_buffer input{};
  memory::const_buffer_lease lease{};
  std::array<memory::const_buffer_lease, 4> bundle{};
  unsigned bundle_size{};
  socket_options options{};
  std::shared_ptr<stream_state> stream{};
};

struct stopped {};
using socket_outcome =
    std::variant<std::monostate, io::transfer_result, datagram_result,
                 accepted_socket, socket_handle, endpoint, receive_stream,
                 accept_stream, std::optional<received_chunk>,
                 std::optional<accepted_socket>, io::io_error, stopped,
                 direct_accept_result, send_bundle_result>;

struct stop_notification {
  void (*notify)(void *) noexcept;
  void *context;
  void operator()() const noexcept { notify(context); }
};

struct stop_binding {
  void *context{};
  void *(*construct)(void *, stop_notification) noexcept {};
  void (*destroy)(void *) noexcept {};
};

class socket_storage {
public:
  using completion = void (*)(void *, socket_outcome) noexcept;
  socket_storage(socket_request, stop_binding, completion, void *);
  ~socket_storage();
  socket_storage(socket_storage const &) = delete;
  auto operator=(socket_storage const &) -> socket_storage & = delete;
  void start() noexcept;

private:
  struct state;
  std::unique_ptr<state> state_;
};

template <class Result, bool Stoppable> struct socket_signatures {
  using type =
      execution::completion_signatures<execution::set_value_t(Result),
                                       execution::set_error_t(io::io_error),
                                       execution::set_stopped_t()>;
};

template <> struct socket_signatures<void, true> {
  using type =
      execution::completion_signatures<execution::set_value_t(),
                                       execution::set_error_t(io::io_error),
                                       execution::set_stopped_t()>;
};

template <> struct socket_signatures<void, false> {
  using type =
      execution::completion_signatures<execution::set_value_t(),
                                       execution::set_error_t(io::io_error)>;
};

template <class R>
using socket_token = stop_token_of_t<execution::env_of_t<R const &>>;

template <class R>
concept socket_stop_receiver =
    std::is_nothrow_constructible_v<
        stop_callback_for_t<socket_token<R>, stop_notification>,
        socket_token<R> const &, stop_notification> &&
    std::is_nothrow_destructible_v<
        stop_callback_for_t<socket_token<R>, stop_notification>>;

template <class Result, bool Stoppable, class R> class socket_operation {
  using token_type =
      std::conditional_t<Stoppable, socket_token<R>, never_stop_token>;
  using callback_type = stop_callback_for_t<token_type, stop_notification>;

public:
  using operation_state_concept = execution::operation_state_t;

  template <class Receiver>
  socket_operation(Receiver &&receiver, socket_request request)
      : receiver_(std::forward<Receiver>(receiver)), token_(select_token()),
        storage_(std::move(request), bind_stop(), complete, this) {}

  void start() noexcept { storage_.start(); }

private:
  auto select_token() const noexcept -> token_type {
    if constexpr (Stoppable)
      return sched_flow::get_stop_token(execution::get_env(receiver_));
    else
      return {};
  }

  auto bind_stop() noexcept -> stop_binding {
    if (!token_.stop_possible())
      return {};

    return {
        this,
        +[](void *context, stop_notification signal) noexcept -> void * {
          auto &self = *static_cast<socket_operation *>(context);
          self.callback_.emplace(std::as_const(self.token_), signal);

          return &self.callback_;
        },
        +[](void *context) noexcept {
          static_cast<std::optional<callback_type> *>(context)->reset();
        },
    };
  }

  static void complete(void *context, socket_outcome value) noexcept {
    auto &receiver = static_cast<socket_operation *>(context)->receiver_;
    if (auto *error = std::get_if<io::io_error>(&value)) {
      execution::set_error(std::move(receiver), std::move(*error));
      return;
    }
    if constexpr (Stoppable) {
      if (std::holds_alternative<stopped>(value)) {
        execution::set_stopped(std::move(receiver));
        return;
      }
    }
    if constexpr (std::is_void_v<Result>) {
      if (std::holds_alternative<std::monostate>(value)) {
        execution::set_value(std::move(receiver));
        return;
      }
    } else if (auto *result = std::get_if<Result>(&value)) {
      execution::set_value(std::move(receiver), std::move(*result));
      return;
    }

    std::terminate(); // The provider must match its declared value channel.
  }

  R receiver_;
  token_type token_;
  std::optional<callback_type> callback_;
  socket_storage storage_;
};

template <class Result, bool Stoppable = true> class socket_sender {
public:
  using sender_concept = execution::sender_t;
  using completion_signatures =
      typename socket_signatures<Result, Stoppable>::type;
  socket_sender(socket_sender &&) noexcept = default;
  auto operator=(socket_sender &&) noexcept -> socket_sender & = default;

  template <execution::receiver_of<completion_signatures> R>
    requires(!Stoppable || socket_stop_receiver<std::remove_cvref_t<R>>)
  auto connect(R &&receiver) && {
    return socket_operation<Result, Stoppable, std::remove_cvref_t<R>>{
        std::forward<R>(receiver), std::move(request_)};
  }

private:
  friend struct socket_access;
  explicit socket_sender(socket_request request) noexcept
      : request_(std::move(request)) {}
  socket_request request_;
};
} // namespace detail

[[nodiscard]] auto connect(socket_handle const &, endpoint,
                           socket_options = {}) noexcept
    -> detail::socket_sender<void>;
[[nodiscard]] auto accept(socket_handle const &, socket_options = {}) noexcept
    -> detail::socket_sender<accepted_socket>;
// One finite multishot batch, with at most one batch active per context.
// The first shot initiates cancellation; further shots may arrive until final.
[[nodiscard]] auto accept_direct(socket_handle const &,
                                 socket_options = {}) noexcept
    -> detail::socket_sender<direct_accept_result>;
[[nodiscard]] auto receive_some(socket_handle const &, io::mutable_buffer,
                                socket_options = {}) noexcept
    -> detail::socket_sender<io::transfer_result>;
[[nodiscard]] auto receive_exactly(socket_handle const &, io::mutable_buffer,
                                   socket_options = {}) noexcept
    -> detail::socket_sender<io::transfer_result>;
[[nodiscard]] auto send_some(socket_handle const &, io::const_buffer,
                             socket_options = {}) noexcept
    -> detail::socket_sender<io::transfer_result>;
[[nodiscard]] auto send_all(socket_handle const &, io::const_buffer,
                            socket_options = {}) noexcept
    -> detail::socket_sender<io::transfer_result>;
[[nodiscard]] auto send_owned(socket_handle const &, memory::const_buffer_lease,
                              socket_options = {}) noexcept
    -> detail::socket_sender<io::transfer_result>;
// Copies up to four immutable leases; the span itself need not survive the
// call. The result is a confirmed prefix of the concatenation. No automatic
// suffix submission is performed. Requires an enabled development context.
[[nodiscard]] auto send_bundle(socket_handle const &,
                               std::span<memory::const_buffer_lease const>,
                               socket_options = {}) noexcept
    -> detail::socket_sender<send_bundle_result>;
[[nodiscard]] auto receive_from(socket_handle const &, io::mutable_buffer,
                                socket_options = {}) noexcept
    -> detail::socket_sender<datagram_result>;
[[nodiscard]] auto send_to(socket_handle const &, io::const_buffer, endpoint,
                           socket_options = {}) noexcept
    -> detail::socket_sender<io::transfer_result>;
[[nodiscard]] auto shutdown_send(socket_handle const &,
                                 socket_options = {}) noexcept
    -> detail::socket_sender<void>;
[[nodiscard]] auto close(socket_handle const &) noexcept
    -> detail::socket_sender<void, false>;

[[nodiscard]] auto open_receive_stream(socket_handle const &,
                                       socket_options = {}) noexcept
    -> detail::socket_sender<receive_stream>;
[[nodiscard]] auto open_accept_stream(socket_handle const &,
                                      socket_options = {}) noexcept
    -> detail::socket_sender<accept_stream>;
[[nodiscard]] auto next(receive_stream const &, socket_options = {}) noexcept
    -> detail::socket_sender<std::optional<received_chunk>>;
[[nodiscard]] auto next(accept_stream const &, socket_options = {}) noexcept
    -> detail::socket_sender<std::optional<accepted_socket>>;
[[nodiscard]] auto close(receive_stream const &) noexcept
    -> detail::socket_sender<void, false>;
[[nodiscard]] auto close(accept_stream const &) noexcept
    -> detail::socket_sender<void, false>;

} // namespace sched_flow::net

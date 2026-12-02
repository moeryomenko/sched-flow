#pragma once

#include <sched-flow/io.hpp>
#include <sched-flow/net.hpp>
#include <sched-flow/stop_token.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace sched_flow::transport {

enum class errc : std::uint8_t {
  invalid_configuration,
  unsupported,
  no_eligible_candidate,
  resolution_failed,
  socket_failed,
  authentication_failed,
  tls_failed,
  stopped,
  expired,
  busy,
  closed,
  invalid_buffer,
  framing_error,
  limit_exceeded,
  replay_forbidden,
  resource_exhausted,
};

struct error {
  errc code;
  std::size_t confirmed_bytes{};
  io::effect_state effects{io::effect_state::none};
};

template <class T> using result = std::expected<T, error>;
// Empty means pending, not EOF. A terminal result is delivered once.
template <class T> using progress = result<std::optional<T>>;

enum class preference : std::uint8_t {
  require,
  prefer,
  no_preference,
  avoid,
  prohibit,
};

struct property {
  std::string name;
  preference level{preference::no_preference};
};

enum class security_mode : std::uint8_t { authenticated_tls, plaintext };

struct security_options {
  security_mode mode{security_mode::authenticated_tls};
  std::string trust_file;
  std::string certificate_file;
  std::string private_key_file;
  std::string peer_identity;
};

struct host_service {
  std::string host;
  std::uint16_t port{};
};

struct endpoint_selector {
  std::variant<net::endpoint, host_service> remote;
  std::string interface;
};

inline constexpr std::size_t max_fragments = 64;

struct message_limits {
  std::size_t max_message_bytes{std::size_t{64} * 1024};
  std::size_t max_frame_bytes{std::size_t{16} * 1024};
  std::size_t max_queued_bytes{std::size_t{64} * 1024};
  std::size_t max_message_fragments{16};
};

struct race_limits {
  std::size_t max_candidates{16};
  std::size_t max_attempts{16};
  std::size_t max_concurrent{4};
  std::chrono::milliseconds timeout{10000};
};

struct operation_options {
  std::chrono::steady_clock::time_point deadline{
      std::chrono::steady_clock::time_point::max()};
  inplace_stop_token stop{};
};

struct preconnection_config {
  std::vector<endpoint_selector> remotes;
  security_options security;
  std::vector<property> properties;
  race_limits race;
  message_limits messages;
  std::optional<net::endpoint> nameserver;
};

struct capabilities {
  bool authenticated_tls;
  bool plaintext;
  bool early_data;
  bool rendezvous;
};

[[nodiscard]] auto query_capabilities() noexcept -> capabilities;
[[nodiscard]] auto rendezvous() noexcept -> result<void>;

struct property_result {
  property requested;
  // Empty only for an unrecognized optional property.
  std::optional<bool> effective;
};

struct connection_properties {
  net::endpoint peer;
  std::string interface;
  security_mode security;
  std::string tls_version;
  std::string cipher;
  std::vector<property_result> requested;
};

struct fragment {
  std::size_t offset{};
  std::size_t bytes{};
};

struct message {
  memory::const_buffer_lease buffer{};
  std::uint64_t id{};
  std::array<fragment, max_fragments> fragments{};
  std::size_t fragment_count{};
  io::end_condition end{io::end_condition::none};
};

struct send_options {
  operation_options operation;
  bool early_data{};
  bool permit_replay{};
  bool application_allows_replay{};
};

namespace detail {
struct connection_state;
struct resolution_state;
struct establishment_state;
struct listener_state;
struct plan;
} // namespace detail

// Each object and its operations are single-owner (no concurrent calls).
// Polls never wait for network readiness. See docs/api/transport.md.
class connection {
public:
  connection(connection &&) noexcept;
  auto operator=(connection &&) noexcept -> connection &;
  ~connection();

  [[nodiscard]] auto properties() const & noexcept
      -> connection_properties const &;
  auto properties() const && -> connection_properties const & = delete;

  [[nodiscard]] auto begin_next(memory::buffer_lease,
                                operation_options = {}) noexcept
      -> result<void>;
  [[nodiscard]] auto next() noexcept -> progress<message>;
  [[nodiscard]] auto begin_send(memory::const_buffer_lease,
                                send_options = {}) noexcept -> result<void>;
  [[nodiscard]] auto send() noexcept -> progress<std::size_t>;
  [[nodiscard]] auto begin_shutdown_send(operation_options = {}) noexcept
      -> result<void>;
  [[nodiscard]] auto shutdown_send() noexcept -> progress<io::end_condition>;

private:
  friend class establishment;
  explicit connection(std::unique_ptr<detail::connection_state>) noexcept;
  std::unique_ptr<detail::connection_state> state_;
};

class resolution {
public:
  resolution(resolution &&) noexcept;
  auto operator=(resolution &&) noexcept -> resolution &;
  ~resolution();
  [[nodiscard]] auto poll() noexcept -> progress<std::vector<net::endpoint>>;

private:
  friend class preconnection;
  explicit resolution(std::unique_ptr<detail::resolution_state>) noexcept;
  std::unique_ptr<detail::resolution_state> state_;
};

class establishment {
public:
  establishment(establishment &&) noexcept;
  auto operator=(establishment &&) noexcept -> establishment &;
  ~establishment();
  [[nodiscard]] auto poll() noexcept -> progress<connection>;

private:
  friend class preconnection;
  friend class listener;
  explicit establishment(std::unique_ptr<detail::establishment_state>) noexcept;
  std::unique_ptr<detail::establishment_state> state_;
};

class preconnection {
public:
  [[nodiscard]] static auto make(preconnection_config) noexcept
      -> result<preconnection>;
  [[nodiscard]] auto resolve(operation_options = {}) const noexcept
      -> result<resolution>;
  [[nodiscard]] auto initiate(operation_options = {}) const noexcept
      -> result<establishment>;

private:
  explicit preconnection(std::shared_ptr<detail::plan const>) noexcept;
  std::shared_ptr<detail::plan const> plan_;
};

struct listener_config {
  net::endpoint local;
  security_options security;
  message_limits messages;
  int backlog{16};
};

class listener {
public:
  listener(listener &&) noexcept = default;
  auto operator=(listener &&) noexcept -> listener & = default;
  ~listener();
  [[nodiscard]] static auto listen(listener_config) noexcept
      -> result<listener>;
  [[nodiscard]] auto local_endpoint() const noexcept -> result<net::endpoint>;
  [[nodiscard]] auto accept(operation_options = {}) noexcept
      -> result<establishment>;

private:
  explicit listener(std::shared_ptr<detail::listener_state>) noexcept;
  std::shared_ptr<detail::listener_state> state_;
};

} // namespace sched_flow::transport

#pragma once

#include "native_endpoint.hpp"

#include <sched-flow/transport.hpp>

#include <openssl/ssl.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace sched_flow::transport::detail {

auto fail(errc code) noexcept -> std::unexpected<error>;
auto interruption(operation_options const &) noexcept -> std::optional<errc>;
auto valid_security(security_options const &) noexcept -> bool;
auto valid_messages(message_limits const &) noexcept -> bool;
auto numeric_identity(net::endpoint const &) -> std::string;
auto dns_identity(std::string const &) noexcept -> bool;

class socket {
public:
  socket() noexcept = default;
  explicit socket(int fd) noexcept : fd_(fd) {}
  socket(socket &&other) noexcept;
  auto operator=(socket &&other) noexcept -> socket &;
  ~socket();
  [[nodiscard]] auto get() const noexcept -> int { return fd_; }
  [[nodiscard]] explicit operator bool() const noexcept { return fd_ >= 0; }
  void reset() noexcept;

private:
  int fd_{-1};
};

using context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using engine = std::unique_ptr<SSL, decltype(&SSL_free)>;

auto make_context(security_options const &, bool server) noexcept
    -> result<context>;

enum class io_status : std::uint8_t { ready, pending, end, failed };

struct io_step {
  io_status status;
  std::size_t count{};
};

// SSL's socket BIO borrows fd. The address and lifetime of fd remain stable.
struct channel {
  socket fd;
  std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)> method{nullptr,
                                                               BIO_meth_free};
  engine tls{nullptr, SSL_free};
  bool connecting{};

  auto enable_tls(context const &, std::string const &identity,
                  bool server) noexcept -> result<void>;
  auto handshake() noexcept -> result<bool>;
  auto read(std::span<std::byte>) noexcept -> io_step;
  auto write(std::span<std::byte const>) noexcept -> io_step;
  auto shutdown_send() noexcept -> io_step;
  void reset() noexcept;
};

struct connection_state {
  enum class action : std::uint8_t { idle, read, write, shutdown };

  channel wire;
  connection_properties selected;
  message_limits limits;
  action active{action::idle};
  operation_options options;
  bool read_ended{};
  bool write_ended{};
  bool write_attempted{};
  std::uint64_t last_message_id{};
  memory::buffer_lease input;
  memory::const_buffer_lease output;
  message incoming;
  std::array<std::byte, 4> header{};
  std::size_t header_used{};
  std::size_t frame_size{};
  std::size_t frame_used{};
  std::size_t total{};
  bool more{};

  void begin(action, operation_options) noexcept;
  void clear() noexcept;
  auto abort(errc) noexcept -> std::unexpected<error>;
};

} // namespace sched_flow::transport::detail

#pragma once

#include <sched-flow/net.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <sys/socket.h>

namespace sched_flow::io::linux_native {

struct native_endpoint {
  sockaddr_storage storage{};
  socklen_t size{};

  [[nodiscard]] auto bytes() const noexcept -> std::span<std::byte const> {
    return std::as_bytes(std::span{&storage, 1}).first(size);
  }
};

enum class native_endpoint_error : std::uint8_t {
  invalid_length,
  unsupported_family,
  unsupported_flow_info,
};

[[nodiscard]] auto encode_endpoint(net::endpoint const &value) noexcept
    -> native_endpoint;
[[nodiscard]] auto decode_endpoint(std::span<std::byte const> bytes) noexcept
    -> std::expected<net::endpoint, native_endpoint_error>;

} // namespace sched_flow::io::linux_native

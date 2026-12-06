#include "native_endpoint.hpp"

#include <arpa/inet.h>
#include <cstddef>
#include <cstring>
#include <netinet/in.h>

namespace sched_flow::io::linux_native {

auto encode_endpoint(net::endpoint const &value) noexcept -> native_endpoint {
  native_endpoint result;
  if (auto const *ipv4 = value.ipv4()) {
    sockaddr_in native{};
    native.sin_family = AF_INET;
    native.sin_port = htons(value.port());
    std::memcpy(&native.sin_addr.s_addr, ipv4->octets.data(),
                ipv4->octets.size());

    result.size = sizeof(native);

    std::memcpy(&result.storage, &native, sizeof(native));
  } else {
    auto const &ipv6 = *value.ipv6();

    sockaddr_in6 native{};
    native.sin6_family = AF_INET6;
    native.sin6_port = htons(value.port());
    native.sin6_scope_id = ipv6.scope_id;
    std::memcpy(native.sin6_addr.s6_addr, ipv6.octets.data(),
                ipv6.octets.size());
    result.size = sizeof(native);

    std::memcpy(&result.storage, &native, sizeof(native));
  }
  return result;
}

auto decode_endpoint(std::span<std::byte const> bytes) noexcept
    -> std::expected<net::endpoint, native_endpoint_error> {
  constexpr auto offset = offsetof(sockaddr, sa_family);
  static_assert(offsetof(sockaddr_in, sin_family) == offset);
  static_assert(offsetof(sockaddr_in6, sin6_family) == offset);
  sa_family_t family{};

  if (bytes.size() < offset + sizeof(family)) {
    return std::unexpected(native_endpoint_error::invalid_length);
  }

  std::memcpy(&family, bytes.data() + offset, sizeof(family));
  if (family == AF_INET) {
    sockaddr_in native{};

    if (bytes.size() != sizeof(native)) {
      return std::unexpected(native_endpoint_error::invalid_length);
    }

    std::memcpy(&native, bytes.data(), sizeof(native));

    net::ipv4_address address;

    std::memcpy(address.octets.data(), &native.sin_addr.s_addr,
                address.octets.size());
    return net::endpoint{address, ntohs(native.sin_port)};
  }
  if (family == AF_INET6) {
    sockaddr_in6 native{};

    if (bytes.size() != sizeof(native)) {
      return std::unexpected(native_endpoint_error::invalid_length);
    }

    std::memcpy(&native, bytes.data(), sizeof(native));

    if (native.sin6_flowinfo != 0) {
      return std::unexpected(native_endpoint_error::unsupported_flow_info);
    }

    net::ipv6_address address;

    address.scope_id = native.sin6_scope_id;
    std::memcpy(address.octets.data(), native.sin6_addr.s6_addr,
                address.octets.size());
    return net::endpoint{address, ntohs(native.sin6_port)};
  }
  return std::unexpected(native_endpoint_error::unsupported_family);
}

} // namespace sched_flow::io::linux_native

#include "native_endpoint.hpp"

#include <sched-flow/net.hpp>

#include <arpa/inet.h>
#include <array>
#include <cstddef>
#include <cstring>
#include <netinet/in.h>
#include <span>
#include <sys/socket.h>

namespace {
namespace net = sched_flow::net;
namespace native = sched_flow::io::linux_native;

auto verify_ipv4() -> bool {
  auto const endpoint = net::parse_endpoint("192.0.2.128:4951");
  if (!endpoint) {
    return false;
  }

  auto const encoded = native::encode_endpoint(*endpoint);

  if (encoded.size != sizeof(sockaddr_in)) {
    return false;
  }

  sockaddr_in address{};
  std::memcpy(&address, encoded.bytes().data(), sizeof(address));
  auto const bytes = std::as_bytes(std::span{&address, 1});
  return address.sin_family == AF_INET && address.sin_port == htons(4951) &&
         address.sin_addr.s_addr == htonl(0xc0000280U) &&
         native::decode_endpoint(bytes) == *endpoint;
}

auto verify_ipv6() -> bool {
  sockaddr_in6 address{};
  address.sin6_family = AF_INET6;
  address.sin6_port = htons(65535);
  address.sin6_scope_id = 0xffeeddccU;
  address.sin6_addr.s6_addr[0] = 0xfeU;
  address.sin6_addr.s6_addr[1] = 0x80U;
  address.sin6_addr.s6_addr[15] = 0x42U;
  auto const bytes = std::as_bytes(std::span{&address, 1});
  // The decoder must also accept byte storage without a native alignment
  // promise.
  alignas(sockaddr_in6) std::array<std::byte, sizeof(address) + 1> raw{};
  auto const misaligned = std::span{raw}.subspan(1);
  std::memcpy(misaligned.data(), bytes.data(), bytes.size());
  auto const decoded = native::decode_endpoint(misaligned);

  auto const expected = net::parse_endpoint("[fe80::42%4293844428]:65535");
  if (!decoded || !expected || *decoded != *expected) {
    return false;
  }

  auto const encoded = native::encode_endpoint(*decoded);

  sockaddr_in6 round_trip{};

  if (encoded.size != sizeof(round_trip)) {
    return false;
  }

  std::memcpy(&round_trip, encoded.bytes().data(), sizeof(round_trip));

  return round_trip.sin6_family == address.sin6_family &&
         round_trip.sin6_port == address.sin6_port &&
         round_trip.sin6_scope_id == address.sin6_scope_id &&
         round_trip.sin6_flowinfo == 0 &&
         std::memcmp(&round_trip.sin6_addr, &address.sin6_addr,
                     sizeof(address.sin6_addr)) == 0;
}

auto reject_malformed() -> bool {
  sockaddr_in6 address{};
  address.sin6_family = AF_INET6;
  auto const bytes = std::as_bytes(std::span{&address, 1});
  for (std::size_t length = 0; length < bytes.size(); ++length) {
    if (native::decode_endpoint(bytes.first(length)) !=
        std::unexpected(native::native_endpoint_error::invalid_length)) {
      return false;
    }
  }
  address.sin6_family = AF_INET;
  if (native::decode_endpoint(bytes) !=
      std::unexpected(native::native_endpoint_error::invalid_length)) {
    return false;
  }
  address.sin6_family = AF_UNIX;
  if (native::decode_endpoint(bytes) !=
      std::unexpected(native::native_endpoint_error::unsupported_family)) {
    return false;
  }
  address.sin6_family = AF_INET6;
  address.sin6_flowinfo = htonl(1);
  if (native::decode_endpoint(bytes) !=
      std::unexpected(native::native_endpoint_error::unsupported_flow_info)) {
    return false;
  }

  sockaddr_storage storage{};
  std::memcpy(&storage, &address, sizeof(address));

  return native::decode_endpoint(std::as_bytes(std::span{&storage, 1})) ==
         std::unexpected(native::native_endpoint_error::invalid_length);
}
} // namespace

int main() {
  if (!verify_ipv4()) {
    return 1;
  }

  if (!verify_ipv6()) {
    return 2;
  }

  return reject_malformed() ? 0 : 3;
}

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <variant>

namespace sched_flow::net {

struct ipv4_address {
  std::array<std::uint8_t, 4> octets{};

  friend auto operator==(ipv4_address const &, ipv4_address const &)
      -> bool = default;
};

struct ipv6_address {
  std::array<std::uint8_t, 16> octets{};
  std::uint32_t scope_id{};

  friend auto operator==(ipv6_address const &, ipv6_address const &)
      -> bool = default;
};

class endpoint {
public:
  constexpr endpoint() noexcept = default;
  constexpr endpoint(ipv4_address address, std::uint16_t port) noexcept
      : address_(address), port_(port) {}
  constexpr endpoint(ipv6_address address, std::uint16_t port) noexcept
      : address_(address), port_(port) {}

  [[nodiscard]] constexpr auto ipv4() const & noexcept -> ipv4_address const * {
    return std::get_if<ipv4_address>(&address_);
  }
  auto ipv4() const && -> ipv4_address const * = delete;
  [[nodiscard]] constexpr auto ipv6() const & noexcept -> ipv6_address const * {
    return std::get_if<ipv6_address>(&address_);
  }
  auto ipv6() const && -> ipv6_address const * = delete;
  [[nodiscard]] constexpr auto port() const noexcept -> std::uint16_t {
    return port_;
  }

  friend auto operator==(endpoint const &, endpoint const &) -> bool = default;

private:
  std::variant<ipv4_address, ipv6_address> address_{};
  std::uint16_t port_{};
};

struct endpoint_hash {
  [[nodiscard]] auto operator()(endpoint const &value) const noexcept
      -> std::size_t;
};

struct datagram_result {
  std::uint64_t copied_bytes{};
  std::optional<std::uint64_t> original_bytes;
  endpoint peer{};
  bool truncated{};
};

enum class endpoint_error : std::uint8_t { invalid_text, short_output };

// 39 address characters, two brackets, '%' + 10 scope digits, ':' + 5 port
// digits.
inline constexpr std::size_t max_endpoint_text_size = 58;

[[nodiscard]] auto parse_endpoint(std::string_view text) noexcept
    -> std::expected<endpoint, endpoint_error>;

[[nodiscard]] auto format_endpoint(endpoint const &value,
                                   std::span<char> output) noexcept
    -> std::expected<std::string_view, endpoint_error>;

} // namespace sched_flow::net

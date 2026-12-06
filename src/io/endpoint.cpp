#include <sched-flow/net.hpp>

#include <algorithm>
#include <charconv>
#include <initializer_list>
#include <optional>
#include <system_error>

namespace sched_flow::net {
namespace {

auto parse_number(std::string_view text, auto &value, int base = 10) noexcept
    -> bool {
  if (text.empty()) {
    return false;
  }

  auto const *first = text.data();
  auto const *last = first + text.size();
  auto const result = std::from_chars(first, last, value, base);

  return result.ec == std::errc{} && result.ptr == last;
}

auto parse_ipv4(std::string_view text, ipv4_address &address) noexcept -> bool {
  for (std::size_t i = 0; i < address.octets.size(); ++i) {
    auto const dot = text.find('.');

    auto const field = text.substr(0, dot);
    if ((dot == text.npos) != (i == address.octets.size() - 1) ||
        (field.size() > 1 && field.front() == '0') ||
        !parse_number(field, address.octets[i])) {
      return false;
    }
    if (dot != text.npos) {
      text.remove_prefix(dot + 1);
    }
  }

  return true;
}

using ipv6_words = std::array<std::uint16_t, 8>;

auto ipv6_word(std::uint8_t high, std::uint8_t low) noexcept -> std::uint16_t {
  return static_cast<std::uint16_t>((static_cast<unsigned>(high) << 8U) | low);
}

auto parse_ipv6_side(std::string_view text, bool allow_ipv4,
                     std::span<std::uint16_t> output) noexcept
    -> std::optional<std::size_t> {
  if (!text.empty() && text.back() == ':') {
    return std::nullopt;
  }

  std::size_t count = 0;
  while (!text.empty() && count < output.size()) {
    auto const colon = text.find(':');

    auto const field = text.substr(0, colon);
    if (field.find('.') != text.npos) {
      ipv4_address tail;
      if (!allow_ipv4 || colon != text.npos || output.size() - count < 2 ||
          !parse_ipv4(field, tail)) {
        return std::nullopt;
      }

      output[count] = ipv6_word(tail.octets[0], tail.octets[1]);
      output[count + 1] = ipv6_word(tail.octets[2], tail.octets[3]);

      return count + 2;
    }
    if (field.size() > 4 || !parse_number(field, output[count], 16)) {
      return std::nullopt;
    }

    ++count;
    if (colon == text.npos) {
      return count;
    }

    text.remove_prefix(colon + 1);
  }
  if (!text.empty()) {
    return std::nullopt;
  }

  return count;
}

auto parse_ipv6(std::string_view text, ipv6_address &address) noexcept -> bool {
  auto const percent = text.find('%');
  if (percent != text.npos) {
    if (!parse_number(text.substr(percent + 1), address.scope_id)) {
      return false;
    }

    text = text.substr(0, percent);
  }

  ipv6_words words{};

  auto const gap = text.find("::");

  auto const head =
      parse_ipv6_side(text.substr(0, gap), gap == text.npos, words);
  if (!head) {
    return false;
  }
  if (gap == text.npos) {
    if (*head != words.size()) {
      return false;
    }
  } else {
    ipv6_words tail{};

    auto const count = parse_ipv6_side(text.substr(gap + 2), true, tail);
    if (!count || *head + *count >= words.size()) {
      return false;
    }

    std::ranges::copy_backward(std::span{tail}.first(*count), words.end());
  }

  for (std::size_t i = 0; i < words.size(); ++i) {
    address.octets[2 * i] = static_cast<std::uint8_t>(words[i] >> 8U);
    address.octets[2 * i + 1] = static_cast<std::uint8_t>(words[i]);
  }

  return true;
}

void format_ipv4(std::span<std::uint8_t const, 4> octets, char *&out,
                 char *last) noexcept {
  for (auto octet : octets.first<3>()) {
    out = std::to_chars(out, last, octet).ptr;
    *out++ = '.';
  }

  out = std::to_chars(out, last, octets.back()).ptr;
}

void format_ipv6(ipv6_address const &address, char *&out, char *last) noexcept {
  ipv6_words words{};
  for (std::size_t i = 0; i < words.size(); ++i) {
    words[i] = ipv6_word(address.octets[2 * i], address.octets[2 * i + 1]);
  }
  if (std::ranges::all_of(std::span{words}.first<5>(),
                          [](auto word) { return word == 0; }) &&
      words[5] == 0xffffU) {
    out = std::ranges::copy(std::string_view{"::ffff:"}, out).out;

    format_ipv4(std::span{address.octets}.last<4>(), out, last);

    return;
  }

  std::size_t gap_start = 0;

  std::size_t gap_size = 0;

  std::size_t run_size = 0;
  for (std::size_t i = 0; i < words.size(); ++i) {
    run_size = words[i] == 0 ? run_size + 1 : 0;
    if (run_size >= 2 && run_size > gap_size) {
      gap_size = run_size;
      gap_start = i + 1 - run_size;
    }
  }
  for (std::size_t i = 0; i < words.size();) {
    if (gap_size != 0 && i == gap_start) {
      *out++ = ':';
      *out++ = ':';
      i += gap_size;
    } else {
      if (i != 0 && (gap_size == 0 || i != gap_start + gap_size)) {
        *out++ = ':';
      }

      out = std::to_chars(out, last, words[i], 16).ptr;
      ++i;
    }
  }
}

} // namespace

auto parse_endpoint(std::string_view text) noexcept
    -> std::expected<endpoint, endpoint_error> {
  std::uint16_t port{};

  if (text.starts_with('[')) {
    auto const bracket = text.find(']');

    ipv6_address address;
    if (bracket != text.npos && text.substr(bracket).starts_with("]:") &&
        parse_ipv6(text.substr(1, bracket - 1), address) &&
        parse_number(text.substr(bracket + 2), port)) {
      return endpoint{address, port};
    }
  } else {
    auto const colon = text.find(':');

    ipv4_address address;
    if (colon != text.npos && parse_ipv4(text.substr(0, colon), address) &&
        parse_number(text.substr(colon + 1), port)) {
      return endpoint{address, port};
    }
  }

  return std::unexpected(endpoint_error::invalid_text);
}

auto format_endpoint(endpoint const &value, std::span<char> output) noexcept
    -> std::expected<std::string_view, endpoint_error> {
  std::array<char, max_endpoint_text_size> text{};

  auto *out = text.data();

  auto *last = out + text.size();
  if (auto const *ipv4 = value.ipv4()) {
    format_ipv4(ipv4->octets, out, last);
  } else {
    auto const &ipv6 = *value.ipv6();

    *out++ = '[';

    format_ipv6(ipv6, out, last);
    if (ipv6.scope_id != 0) {
      *out++ = '%';
      out = std::to_chars(out, last, ipv6.scope_id).ptr;
    }

    *out++ = ']';
  }

  *out++ = ':';
  out = std::to_chars(out, last, value.port()).ptr;

  auto const length = static_cast<std::size_t>(out - text.data());
  if (output.size() < length) {
    return std::unexpected(endpoint_error::short_output);
  }

  std::ranges::copy(std::span{text}.first(length), output.begin());

  return std::string_view{output.data(), length};
}

auto endpoint_hash::operator()(endpoint const &value) const noexcept
    -> std::size_t {
  std::uint64_t hash = 14695981039346656037ULL;

  auto append = [&hash](std::uint8_t octet) {
    hash = (hash ^ octet) * 1099511628211ULL;
  };
  if (auto const *ipv4 = value.ipv4()) {
    append(4);
    std::ranges::for_each(ipv4->octets, append);
  } else {
    auto const &ipv6 = *value.ipv6();

    append(6);

    std::ranges::for_each(ipv6.octets, append);
    for (unsigned shift : {24U, 16U, 8U, 0U}) {
      append(static_cast<std::uint8_t>(ipv6.scope_id >> shift));
    }
  }

  append(static_cast<std::uint8_t>(value.port() >> 8U));
  append(static_cast<std::uint8_t>(value.port()));

  return static_cast<std::size_t>(hash);
}

} // namespace sched_flow::net

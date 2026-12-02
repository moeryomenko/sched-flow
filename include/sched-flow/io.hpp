#pragma once

#include <sched-flow/memory.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <system_error>

namespace sched_flow::io {

using const_buffer = std::span<std::byte const>;
using mutable_buffer = std::span<std::byte>;

enum class effect_state : std::uint8_t { none, confirmed_prefix, unknown };
enum class stop_reason : std::uint8_t { none, requested, deadline, shutdown };
enum class end_condition : std::uint8_t { none, end_of_stream };

enum class file_errc : std::uint8_t {
  unexpected_eof = 1,
  no_progress,
  unaligned_direct_suffix,
};

[[nodiscard]] auto make_error_code(file_errc error) noexcept -> std::error_code;

struct request_identity {
  std::uint64_t context_generation{};
  std::uint32_t owner_index{};
  std::uint64_t logical_id{};
  std::uint64_t native_id{};

  [[nodiscard]] constexpr auto valid() const noexcept -> bool {
    return context_generation != 0 && logical_id != 0;
  }
  friend auto operator==(request_identity const &, request_identity const &)
      -> bool = default;
};

struct resource_identity {
  std::uint64_t context_generation{};
  std::uint32_t owner_index{};
  std::uint64_t resource_id{};
  std::uint64_t resource_generation{};

  [[nodiscard]] constexpr auto valid() const noexcept -> bool {
    return context_generation != 0 && resource_id != 0 &&
           resource_generation != 0;
  }
  friend auto operator==(resource_identity const &, resource_identity const &)
      -> bool = default;
};

enum class operation_kind : std::uint8_t {
  open,
  close,
  read,
  write,
  sync_data,
  sync_all,
  connect,
  accept,
  receive,
  send,
  receive_datagram,
  send_datagram,
  shutdown_send,
  provider_management,
};

struct io_error {
  std::error_code code{};
  operation_kind operation{};
  request_identity identity{};
  std::uint64_t confirmed_bytes{};
  effect_state effects{effect_state::unknown};
  stop_reason stop{};
};

struct transfer_result {
  std::uint64_t bytes{};
  end_condition end{};
};

[[nodiscard]] auto slice_buffer(memory::buffer_lease const &buffer,
                                std::uint64_t offset, std::uint64_t bytes,
                                memory::access_mode mode) noexcept
    -> std::expected<memory::buffer_lease, memory::memory_error>;

struct owned_read_result {
  memory::buffer_lease buffer;
  std::uint64_t offset{};
  std::uint64_t bytes{};
  end_condition end{};

  [[nodiscard]] static auto
  make(memory::buffer_lease buffer, std::uint64_t offset, std::uint64_t bytes,
       end_condition end = end_condition::none) noexcept
      -> std::expected<owned_read_result, memory::memory_error>;

  [[nodiscard]] auto view() const & noexcept
      -> std::expected<const_buffer, memory::memory_error>;
  auto
  view() const && -> std::expected<const_buffer, memory::memory_error> = delete;
};

} // namespace sched_flow::io

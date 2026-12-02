#pragma once

#include "commands.hpp"

namespace sched_flow::io::uring {

class ring_owner;

// Private A4 profile, bound to the disposable QEMU namespace supplied by
// the DEVICE fixture. Ordinary and development startup never open it.
namespace discard_fixture {
inline constexpr char node[] = "/dev/nvme0n1";
inline constexpr char serial[] = "SCHEDFLOW-DEVICE-A4";
inline constexpr std::uint64_t capacity = std::uint64_t{128} * 1024 * 1024;
inline constexpr std::uint64_t alignment = 4096;
inline constexpr device_range window{std::uint64_t{4} * 1024 * 1024, alignment};
} // namespace discard_fixture

// Disjoint from wake, registration, client and native service identities.
inline constexpr std::uint64_t device_id_bit = std::uint64_t{1} << 60U;

class block_discard_provider final : public device_command_provider {
  friend class ring_owner;

  explicit block_discard_provider(ring_owner &owner) noexcept : owner_(owner) {}
  ~block_discard_provider() override;
  block_discard_provider(block_discard_provider const &) = delete;
  block_discard_provider &operator=(block_discard_provider const &) = delete;

  [[nodiscard]] int open(resource_identity target) noexcept;
  void close() noexcept;
  [[nodiscard]] std::error_code
  submit(device_submission const &) noexcept override;
  [[nodiscard]] std::optional<device_event> poll() noexcept override;
  void complete(std::uint64_t identity, unsigned flags, int result) noexcept;

  ring_owner &owner_;
  resource_identity target_{};
  int fd_ = -1;
  std::uint64_t sequence_{};
  std::optional<device_result> result_;
  bool release_ready_ = false;
};

} // namespace sched_flow::io::uring

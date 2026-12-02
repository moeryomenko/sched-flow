#pragma once

#include "commands.hpp"

namespace sched_flow::io::uring {

class ring_owner;

// Private provisioning handle. Opens only the path expressly selected by
// the caller, with a Linux exclusive block claim. Authorize only after
// validating this open target. descriptor() borrows the fd for inspection;
// the caller must not close it or change its status flags.
class exclusive_block_target {
public:
  [[nodiscard]] static auto open(char const *path) noexcept
      -> std::expected<exclusive_block_target, int>;
  exclusive_block_target(exclusive_block_target &&other) noexcept;
  exclusive_block_target &operator=(exclusive_block_target &&) = delete;
  ~exclusive_block_target();

  [[nodiscard]] int descriptor() const noexcept { return fd_; }

private:
  explicit exclusive_block_target(int fd) noexcept : fd_(fd) {}
  int fd_;
};

// Disjoint from wake, registration, client and native service identities.
inline constexpr std::uint64_t device_id_bit = std::uint64_t{1} << 60U;

class block_discard_provider final : public device_command_provider {
  friend class ring_owner;

  explicit block_discard_provider(ring_owner &owner) noexcept : owner_(owner) {}
  ~block_discard_provider() override;
  block_discard_provider(block_discard_provider const &) = delete;
  block_discard_provider &operator=(block_discard_provider const &) = delete;

  [[nodiscard]] int bind(exclusive_block_target const &,
                         device_authorization grant) noexcept;
  void close() noexcept;
  [[nodiscard]] std::error_code
  submit(device_submission const &) noexcept override;
  [[nodiscard]] std::optional<device_event> poll() noexcept override;
  void complete(std::uint64_t identity, unsigned flags, int result) noexcept;

  ring_owner &owner_;
  device_authorization grant_{};
  std::uint64_t granularity_{};
  std::uint64_t alignment_offset_{};
  std::uint64_t max_bytes_{};
  int fd_ = -1;
  std::uint64_t sequence_{};
  std::optional<device_result> result_;
  bool release_ready_ = false;
};

} // namespace sched_flow::io::uring

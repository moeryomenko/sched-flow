#pragma once

#include <sched-flow/linux_uring.hpp>

#include <liburing.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <system_error>
#include <thread>
#include <vector>

namespace sched_flow::io::uring {

class native_resource;
class native_service;
class ring_owner;

using fixed_config = linux_uring::fixed_registration_config;
using fixed_file = linux_uring::fixed_file_registration;
using fixed_buffer = linux_uring::fixed_buffer_registration;

inline constexpr std::uint64_t registration_id_bit = std::uint64_t{1} << 61U;

enum class registration_shutdown : std::uint8_t { complete, draining };

class registration_table {
public:
  explicit registration_table(io_uring &ring, fixed_config config,
                              unsigned direct_files = 0) noexcept;
  ~registration_table();
  registration_table(registration_table const &) = delete;
  registration_table &operator=(registration_table const &) = delete;

  // Owner-only maintenance between turns. Update/remove take a live token.
  // The token grants neither descriptor ownership nor access to bytes.
  [[nodiscard]] std::expected<fixed_file, std::error_code>
  register_file(unsigned index, native_resource &resource) noexcept;
  [[nodiscard]] std::expected<fixed_file, std::error_code>
  update_file(fixed_file old, native_resource &replacement) noexcept;
  [[nodiscard]] std::expected<void, std::error_code>
  remove_file(fixed_file file) noexcept;

  [[nodiscard]] std::expected<fixed_buffer, std::error_code>
  register_buffer(unsigned index, memory::buffer_lease const &region) noexcept;
  [[nodiscard]] std::expected<fixed_buffer, std::error_code>
  update_buffer(fixed_buffer old, memory::buffer_lease const &region) noexcept;
  [[nodiscard]] std::expected<void, std::error_code>
  remove_buffer(fixed_buffer buffer) noexcept;
  [[nodiscard]] std::expected<fixed_buffer, std::error_code>
  cloned_buffer(unsigned index) const noexcept;

  // Owner port lifecycle. Shutdown starts only after native services quiesce.
  [[nodiscard]] int initialize(bool clone_destination = false) noexcept;
  [[nodiscard]] std::expected<unsigned, std::error_code>
  clone_source_count() const noexcept;
  [[nodiscard]] int clone_buffers_from(registration_table &source) noexcept;
  void seal() noexcept { sealed_ = true; }
  [[nodiscard]] bool draining() const noexcept { return pending_ != 0; }
  [[nodiscard]] registration_shutdown shutdown() noexcept;
  void complete(std::uint64_t tag, unsigned flags, int result) noexcept;

private:
  friend class native_service;
  friend class ring_owner;

  struct file_slot {
    native_resource *live{};
    native_resource *retiring{};
    std::uint64_t retired_generation{};
    std::uint64_t quarantined_generation{};
  };
  struct buffer_slot {
    memory::buffer_lease live, retiring;
    std::uint64_t generation{}, retired_generation{};
    unsigned active{};
  };
  // Embedded in each bounded native operation record. Paired tables share
  // the head and are both driven by the same thread.
  struct buffer_access {
    buffer_access *next{};
    std::span<std::byte const> bytes;
    bool writes{};
  };
  struct buffer_accesses {
    buffer_access *head{};
  };
  enum class file_close : std::uint8_t { ready, waiting, progressed };

  void check_owner() const noexcept;
  void abandon_startup() noexcept;

  [[nodiscard]] bool eligible(native_resource const &resource) const noexcept;
  [[nodiscard]] file_slot *find(fixed_file key) noexcept;
  [[nodiscard]] buffer_slot *find(fixed_buffer key) noexcept;
  [[nodiscard]] std::expected<fixed_file, std::error_code>
  install_file(unsigned index, native_resource &resource) noexcept;
  [[nodiscard]] int retire_file(file_slot &slot) noexcept;
  [[nodiscard]] file_close close_file(native_resource &resource) noexcept;
  [[nodiscard]] std::expected<fixed_buffer, std::error_code>
  change_buffer(unsigned index, memory::buffer_lease const *region) noexcept;
  [[nodiscard]] std::errc validate(fixed_buffer key,
                                   memory::buffer_lease const &access,
                                   bool write_to_memory) noexcept;
  [[nodiscard]] bool acquire(fixed_buffer buffer, buffer_access &access,
                             std::span<std::byte const> bytes,
                             bool writes) noexcept;
  void release(fixed_buffer buffer, buffer_access &access) noexcept;

  io_uring &ring_;
  const fixed_config config_;
  const unsigned direct_files_;
  const std::thread::id thread_;
  std::vector<file_slot> files_;
  std::vector<buffer_slot> buffers_;
  std::shared_ptr<buffer_accesses> buffer_accesses_;
  unsigned pending_{};
  unsigned shutdown_file_{};
  unsigned shutdown_buffer_{};
  bool cloned_{};
  bool sealed_{};
};

} // namespace sched_flow::io::uring

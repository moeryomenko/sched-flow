#pragma once

#include <sched-flow/files.hpp>

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>

namespace sched_flow::io::linux_uring {

struct hardware_receive_config {
  bool enable = false;
  std::uint32_t interface_index{};
  std::optional<std::uint32_t> receive_queue{};
  std::string_view interface_name{};
  std::string_view nic{};
  std::string_view driver{};
  std::string_view firmware{};
  std::string_view kernel_release{};
  std::string_view kernel_build{};
};

enum class hardware_receive_status : std::uint8_t {
  disabled,
  invalid_configuration,
  interface_unavailable,
  unqualified
};

// Local, read-only preflight. Does not probe devices, retain config or select
// another backend. No receive provider is enabled by this call.
[[nodiscard]] auto
hardware_receive_support(hardware_receive_config const &) noexcept
    -> hardware_receive_status;

struct io_worker_limits {
  unsigned bounded = 0;
  unsigned unbounded = 0;
};

struct minimum_wait_batch {
  unsigned completions = 0;
  std::chrono::microseconds delay{};
};

// Default settings use a normal caller-driven ring.
struct polling_options {
  std::chrono::milliseconds sqpoll_idle{};
  bool iopoll = false;
  minimum_wait_batch minimum_wait{};
  std::optional<io_worker_limits> workers{};
  // Explicitly provision one additional FILE ring and issuer thread. Requires
  // minimum_wait; this mode cannot compose with SQPOLL, IOPOLL or worker
  // limits.
  bool separate_batch_issuer = false;
};

struct polling_capabilities {
  bool sqpoll = false;
  bool iopoll = false;
  minimum_wait_batch minimum_wait{};
  std::optional<io_worker_limits> control_workers{};
  std::optional<io_worker_limits> storage_workers{};
  // Effective separate FILE issuer resources. Zero means no helper.
  unsigned batch_issuer_threads{};
  unsigned batch_sq_entries{};
  unsigned batch_cq_entries{};
  unsigned batch_bridge_entries{}; // Capacity of each direction.
};

struct fixed_registration_config {
  unsigned files{};
  unsigned buffers{};
};

struct fixed_file_registration {
  unsigned index{};
  std::uint64_t generation{};
  friend bool operator==(fixed_file_registration,
                         fixed_file_registration) = default;
};

// A caller-driven Linux owner for regular files. Start, poll, adopt and
// destroy it on the same thread. See docs/api/files.md for lifetime rules.
class file_context {
public:
  file_context(file_context &&) noexcept;
  file_context &operator=(file_context &&) = delete;
  ~file_context();

  // Start after checking live capabilities. The pinned forms additionally
  // require both strings to match the running kernel's uname identity.
  [[nodiscard]] static auto start()
      -> std::expected<file_context, std::error_code>;
  [[nodiscard]] static auto start(std::string_view kernel_release,
                                  std::string_view kernel_build)
      -> std::expected<file_context, std::error_code>;
  // Explicit fixed registration requires live support. Zero counts
  // preserve baseline startup.
  [[nodiscard]] static auto start(fixed_registration_config fixed)
      -> std::expected<file_context, std::error_code>;
  [[nodiscard]] static auto start(std::string_view kernel_release,
                                  std::string_view kernel_build,
                                  fixed_registration_config fixed)
      -> std::expected<file_context, std::error_code>;

  // Start a new owner with a whole-table snapshot of a live FIXED source.
  // Call between polls on the source's owner thread in the same process.
  // One live destination per source; the two contexts can close in either
  // order. Registers no fixed files and grants no access to the bytes.
  [[nodiscard]] static auto start_cloned(file_context &source)
      -> std::expected<file_context, std::error_code>;

  // Omits only the exact kernel identity check. Never certifies a host.
  [[nodiscard]] static auto start_development_probe()
      -> std::expected<file_context, std::error_code>;

  [[nodiscard]] static auto
  start_polling_development_probe(polling_options options)
      -> std::expected<file_context, std::error_code>;

  // Explicit polling probe with an exact pin against the running kernel.
  [[nodiscard]] static auto start_polling_development_probe(
      std::string_view kernel_release, std::string_view kernel_build,
      polling_options options) -> std::expected<file_context, std::error_code>;

  // Explicit FILE polling after checking live capabilities.
  [[nodiscard]] static auto
  start_polling_with_capabilities(polling_options options)
      -> std::expected<file_context, std::error_code>;
  // Also checks the running kernel's identity against the supplied pin.
  [[nodiscard]] static auto start_polling(std::string_view kernel_release,
                                          std::string_view kernel_build,
                                          polling_options options)
      -> std::expected<file_context, std::error_code>;

  // Effective modes and observed io-wq ceilings at startup, if requested.
  [[nodiscard]] auto polling() const noexcept -> polling_capabilities;

  // Success transfers exclusive ownership. A failed result or exception
  // leaves ownership with the caller.
  [[nodiscard]] auto adopt_file(int descriptor)
      -> std::expected<file_handle, io_error>;

  // Owner-only management between polls. Tokens are local to this context.
  [[nodiscard]] auto register_file(unsigned index,
                                   file_handle const &file) noexcept
      -> std::expected<fixed_file_registration, std::error_code>;
  [[nodiscard]] auto update_file(fixed_file_registration old,
                                 file_handle const &replacement) noexcept
      -> std::expected<fixed_file_registration, std::error_code>;
  [[nodiscard]] auto remove_file(fixed_file_registration file) noexcept
      -> std::expected<void, std::error_code>;
  [[nodiscard]] auto
  register_buffer(unsigned index, memory::buffer_lease const &region) noexcept
      -> std::expected<fixed_buffer_registration, std::error_code>;
  [[nodiscard]] auto update_buffer(fixed_buffer_registration old,
                                   memory::buffer_lease const &region) noexcept
      -> std::expected<fixed_buffer_registration, std::error_code>;
  [[nodiscard]] auto remove_buffer(fixed_buffer_registration buffer) noexcept
      -> std::expected<void, std::error_code>;
  // Look up a destination-local token. The cloned table is immutable.
  [[nodiscard]] auto cloned_buffer(unsigned index) const noexcept
      -> std::expected<fixed_buffer_registration, std::error_code>;

  // Process one bounded owner turn without waiting for events.
  void poll() noexcept;

  // Drive one turn and, if idle, wait at most until the supplied deadline.
  // Run another turn to process completions received during the wait.
  void wait_until(std::chrono::steady_clock::time_point deadline) noexcept;

private:
  struct state;
  explicit file_context(std::unique_ptr<state>) noexcept;
  std::unique_ptr<state> state_;
};

// The access lease is independent of registration. A cloned table and its
// paired source reject overlapping fixed I/O when either request writes to
// memory, with a no-effects device_or_resource_busy error until completion.
// The application coordinates other conflicting accesses.
[[nodiscard]] auto
read_fixed_some_at(file_handle const &file, fixed_buffer_registration buffer,
                   memory::buffer_lease access, std::uint64_t offset,
                   file_options options = {}) noexcept
    -> detail::file_sender<transfer_result>;
[[nodiscard]] auto
write_fixed_some_at(file_handle const &file, fixed_buffer_registration buffer,
                    memory::buffer_lease access, std::uint64_t offset,
                    file_options options = {}) noexcept
    -> detail::file_sender<transfer_result>;

} // namespace sched_flow::io::linux_uring

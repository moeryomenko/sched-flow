#pragma once

#include <sched-flow/files.hpp>

#include <expected>
#include <memory>
#include <string_view>
#include <system_error>

namespace sched_flow::io::linux_uring {

// A caller-driven Linux owner for regular files. Start, poll, adopt and
// destroy it on the same thread. See docs/api/files.md for lifetime rules.
class file_context {
public:
  file_context(file_context &&) noexcept;
  file_context &operator=(file_context &&) = delete;
  ~file_context();

  // Both strings must match the provisioned LINUX-URING-7.3 uname identity.
  [[nodiscard]] static auto start(std::string_view kernel_release,
                                  std::string_view kernel_build)
      -> std::expected<file_context, std::error_code>;

  // Omits only the exact kernel identity check. Never certifies a host.
  [[nodiscard]] static auto start_development_probe()
      -> std::expected<file_context, std::error_code>;

  // Success transfers exclusive ownership. A failed result or exception
  // leaves ownership with the caller.
  [[nodiscard]] auto adopt_file(int descriptor)
      -> std::expected<file_handle, io_error>;

  // Process one bounded owner turn without waiting for events.
  void poll() noexcept;

private:
  struct state;
  explicit file_context(std::unique_ptr<state>) noexcept;
  std::unique_ptr<state> state_;
};

} // namespace sched_flow::io::linux_uring

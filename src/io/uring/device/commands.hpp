#pragma once

#include <sched-flow/io.hpp>

#include <cstdint>
#include <expected>
#include <optional>
#include <system_error>
#include <variant>

namespace sched_flow::io::uring {

enum class device_command : std::uint8_t { none, discard };

struct device_range {
  std::uint64_t offset{};
  std::uint64_t bytes{};

  friend bool operator==(device_range const &, device_range const &) = default;
};

struct device_request {
  resource_identity target;
  device_command command = device_command::none;
  device_range range;

  friend bool operator==(device_request const &,
                         device_request const &) = default;
};

// Issued by trusted provisioning for one stable resource generation and
// command. The half-open byte window must be nonempty and aligned.
struct device_authorization {
  resource_identity target;
  device_command command = device_command::none;
  device_range window;
  std::uint64_t alignment{};
};

struct device_submission {
  std::uint64_t sequence{};
  device_request request;
};

struct device_error {
  std::error_code code;
  effect_state effects;
};

using device_result = std::expected<void, device_error>;
struct device_release {};
using device_evidence = std::variant<device_result, device_release>;

struct device_event {
  std::uint64_t sequence;
  device_evidence evidence;
};

// Private provider for one lane. Its submit and poll must be bounded,
// nonblocking and non-reentrant. submit may copy the request but may not
// retain its address. A nonzero return guarantees no commitment, effect or
// future event. An accepted submission owes one terminal result and one
// actual access-release event, in either order. Successful results confirm
// the whole command; failures carry a nonzero code and none or unknown
// effects. Neither event can stand in for the other.
class device_command_provider {
public:
  virtual ~device_command_provider() = default;
  virtual std::error_code submit(device_submission const &) noexcept = 0;
  virtual std::optional<device_event> poll() noexcept = 0;
};

// Owner-local, single-request lane; the exclusively bound provider outlives
// it. The caller must retire accepted work before destroying either object.
// The default lane is disabled. A trusted grant and provider must both be
// supplied explicitly; this class does not probe or provision a device.
class device_commands {
public:
  device_commands() noexcept = default;
  device_commands(device_command_provider &, device_authorization) noexcept;
  ~device_commands();
  device_commands(device_commands const &) = delete;
  device_commands &operator=(device_commands const &) = delete;

  // A nonzero error guarantees no new commitment. Success holds one request
  // slot and the exact requested byte credit until poll delivers the result.
  [[nodiscard]] std::error_code submit(device_request const &) noexcept;
  [[nodiscard]] std::optional<device_result> poll() noexcept;
  [[nodiscard]] std::uint64_t active_bytes() const noexcept;

private:
  struct active_command {
    std::uint64_t bytes;
    std::optional<device_result> result{};
    bool released = false;
  };

  device_command_provider *provider_{};
  device_authorization grant_{};
  std::uint64_t sequence_{};
  std::optional<active_command> active_;
};

} // namespace sched_flow::io::uring

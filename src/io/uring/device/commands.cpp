#include "commands.hpp"

#include "native.hpp"

#include <limits>

namespace sched_flow::io::uring {
namespace {
constexpr auto max_offset = std::numeric_limits<std::uint64_t>::max();
}

device_commands::device_commands(device_command_provider &provider,
                                 device_authorization grant) noexcept
    : grant_(grant) {
  const auto [offset, bytes] = grant.window;
  if (grant.target.valid() && grant.command == device_command::discard &&
      bytes != 0 && bytes <= max_offset - offset && grant.alignment != 0 &&
      offset % grant.alignment == 0 && bytes % grant.alignment == 0)
    provider_ = &provider;
}

device_commands::~device_commands() {
  if (active_)
    control_failure("device command destroyed before retirement");
}

std::error_code
device_commands::submit(device_request const &request) noexcept {
  if (provider_ == nullptr)
    return std::make_error_code(std::errc::operation_not_supported);

  if (request.target != grant_.target || request.command != grant_.command)
    return std::make_error_code(std::errc::permission_denied);

  const auto [offset, bytes] = request.range;

  const auto end = grant_.window.offset + grant_.window.bytes;
  if (offset < grant_.window.offset || offset >= end || bytes > end - offset)
    return std::make_error_code(std::errc::permission_denied);
  if (bytes == 0 || offset % grant_.alignment != 0 ||
      bytes % grant_.alignment != 0)
    return std::make_error_code(std::errc::invalid_argument);

  if (active_)
    return std::make_error_code(std::errc::device_or_resource_busy);

  if (sequence_ == max_offset)
    return std::make_error_code(std::errc::value_too_large);

  active_.emplace(active_command{bytes});

  const auto refusal = provider_->submit({++sequence_, request});
  if (refusal)
    active_.reset();

  return refusal;
}

std::optional<device_result> device_commands::poll() noexcept {
  if (!active_)
    return std::nullopt;

  const auto event = provider_->poll();
  if (!event)
    return std::nullopt;
  if (event->sequence != sequence_)
    control_failure("unexpected device command sequence");
  if (const auto *result = std::get_if<device_result>(&event->evidence)) {
    if (active_->result ||
        (!*result && (!result->error().code ||
                      (result->error().effects != effect_state::none &&
                       result->error().effects != effect_state::unknown))))
      control_failure("invalid device command result");

    active_->result = *result;
  } else {
    if (active_->released)
      control_failure("duplicate device command release");

    active_->released = true;
  }

  if (!active_->result || !active_->released)
    return std::nullopt;

  const auto result = active_->result;
  active_.reset();

  return result;
}

std::uint64_t device_commands::active_bytes() const noexcept {
  return active_ ? active_->bytes : 0;
}

} // namespace sched_flow::io::uring

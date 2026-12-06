#include "provider.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace sched_flow::transport {
namespace detail {

auto valid_messages(message_limits const &value) noexcept -> bool {
  constexpr std::size_t frame_cap = std::size_t{64} * 1024;

  return value.max_frame_bytes > 0 && value.max_frame_bytes <= frame_cap &&
         value.max_message_fragments > 0 &&
         value.max_message_fragments <= max_fragments &&
         value.max_message_bytes > 0 &&
         value.max_message_bytes <=
             value.max_frame_bytes * value.max_message_fragments &&
         value.max_queued_bytes > 0 &&
         value.max_queued_bytes <= frame_cap * max_fragments;
}

void connection_state::begin(action next, operation_options opts) noexcept {
  active = next;
  options = opts;
  header_used = 0;
  frame_size = 0;
  frame_used = 0;
  total = 0;
  more = false;
  write_attempted = false;
}

void connection_state::clear() noexcept {
  input.reset();

  output = {};
  incoming = {};
  active = action::idle;
  options = {};
}

auto connection_state::abort(errc code) noexcept -> std::unexpected<error> {
  error report{code};

  if (active == action::write) {
    report.confirmed_bytes = total + frame_used;

    if (write_attempted) {
      // TLS can have buffered partial ciphertext on WANT or an error.
      report.effects = io::effect_state::unknown;
    }
  }

  wire.reset();
  clear();

  return std::unexpected(report);
}

} // namespace detail
namespace {

using detail::connection_state;
using detail::fail;
using detail::interruption;
using detail::io_status;

constexpr std::uint32_t continuation = 0x80000000U;

auto payload_capacity(message_limits const &limits) noexcept -> std::size_t {
  return std::min(limits.max_message_bytes, limits.max_queued_bytes);
}

auto prepare(connection_state *state, operation_options const &options) noexcept
    -> result<void> {
  if (!state || !state->wire.fd) {
    return fail(errc::closed);
  }
  if (state->active != connection_state::action::idle) {
    return fail(errc::busy);
  }

  if (auto stop = interruption(options)) {
    return fail(*stop);
  }

  return {};
}

} // namespace

connection::connection(std::unique_ptr<detail::connection_state> state) noexcept
    : state_(std::move(state)) {}
connection::connection(connection &&) noexcept = default;
auto connection::operator=(connection &&) noexcept -> connection & = default;
connection::~connection() = default;

auto connection::properties() const & noexcept
    -> connection_properties const & {
  return state_->selected;
}

auto connection::begin_next(memory::buffer_lease buffer,
                            operation_options options) noexcept
    -> result<void> {
  if (auto check = prepare(state_.get(), options); !check) {
    return check;
  }

  auto &self = *state_;

  if (!self.read_ended) {
    if (!buffer || buffer.mode() != memory::access_mode::read_write ||
        buffer.bytes().size() < payload_capacity(self.limits)) {
      return fail(errc::invalid_buffer);
    }

    self.input = std::move(buffer);
  }

  self.begin(connection_state::action::read, options);

  return {};
}

auto connection::next() noexcept -> progress<message> {
  if (!state_ || state_->active != connection_state::action::read) {
    return fail(errc::closed);
  }

  auto &self = *state_;

  if (auto stop = interruption(self.options)) {
    return self.abort(*stop);
  }

  if (self.read_ended) {
    self.clear();
    return message{.end = io::end_condition::end_of_stream};
  }

  if (self.header_used < self.header.size()) {
    auto const step =
        self.wire.read(std::span{self.header}.subspan(self.header_used));

    if (step.status == io_status::pending) {
      return std::nullopt;
    }
    if (step.status != io_status::ready) {
      if (self.header_used || self.incoming.fragment_count) {
        return self.abort(errc::framing_error);
      }

      if (step.status != io_status::end) {
        return self.abort(self.wire.tls ? errc::tls_failed
                                        : errc::socket_failed);
      }

      self.read_ended = true;
      self.clear();

      return message{.end = io::end_condition::end_of_stream};
    }

    self.header_used += step.count;

    if (self.header_used < self.header.size()) {
      return std::nullopt;
    }

    std::uint32_t word{};
    for (auto byte : self.header) {
      word = (word << 8U) | std::to_integer<std::uint32_t>(byte);
    }

    self.more = (word & continuation) != 0;
    self.frame_size = word & ~continuation;

    auto const remaining = payload_capacity(self.limits) - self.total;

    auto const count = self.incoming.fragment_count + 1;
    if (self.frame_size > self.limits.max_frame_bytes ||
        self.frame_size > remaining ||
        (self.more && (self.frame_size == remaining ||
                       count >= self.limits.max_message_fragments))) {
      return self.abort(errc::limit_exceeded);
    }
    if (self.frame_size == 0 && (self.more || count > 1)) {
      return self.abort(errc::framing_error);
    }
  }

  if (self.frame_used < self.frame_size) {
    auto bytes = *self.input.writable_bytes();
    auto const step = self.wire.read(bytes.subspan(
        self.total + self.frame_used, self.frame_size - self.frame_used));

    if (step.status == io_status::pending) {
      return std::nullopt;
    }
    if (step.status != io_status::ready) {
      return self.abort(errc::framing_error);
    }

    self.frame_used += step.count;

    if (self.frame_used < self.frame_size) {
      return std::nullopt;
    }
  }

  self.incoming.fragments[self.incoming.fragment_count++] = {self.total,
                                                             self.frame_size};
  self.total += self.frame_size;

  if (self.more) {
    self.header_used = 0;
    self.frame_used = 0;

    return std::nullopt;
  }

  if (self.last_message_id == std::numeric_limits<std::uint64_t>::max()) {
    return self.abort(errc::limit_exceeded);
  }

  self.incoming.id = ++self.last_message_id;
  self.incoming.buffer =
      *memory::const_buffer_lease::slice(self.input, 0, self.total);
  auto delivered = std::move(self.incoming);
  self.clear();

  return delivered;
}

auto connection::begin_send(memory::const_buffer_lease buffer,
                            send_options options) noexcept -> result<void> {
  if (options.early_data) {
    return fail(options.permit_replay && options.application_allows_replay
                    ? errc::unsupported
                    : errc::replay_forbidden);
  }

  if (auto check = prepare(state_.get(), options.operation); !check) {
    return check;
  }
  if (state_->write_ended) {
    return fail(errc::closed);
  }

  if (!buffer) {
    return fail(errc::invalid_buffer);
  }
  if (buffer.bytes().size() > payload_capacity(state_->limits)) {
    return fail(errc::limit_exceeded);
  }

  state_->output = std::move(buffer);
  state_->begin(connection_state::action::write, options.operation);

  return {};
}

auto connection::send() noexcept -> progress<std::size_t> {
  if (!state_ || state_->active != connection_state::action::write) {
    return fail(errc::closed);
  }

  auto &self = *state_;

  if (auto stop = interruption(self.options)) {
    return self.abort(*stop);
  }

  auto const bytes = self.output.bytes();
  if (self.header_used == 0) {
    auto const remaining = bytes.size() - self.total;
    self.frame_size = std::min(remaining, self.limits.max_frame_bytes);
    self.more = self.frame_size < remaining;

    auto word = static_cast<std::uint32_t>(self.frame_size) |
                (self.more ? continuation : 0U);
    for (auto &byte : self.header) {
      byte = static_cast<std::byte>((word >> 24U) & 0xffU);
      word <<= 8U;
    }
  }

  auto const failure = self.wire.tls ? errc::tls_failed : errc::socket_failed;

  if (self.header_used < self.header.size()) {
    self.write_attempted = true;
    auto const step =
        self.wire.write(std::span{self.header}.subspan(self.header_used));

    if (step.status == io_status::pending) {
      return std::nullopt;
    }
    if (step.status != io_status::ready) {
      return self.abort(failure);
    }

    self.header_used += step.count;

    if (self.header_used < self.header.size()) {
      return std::nullopt;
    }
  }

  if (self.frame_used < self.frame_size) {
    auto const step = self.wire.write(bytes.subspan(
        self.total + self.frame_used, self.frame_size - self.frame_used));

    if (step.status == io_status::pending) {
      return std::nullopt;
    }
    if (step.status != io_status::ready) {
      return self.abort(failure);
    }

    self.frame_used += step.count;

    if (self.frame_used < self.frame_size) {
      return std::nullopt;
    }
  }

  self.total += self.frame_size;

  if (self.more) {
    self.header_used = 0;
    self.frame_used = 0;

    return std::nullopt;
  }

  auto const delivered = self.total;
  self.clear();

  return delivered;
}

auto connection::begin_shutdown_send(operation_options options) noexcept
    -> result<void> {
  if (auto check = prepare(state_.get(), options); !check) {
    return check;
  }
  if (state_->write_ended) {
    return fail(errc::closed);
  }

  state_->begin(connection_state::action::shutdown, options);

  return {};
}

auto connection::shutdown_send() noexcept -> progress<io::end_condition> {
  if (!state_ || state_->active != connection_state::action::shutdown) {
    return fail(errc::closed);
  }

  auto &self = *state_;

  if (auto stop = interruption(self.options)) {
    return self.abort(*stop);
  }

  auto const step = self.wire.shutdown_send();

  if (step.status == io_status::pending) {
    return std::nullopt;
  }
  if (step.status != io_status::ready) {
    return self.abort(self.wire.tls ? errc::tls_failed : errc::socket_failed);
  }

  self.write_ended = true;
  self.clear();

  return io::end_condition::end_of_stream;
}

} // namespace sched_flow::transport

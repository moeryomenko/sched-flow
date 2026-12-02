#pragma once

#include <cstdint>

namespace static_test {

struct native_calls {
  unsigned notifier_attempt{};
  unsigned notifier_open{};
  unsigned notifier_close{};
  unsigned ring_attempt{};
  unsigned ring_open{};
  unsigned ring_close{};
  unsigned mapping{};
  unsigned unmapping{};
  bool operator==(const native_calls &) const = default;
};

enum class setup_failure : std::uint8_t { none, notifier, ring };

[[nodiscard]] native_calls native_snapshot() noexcept;
void fail_setup(setup_failure failure) noexcept;
void verify_native_instrumentation() noexcept;

} // namespace static_test

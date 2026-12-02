#pragma once

#include <source_location>

namespace static_test {

[[noreturn]] void fail(std::source_location where) noexcept;

inline void
check(bool condition,
      std::source_location where = std::source_location::current()) noexcept {
  if (!condition)
    fail(where);
}

struct calls {
  unsigned allocation{};
  unsigned deallocation{};
  unsigned thread_attempt{};
  unsigned thread_start{};
  unsigned thread_join{};
  unsigned thread_detach{};
};

// Monotonic, process-wide counters. Take snapshots at phase boundaries after
// the agents that can affect those counters have synchronized with the caller.
[[nodiscard]] calls snapshot() noexcept;
void unchanged(
    calls before, unsigned starts = 0, unsigned joins = 0,
    unsigned failed_starts = 0,
    std::source_location where = std::source_location::current()) noexcept;
void verify_instrumentation() noexcept;

// Fail this numbered pthread_create attempt (absolute counter, 0 disables).
void fail_thread_attempt(unsigned attempt) noexcept;

} // namespace static_test

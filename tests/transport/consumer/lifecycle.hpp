#pragma once

#include <array>
#include <cstddef>

namespace lifecycle {

// Single-threaded observations of real provider calls. No result or readiness
// is injected. Only count work started inside the observer's lifetime.
struct observations {
  observations() noexcept;
  ~observations();
  observations(observations const &) = delete;
  auto operator=(observations const &) -> observations & = delete;

  std::array<void const *, 2> clients{};
  std::size_t client_count{};
  std::size_t client_successes{};
  std::size_t client_releases{};
  std::size_t dns_started{};
  std::size_t dns_completed{};
  std::size_t dns_destroyed{};
};

} // namespace lifecycle

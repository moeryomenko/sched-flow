#pragma once

// Host-owned test application context; no runtime types cross the DSO.
struct fixture_context {
  void *gate{};
  void (*wait)(void *) noexcept {};
  unsigned ran_after_wait{};
  unsigned finalized{};
};

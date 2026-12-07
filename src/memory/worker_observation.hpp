#pragma once
#include <cstddef>
#include <sched-flow/memory/worker.hpp>
namespace sched_flow::memory::detail {
// Internal diagnostic for observing owner collection from test threads.
struct worker_observation {
  static std::size_t collected(worker_resource const &) noexcept;
};
} // namespace sched_flow::memory::detail

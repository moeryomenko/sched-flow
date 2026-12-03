#pragma once

#include <sched-flow/flow.hpp>
#include <sched-flow/provider.h>

#include <atomic>
#include <cstdint>
#include <expected>

namespace sched_flow {

enum class provider_error : std::uint8_t {
  invalid_manifest,
  unsupported_abi,
  unregistered,
  already_registered,
  closed,
  contended,
  capacity,
};

enum class provider_close : std::uint8_t {
  closed,
  busy,
  unregistered,
  already_closed,
};

class provider_control;

// Holds a registration reference. The application owns the bound context.
class provider_task {
public:
  provider_task(provider_task &&other) noexcept;
  auto operator=(provider_task &&other) noexcept -> provider_task &;
  ~provider_task();

private:
  friend class provider_control;
  friend struct runtime_detail::state;

  explicit provider_task(provider_control &control, void *context) noexcept
      : control_(&control), context_(context) {}
  auto retain() const noexcept -> std::expected<provider_task, provider_error>;
  auto run(flow::node_id node) const noexcept -> flow::outcome;

  provider_control *control_;
  void *context_;
};

// Application-owned, single-registration storage. Serialize setup. Keep it
// alive through all calls and references, and explicitly close before unload.
class provider_control {
public:
  provider_control() noexcept = default;
  provider_control(provider_control const &) = delete;
  auto operator=(provider_control const &) -> provider_control & = delete;
  ~provider_control();

  [[nodiscard]] auto
  register_task(sched_flow_task_provider_query_v1_fn query) noexcept
      -> std::expected<void, provider_error>;
  [[nodiscard]] auto acquire(void *application_context = nullptr) noexcept
      -> std::expected<provider_task, provider_error>;
  // Only `closed` grants the application permission to unload its module.
  [[nodiscard]] auto try_close() noexcept -> provider_close;

private:
  friend class provider_task;

  static constexpr std::uint32_t empty = 0;
  static constexpr std::uint32_t open = 1; // Zero references.
  static constexpr std::uint32_t closed = UINT32_MAX;
  static_assert(std::atomic<std::uint32_t>::is_always_lock_free);

  std::atomic<std::uint32_t> state_{empty};
  sched_flow_task_provider_run_v1 run_{};
};

} // namespace sched_flow

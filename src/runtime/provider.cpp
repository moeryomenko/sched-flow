#include <sched-flow/runtime-provider.hpp>

#include <cstddef>
#include <cstring>
#include <exception>
#include <utility>

namespace sched_flow {

provider_control::~provider_control() {
  const auto state = state_.load(std::memory_order_relaxed);
  if (state != empty && state != closed)
    std::terminate(); // The application must close its registration first.
}

auto provider_control::register_task(
    sched_flow_task_provider_query_v1_fn query) noexcept
    -> std::expected<void, provider_error> {
  const auto state = state_.load(std::memory_order_relaxed);
  if (state == closed)
    return std::unexpected(provider_error::closed);
  if (state != empty)
    return std::unexpected(provider_error::already_registered);

  const auto *const manifest =
      query ? static_cast<std::byte const *>(query()) : nullptr;
  if (!manifest)
    return std::unexpected(provider_error::invalid_manifest);

  using manifest_type = sched_flow_task_provider_manifest_v1;

  std::uint32_t version{};
  std::memcpy(&version, manifest + offsetof(manifest_type, abi_version),
              sizeof(version));
  if (version != SCHED_FLOW_TASK_PROVIDER_ABI_V1)
    return std::unexpected(provider_error::unsupported_abi);
  std::uint32_t size{};
  std::memcpy(&size, manifest + offsetof(manifest_type, struct_size),
              sizeof(size));
  sched_flow_task_provider_run_v1 run{};
  constexpr auto run_offset = offsetof(manifest_type, run);
  if (size < run_offset + sizeof(run))
    return std::unexpected(provider_error::invalid_manifest);

  std::memcpy(static_cast<void *>(&run), manifest + run_offset, sizeof(run));
  if (!run)
    return std::unexpected(provider_error::invalid_manifest);

  run_ = run;

  state_.store(open, std::memory_order_release);

  return {};
}

auto provider_control::acquire(void *application_context) noexcept
    -> std::expected<provider_task, provider_error> {
  auto state = state_.load(std::memory_order_relaxed);
  if (state == empty)
    return std::unexpected(provider_error::unregistered);
  if (state == closed)
    return std::unexpected(provider_error::closed);
  if (state == closed - 1)
    return std::unexpected(provider_error::capacity);
  if (!state_.compare_exchange_strong(state, state + 1,
                                      std::memory_order_acquire))
    return std::unexpected(state == closed ? provider_error::closed
                                           : provider_error::contended);

  return provider_task{*this, application_context};
}

auto provider_control::try_close() noexcept -> provider_close {
  auto state = open;
  if (state_.compare_exchange_strong(state, closed,
                                     std::memory_order_acquire)) {
    run_ = nullptr;
    return provider_close::closed;
  }
  if (state == empty)
    return provider_close::unregistered;
  if (state == closed)
    return provider_close::already_closed;

  return provider_close::busy;
}

provider_task::provider_task(provider_task &&other) noexcept
    : control_(std::exchange(other.control_, nullptr)),
      context_(other.context_) {}

auto provider_task::operator=(provider_task &&other) noexcept
    -> provider_task & {
  if (this != &other) {
    if (control_)
      control_->state_.fetch_sub(1, std::memory_order_acq_rel);

    control_ = std::exchange(other.control_, nullptr);
    context_ = other.context_;
  }

  return *this;
}

provider_task::~provider_task() {
  if (control_)
    control_->state_.fetch_sub(1, std::memory_order_acq_rel);
}

auto provider_task::retain() const noexcept
    -> std::expected<provider_task, provider_error> {
  if (!control_)
    return std::unexpected(provider_error::unregistered);

  return control_->acquire(context_);
}

auto provider_task::run(flow::node_id node) const noexcept -> flow::outcome {
  switch (control_->run_(context_, static_cast<std::uint32_t>(node))) {
  case SCHED_FLOW_TASK_PROVIDER_SUCCESS:
    return flow::outcome::success;
  case SCHED_FLOW_TASK_PROVIDER_STOPPED:
    return flow::outcome::stopped;
  default:
    return flow::outcome::failed;
  }
}

} // namespace sched_flow

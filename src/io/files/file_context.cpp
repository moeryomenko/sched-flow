#include <sched-flow/linux_uring.hpp>

#include "file_provider.hpp"
#include "ring.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace sched_flow::io::linux_uring {
namespace {
class polling_work final : public uring::owner_work {
public:
  bool service_one(uring::phase) noexcept override { return false; }
  bool pending() noexcept override { return true; }
  auto deadline() noexcept -> std::optional<uring::clock::time_point> override {
    return std::nullopt;
  }
};

auto next_generation() noexcept -> std::uint64_t {
  static std::atomic<std::uint64_t> last{};
  auto generation = last.load(std::memory_order_relaxed);
  for (;;) {
    if (generation == std::numeric_limits<std::uint64_t>::max())
      uring::control_failure("file context generation exhausted");
    if (last.compare_exchange_weak(generation, generation + 1,
                                   std::memory_order_relaxed))
      return generation + 1;
  }
}
} // namespace

struct file_context::state {
  uring::ring_owner ring{{}};
  uring::device_group device{{8, std::uint64_t{64} * 1024}, {&ring}};
  uring::native_service service{
      ring, device, {.context_generation = next_generation()}};
  polling_work work;

  static auto start(std::optional<uring::baseline_pin> pin)
      -> std::expected<file_context, std::error_code> {
    auto storage = std::make_unique<state>();
    auto result = pin ? storage->ring.start(*pin)
                      : storage->ring.start_development_probe();
    if (result)
      return file_context{std::move(storage)};
    if (const auto error = result.error(); error.native_error)
      return std::unexpected(
          std::error_code{error.native_error, std::generic_category()});
    return std::unexpected(
        std::make_error_code(std::errc::operation_not_supported));
  }
};

file_context::file_context(std::unique_ptr<state> state) noexcept
    : state_(std::move(state)) {}

file_context::file_context(file_context &&) noexcept = default;

file_context::~file_context() {
  if (!state_)
    return;
  auto &state = *state_;
  state.service.require_cleanup_requested();
  for (;;) {
    switch (state.ring.try_close()) {
    case uring::close_result::closed:
      return;
    case uring::close_result::commands_pending:
    case uring::close_result::service_pending:
      poll();
      break;
    case uring::close_result::publishers_pending:
    case uring::close_result::native_pending:
      break;
    }
  }
}

auto file_context::start(std::string_view kernel_release,
                         std::string_view kernel_build)
    -> std::expected<file_context, std::error_code> {
  return state::start(uring::baseline_pin{kernel_release, kernel_build});
}

auto file_context::start_development_probe()
    -> std::expected<file_context, std::error_code> {
  return state::start(std::nullopt);
}

auto file_context::adopt_file(int descriptor)
    -> std::expected<file_handle, io_error> {
  if (!state_)
    return std::unexpected(
        io_error{std::make_error_code(std::errc::bad_file_descriptor),
                 operation_kind::open,
                 {},
                 0,
                 effect_state::none});
  return files::attach(state_->service, descriptor);
}

void file_context::poll() noexcept {
  if (!state_)
    uring::control_failure("poll on moved-from file context");
  static_cast<void>(state_->ring.run_one(state_->work));
}

} // namespace sched_flow::io::linux_uring

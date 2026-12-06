#include <sched-flow/linux_uring.hpp>

#include "file_provider.hpp"
#include "ring.hpp"

#include <optional>
#include <utility>

namespace sched_flow::io::linux_uring {
namespace {
class polling_work final : public uring::owner_work {
public:
  explicit polling_work(
      std::optional<uring::clock::time_point> deadline = {}) noexcept
      : deadline_(deadline) {}

  bool service_one(uring::phase) noexcept override { return false; }
  bool pending() noexcept override { return !deadline_; }
  auto deadline() noexcept -> std::optional<uring::clock::time_point> override {
    return deadline_;
  }

private:
  std::optional<uring::clock::time_point> deadline_;
};

} // namespace

struct file_context::state {
  state(fixed_registration_config fixed, polling_options options)
      : ring({.fixed = fixed, .polling = options, .allow_batch_issuer = true}) {
  }

  uring::ring_owner ring;
  uring::device_group device{{8, std::uint64_t{64} * 1024}, {&ring}};
  uring::native_service service{
      ring, device, {.context_generation = uring::next_context_generation()}};
  polling_capabilities capabilities;

  static auto start(std::optional<uring::baseline_pin> pin,
                    fixed_registration_config fixed = {},
                    polling_options options = {}, bool probe = false,
                    uring::ring_owner *source = nullptr)
      -> std::expected<file_context, std::error_code> {
    auto storage = std::make_unique<state>(fixed, options);

    auto result = source  ? storage->ring.start_cloned(*source)
                  : probe ? storage->ring.start_polling_probe(pin)
                  : pin   ? storage->ring.start(*pin)
                          : storage->ring.start();
    if (result) {
      storage->capabilities = result->polling;
      return file_context{std::move(storage)};
    }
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

auto file_context::start() -> std::expected<file_context, std::error_code> {
  return state::start(std::nullopt);
}

auto file_context::start(fixed_registration_config fixed)
    -> std::expected<file_context, std::error_code> {
  return state::start(std::nullopt, fixed);
}

auto file_context::start(std::string_view kernel_release,
                         std::string_view kernel_build)
    -> std::expected<file_context, std::error_code> {
  return start(kernel_release, kernel_build, {});
}

auto file_context::start(std::string_view kernel_release,
                         std::string_view kernel_build,
                         fixed_registration_config fixed)
    -> std::expected<file_context, std::error_code> {
  return state::start(uring::baseline_pin{kernel_release, kernel_build}, fixed);
}

auto file_context::start_development_probe()
    -> std::expected<file_context, std::error_code> {
  return state::start(std::nullopt, {}, {}, true);
}

auto file_context::start_cloned(file_context &source)
    -> std::expected<file_context, std::error_code> {
  if (!source.state_)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  auto &ring = source.state_->ring;

  auto count = ring.clone_source_count();
  if (!count)
    return std::unexpected(count.error());

  return state::start(std::nullopt, {.buffers = *count}, {}, false, &ring);
}

auto file_context::start_polling_development_probe(polling_options options)
    -> std::expected<file_context, std::error_code> {
  return state::start(std::nullopt, {}, options, true);
}

auto file_context::start_polling_development_probe(
    std::string_view kernel_release, std::string_view kernel_build,
    polling_options options) -> std::expected<file_context, std::error_code> {
  return state::start(uring::baseline_pin{kernel_release, kernel_build}, {},
                      options, true);
}

auto file_context::start_polling_with_capabilities(polling_options options)
    -> std::expected<file_context, std::error_code> {
  return state::start(std::nullopt, {}, options);
}

auto file_context::start_polling(std::string_view kernel_release,
                                 std::string_view kernel_build,
                                 polling_options options)
    -> std::expected<file_context, std::error_code> {
  return state::start(uring::baseline_pin{kernel_release, kernel_build}, {},
                      options);
}

auto file_context::polling() const noexcept -> polling_capabilities {
  return state_ ? state_->capabilities : polling_capabilities{};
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

  return files::attach(state_->service, descriptor,
                       state_->capabilities.iopoll);
}

auto file_context::register_file(unsigned index,
                                 file_handle const &file) noexcept
    -> std::expected<fixed_file_registration, std::error_code> {
  auto *resource = files::resource(file);
  if (!state_ || !resource)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().register_file(index, *resource);
}

auto file_context::update_file(fixed_file_registration old,
                               file_handle const &replacement) noexcept
    -> std::expected<fixed_file_registration, std::error_code> {
  auto *resource = files::resource(replacement);
  if (!state_ || !resource)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().update_file(old, *resource);
}

auto file_context::remove_file(fixed_file_registration file) noexcept
    -> std::expected<void, std::error_code> {
  if (!state_)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().remove_file(file);
}

auto file_context::register_buffer(unsigned index,
                                   memory::buffer_lease const &region) noexcept
    -> std::expected<fixed_buffer_registration, std::error_code> {
  if (!state_)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().register_buffer(index, region);
}

auto file_context::update_buffer(fixed_buffer_registration old,
                                 memory::buffer_lease const &region) noexcept
    -> std::expected<fixed_buffer_registration, std::error_code> {
  if (!state_)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().update_buffer(old, region);
}

auto file_context::remove_buffer(fixed_buffer_registration buffer) noexcept
    -> std::expected<void, std::error_code> {
  if (!state_)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().remove_buffer(buffer);
}

auto file_context::cloned_buffer(unsigned index) const noexcept
    -> std::expected<fixed_buffer_registration, std::error_code> {
  if (!state_)
    return std::unexpected(
        std::make_error_code(std::errc::bad_file_descriptor));

  return state_->ring.fixed().cloned_buffer(index);
}

void file_context::poll() noexcept {
  if (!state_)
    uring::control_failure("poll on moved-from file context");

  polling_work work;
  static_cast<void>(state_->ring.run_one(work));
}

void file_context::wait_until(uring::clock::time_point deadline) noexcept {
  if (!state_)
    uring::control_failure("wait on moved-from file context");

  polling_work work{deadline};
  static_cast<void>(state_->ring.run_one(work));
}

} // namespace sched_flow::io::linux_uring

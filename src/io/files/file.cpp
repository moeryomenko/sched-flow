#include "file_provider.hpp"

#include "native.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <exception>
#include <limits>

namespace sched_flow::io {
namespace detail {
struct file_control {
  uring::native_service &service;
  uring::native_resource resource;
  unsigned access;

  file_control(uring::native_service &owner, unsigned mode) noexcept
      : service(owner), access(mode) {}
};

struct file_access {
  static auto handle(std::shared_ptr<file_control> control) noexcept {
    return file_handle{std::move(control)};
  }

  static auto resource(file_handle const &file) noexcept
      -> uring::native_resource * {
    return file.control_ ? &file.control_->resource : nullptr;
  }

  template <typename Result = transfer_result>
  static auto sender(file_handle const &handle, file_request request) noexcept {
    request.control = handle.control_;
    return file_sender<Result>{std::move(request)};
  }
};

struct file_storage::state {
  file_request request;
  completion done;
  void *context;
  std::optional<io_error> failure;
  std::optional<uring::native_transfer> transfer;
  std::optional<uring::native_close> close;
  operation_kind kind = operation_kind::close;

  state(file_request input, file_stop_binding stop, completion receiver,
        void *target) noexcept
      : request(std::move(input)), done(receiver), context(target) {
    const auto action = request.action;
    const bool write = action == file_action::write ||
                       action == file_action::write_all ||
                       action == file_action::write_fixed;

    const bool sync =
        action == file_action::sync_data || action == file_action::sync_all;
    if (sync)
      kind = action == file_action::sync_data ? operation_kind::sync_data
                                              : operation_kind::sync_all;
    else if (action != file_action::close)
      kind = write ? operation_kind::write : operation_kind::read;

    if (!request.control) {
      failure = early_error(std::errc::bad_file_descriptor);
      return;
    }

    auto &file = *request.control;

    if (kind == operation_kind::close) {
      close.emplace(file.resource, close_done, this);
      if (!file.service.reserve(*close))
        failure = early_error(std::errc::no_buffer_space);

      return;
    }
    if (!sync && (write ? file.access == O_RDONLY : file.access == O_WRONLY)) {
      failure = early_error(std::errc::bad_file_descriptor);
      return;
    }
    if (action == file_action::read_owned) {
      auto view = request.lease.writable_bytes();
      if (!view) {
        failure = early_error(std::errc::invalid_argument);
        return;
      }

      request.read = *view;
    }

    const uring::transfer_options options{
        .deadline = request.options.deadline,
        .priority = request.options.priority,
        .ordering_key = request.options.ordering_key,
        .exact = action == file_action::read_exactly ||
                 action == file_action::write_all,
        .stop = {stop.context, stop.construct, stop.destroy}};
    if (sync)
      transfer.emplace(file.resource, kind, transfer_done, this, options);
    else if (request.fixed)
      transfer.emplace(file.resource, *request.fixed, std::move(request.lease),
                       kind, request.offset, transfer_done, this, options);
    else if (write)
      transfer.emplace(file.resource, request.write, request.offset,
                       transfer_done, this, options);
    else
      transfer.emplace(file.resource, request.read, request.offset,
                       transfer_done, this, options);
  }

  auto early_error(std::errc code, stop_reason reason = {}) const noexcept
      -> io_error {
    return {std::make_error_code(code), kind,  {}, 0,
            effect_state::none,         reason};
  }

  void start() noexcept {
    if (failure) {
      finish(*failure);
      return;
    }

    auto &service = request.control->service;

    if (close) {
      service.start(*close);
      return;
    }

    if (!transfer)
      std::terminate();
    switch (service.post(*transfer)) {
    case uring::start_result::accepted:
      return;
    case uring::start_result::capacity:
      transfer.reset();
      finish(early_error(std::errc::no_buffer_space));

      break;
    case uring::start_result::closing:
      transfer.reset();
      finish(early_error(std::errc::operation_canceled, stop_reason::shutdown));

      break;
    }
  }

  void finish(file_outcome outcome) noexcept {
    request.lease.reset();

    done(context, std::move(outcome));
  }

  static void transfer_done(void *target,
                            uring::transfer_outcome outcome) noexcept {
    auto &self = *static_cast<state *>(target);

    if (auto *error = std::get_if<io_error>(&outcome)) {
      self.finish(*error);
    } else if (auto *result = std::get_if<transfer_result>(&outcome)) {
      if (self.request.action == file_action::read_owned) {
        self.finish(owned_read_result{std::move(self.request.lease), 0,
                                      result->bytes, result->end});
      } else {
        self.finish(*result);
      }
    } else {
      self.finish(file_stopped{});
    }
  }

  static void close_done(void *target, std::optional<io_error> error) noexcept {
    auto &self = *static_cast<state *>(target);

    if (error)
      self.finish(*error);
    else
      self.finish(transfer_result{});
  }
};

file_storage::file_storage(file_request request, file_stop_binding stop,
                           completion done, void *context)
    : state_(std::make_unique<state>(std::move(request), stop, done, context)) {
}

file_storage::~file_storage() = default;

void file_storage::start() noexcept { state_->start(); }
} // namespace detail

file_handle::file_handle(file_handle &&) noexcept = default;

file_handle &file_handle::operator=(file_handle &&other) noexcept {
  if (this != &other) {
    if (control_)
      control_->service.request_cleanup(control_->resource);

    control_ = std::move(other.control_);
  }

  return *this;
}

file_handle::~file_handle() {
  if (control_)
    control_->service.request_cleanup(control_->resource);
}

auto read_some_at(file_handle const &file, mutable_buffer bytes,
                  std::uint64_t offset, file_options options) noexcept
    -> detail::file_sender<transfer_result> {
  return detail::file_access::sender(file, {.action = detail::file_action::read,
                                            .read = bytes,
                                            .offset = offset,
                                            .options = options});
}

auto read_exactly_at(file_handle const &file, mutable_buffer bytes,
                     std::uint64_t offset, file_options options) noexcept
    -> detail::file_sender<transfer_result> {
  return detail::file_access::sender(
      file, {.action = detail::file_action::read_exactly,
             .read = bytes,
             .offset = offset,
             .options = options});
}

auto write_some_at(file_handle const &file, const_buffer bytes,
                   std::uint64_t offset, file_options options) noexcept
    -> detail::file_sender<transfer_result> {
  return detail::file_access::sender(file,
                                     {.action = detail::file_action::write,
                                      .write = bytes,
                                      .offset = offset,
                                      .options = options});
}

auto write_all_at(file_handle const &file, const_buffer bytes,
                  std::uint64_t offset, file_options options) noexcept
    -> detail::file_sender<transfer_result> {
  return detail::file_access::sender(file,
                                     {.action = detail::file_action::write_all,
                                      .write = bytes,
                                      .offset = offset,
                                      .options = options});
}

auto read_owned_at(file_handle const &file, memory::buffer_lease buffer,
                   std::uint64_t offset, file_options options) noexcept
    -> detail::file_sender<owned_read_result> {
  return detail::file_access::sender<owned_read_result>(
      file, {.action = detail::file_action::read_owned,
             .lease = std::move(buffer),
             .offset = offset,
             .options = options});
}

auto sync_data(file_handle const &file, file_options options) noexcept
    -> detail::file_sender<detail::file_sync_value> {
  return detail::file_access::sender<detail::file_sync_value>(
      file, {.action = detail::file_action::sync_data, .options = options});
}

auto sync_all(file_handle const &file, file_options options) noexcept
    -> detail::file_sender<detail::file_sync_value> {
  return detail::file_access::sender<detail::file_sync_value>(
      file, {.action = detail::file_action::sync_all, .options = options});
}

auto close(file_handle const &file) noexcept -> detail::file_sender<void> {
  return detail::file_access::sender<void>(
      file, {.action = detail::file_action::close});
}

namespace linux_uring {
auto read_fixed_some_at(file_handle const &file,
                        fixed_buffer_registration buffer,
                        memory::buffer_lease access, std::uint64_t offset,
                        file_options options) noexcept
    -> detail::file_sender<transfer_result> {
  return detail::file_access::sender(file,
                                     {.action = detail::file_action::read_fixed,
                                      .lease = std::move(access),
                                      .offset = offset,
                                      .options = options,
                                      .fixed = buffer});
}

auto write_fixed_some_at(file_handle const &file,
                         fixed_buffer_registration buffer,
                         memory::buffer_lease access, std::uint64_t offset,
                         file_options options) noexcept
    -> detail::file_sender<transfer_result> {
  return detail::file_access::sender(
      file, {.action = detail::file_action::write_fixed,
             .lease = std::move(access),
             .offset = offset,
             .options = options,
             .fixed = buffer});
}
} // namespace linux_uring

namespace files {
auto resource(file_handle const &file) noexcept -> uring::native_resource * {
  return detail::file_access::resource(file);
}

auto inspect_file(int fd) noexcept -> std::expected<file_profile, io_error> {
  const auto error = [](std::error_code code) {
    return std::unexpected(
        io_error{code, operation_kind::open, {}, 0, effect_state::none});
  };
  const int native_flags = ::fcntl(fd, F_GETFL);
  if (native_flags == -1)
    return error({errno, std::generic_category()});
  const auto flags = static_cast<unsigned>(native_flags);

  struct stat status{};
  if (::fstat(fd, &status) != 0)
    return error({errno, std::generic_category()});
  const auto access = flags & O_ACCMODE;
  if (!S_ISREG(status.st_mode) || (flags & O_PATH) ||
      (access != O_RDONLY && access != O_WRONLY && access != O_RDWR) ||
      (access != O_RDONLY && (flags & O_APPEND)))
    return error(std::make_error_code(std::errc::invalid_argument));

  const auto page = ::sysconf(_SC_PAGESIZE);
  if (page <= 0 || !std::has_single_bit(static_cast<unsigned long>(page)))
    return error(std::make_error_code(std::errc::operation_not_supported));
  // Linux caps read/write counts at INT_MAX rounded down to a page boundary.
  constexpr std::uint64_t max_count = std::numeric_limits<int>::max();
  const auto max_request =
      max_count - max_count % static_cast<std::uint64_t>(page);
  uring::positional_file profile{max_request};
  if (flags & O_DIRECT) {
    struct statx info{};
    if (::statx(fd, "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) != 0)
      return error({errno, std::generic_category()});
    if (!(info.stx_mask & STATX_DIOALIGN) || !info.stx_dio_mem_align ||
        !info.stx_dio_offset_align)
      return error(std::make_error_code(std::errc::operation_not_supported));
    profile.memory_alignment = info.stx_dio_mem_align;
    profile.offset_alignment = info.stx_dio_offset_align;
  }

  return file_profile{profile, access, (flags & O_DIRECT) != 0};
}

auto attach(uring::native_service &service, int fd, bool require_direct)
    -> std::expected<file_handle, io_error> {
  auto const profile = inspect_file(fd);
  if (!profile)
    return std::unexpected(profile.error());
  if (require_direct && !profile->direct)
    return std::unexpected(
        io_error{std::make_error_code(std::errc::operation_not_supported),
                 operation_kind::open,
                 {},
                 0,
                 effect_state::none});

  auto control =
      std::make_shared<detail::file_control>(service, profile->access);
  if (!service.attach(control->resource, {fd, uring::descriptor_kind::ordinary},
                      profile->positional, control))
    return std::unexpected(
        io_error{std::make_error_code(std::errc::no_buffer_space),
                 operation_kind::open,
                 {},
                 0,
                 effect_state::none});

  return detail::file_access::handle(std::move(control));
}
} // namespace files
} // namespace sched_flow::io

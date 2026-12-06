#pragma once

#include <sched-flow/execution.hpp>
#include <sched-flow/io.hpp>

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow::io {
namespace linux_uring {
struct fixed_buffer_registration {
  unsigned index{};
  std::uint64_t generation{};
  friend bool operator==(fixed_buffer_registration,
                         fixed_buffer_registration) = default;
};
} // namespace linux_uring

namespace detail {
struct file_control;
struct file_access;
} // namespace detail

// Owning handle created by a FILE provider. Moving or destroying a handle
// requires external synchronization with other accesses to that handle.
class file_handle {
public:
  file_handle() noexcept = default;
  file_handle(file_handle &&) noexcept;
  file_handle &operator=(file_handle &&) noexcept;
  ~file_handle();

  [[nodiscard]] explicit operator bool() const noexcept {
    return static_cast<bool>(control_);
  }

private:
  friend struct detail::file_access;
  explicit file_handle(std::shared_ptr<detail::file_control> control) noexcept
      : control_(std::move(control)) {}

  std::shared_ptr<detail::file_control> control_;
};

struct file_options {
  std::optional<std::chrono::steady_clock::time_point> deadline{};
  std::uint8_t priority{};
  std::uint64_t ordering_key{};
};

namespace detail {
enum class file_action : std::uint8_t {
  read,
  read_exactly,
  write,
  write_all,
  read_owned,
  close,
  sync_data,
  sync_all,
  read_fixed,
  write_fixed
};
struct file_request {
  std::shared_ptr<file_control> control{};
  file_action action;
  mutable_buffer read{};
  const_buffer write{};
  memory::buffer_lease lease{};
  std::uint64_t offset{};
  file_options options{};
  std::optional<linux_uring::fixed_buffer_registration> fixed{};
};

struct file_stop_notification {
  void (*notify)(void *) noexcept;
  void *context;
  void operator()() const noexcept { notify(context); }
};

struct file_stop_binding {
  void *context{};
  void *(*construct)(void *, void (*)(void *) noexcept, void *) noexcept {};
  void (*destroy)(void *) noexcept {};
};

struct file_stopped {};
using file_outcome =
    std::variant<transfer_result, owned_read_result, io_error, file_stopped>;

class file_storage {
public:
  using completion = void (*)(void *, file_outcome) noexcept;
  file_storage(file_request request, file_stop_binding stop, completion done,
               void *context);
  ~file_storage();
  file_storage(file_storage const &) = delete;
  file_storage &operator=(file_storage const &) = delete;
  void start() noexcept;

private:
  struct state;
  std::unique_ptr<state> state_;
};

template <typename Result> struct file_signatures {
  using type =
      execution::completion_signatures<execution::set_value_t(Result),
                                       execution::set_error_t(io_error),
                                       execution::set_stopped_t()>;
};

template <> struct file_signatures<void> {
  using type =
      execution::completion_signatures<execution::set_value_t(),
                                       execution::set_error_t(io_error)>;
};

struct file_sync_value {};
template <> struct file_signatures<file_sync_value> {
  using type =
      execution::completion_signatures<execution::set_value_t(),
                                       execution::set_error_t(io_error),
                                       execution::set_stopped_t()>;
};

template <typename Receiver>
using file_token = stop_token_of_t<execution::env_of_t<Receiver const &>>;

template <typename Receiver>
concept file_stop_receiver =
    std::is_nothrow_constructible_v<
        stop_callback_for_t<file_token<Receiver>, file_stop_notification>,
        file_token<Receiver> const &, file_stop_notification> &&
    std::is_nothrow_destructible_v<
        stop_callback_for_t<file_token<Receiver>, file_stop_notification>>;

template <typename Result, typename Receiver> class file_operation {
  using token_type = std::conditional_t<std::is_void_v<Result>,
                                        never_stop_token, file_token<Receiver>>;
  using callback_type = stop_callback_for_t<token_type, file_stop_notification>;

public:
  using operation_state_concept = execution::operation_state_t;

  file_operation(Receiver receiver, file_request request)
      : receiver_(std::move(receiver)), token_(select_token()),
        storage_(std::move(request), bind_stop(), complete, this) {}

  void start() noexcept { storage_.start(); }

private:
  token_type select_token() const noexcept {
    if constexpr (std::is_void_v<Result>)
      return {};
    else
      return sched_flow::get_stop_token(execution::get_env(receiver_));
  }

  file_stop_binding bind_stop() noexcept {
    if (!token_.stop_possible())
      return {};

    return {
        this,
        +[](void *context, void (*notify)(void *) noexcept,
            void *target) noexcept -> void * {
          auto &self = *static_cast<file_operation *>(context);
          self.callback_.emplace(std::as_const(self.token_),
                                 file_stop_notification{notify, target});

          return &self.callback_;
        },
        +[](void *context) noexcept {
          static_cast<std::optional<callback_type> *>(context)->reset();
        },
    };
  }

  static void complete(void *context, file_outcome outcome) noexcept {
    auto &receiver = static_cast<file_operation *>(context)->receiver_;
    if (auto *error = std::get_if<io_error>(&outcome)) {
      execution::set_error(std::move(receiver), std::move(*error));
      return;
    }
    if constexpr (!std::is_void_v<Result>) {
      if (std::holds_alternative<file_stopped>(outcome)) {
        execution::set_stopped(std::move(receiver));
        return;
      }
    }
    if constexpr (std::is_void_v<Result> ||
                  std::is_same_v<Result, file_sync_value>) {
      execution::set_value(std::move(receiver));
    } else if (auto *result = std::get_if<Result>(&outcome)) {
      execution::set_value(std::move(receiver), std::move(*result));
    } else {
      std::terminate(); // The provider must match the sender's value type.
    }
  }

  Receiver receiver_;
  token_type token_;
  // The native retirement lane clears this storage before allowing delivery.
  std::optional<callback_type> callback_;
  file_storage storage_;
};

template <typename Result> class file_sender {
public:
  using sender_concept = execution::sender_t;
  using completion_signatures = typename file_signatures<Result>::type;

  template <execution::receiver_of<completion_signatures> Receiver>
    requires(std::is_void_v<Result> ||
             file_stop_receiver<std::remove_cvref_t<Receiver>>)
  auto connect(Receiver &&receiver) && {
    return file_operation<Result, std::remove_cvref_t<Receiver>>{
        std::forward<Receiver>(receiver), std::move(request_)};
  }

private:
  friend struct file_access;
  explicit file_sender(file_request request) noexcept
      : request_(std::move(request)) {}

  file_request request_;
};
} // namespace detail

[[nodiscard]] auto read_some_at(file_handle const &, mutable_buffer,
                                std::uint64_t offset,
                                file_options = {}) noexcept
    -> detail::file_sender<transfer_result>;
[[nodiscard]] auto read_exactly_at(file_handle const &, mutable_buffer,
                                   std::uint64_t offset,
                                   file_options = {}) noexcept
    -> detail::file_sender<transfer_result>;
[[nodiscard]] auto write_some_at(file_handle const &, const_buffer,
                                 std::uint64_t offset,
                                 file_options = {}) noexcept
    -> detail::file_sender<transfer_result>;
[[nodiscard]] auto write_all_at(file_handle const &, const_buffer,
                                std::uint64_t offset,
                                file_options = {}) noexcept
    -> detail::file_sender<transfer_result>;
[[nodiscard]] auto read_owned_at(file_handle const &, memory::buffer_lease,
                                 std::uint64_t offset,
                                 file_options = {}) noexcept
    -> detail::file_sender<owned_read_result>;
// Fence earlier accepted writes on this handle's control. The receiver's stop
// token and deadline affect only its wait; borrowing rules match transfers.
[[nodiscard]] auto sync_data(file_handle const &, file_options = {}) noexcept
    -> detail::file_sender<detail::file_sync_value>;
[[nodiscard]] auto sync_all(file_handle const &, file_options = {}) noexcept
    -> detail::file_sender<detail::file_sync_value>;
[[nodiscard]] auto close(file_handle const &) noexcept
    -> detail::file_sender<void>;

} // namespace sched_flow::io

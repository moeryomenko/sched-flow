#include <sched-flow/files.hpp>
#include <sched-flow/linux_uring.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#if __has_include("file_provider.hpp") ||                                      \
                  __has_include(                                               \
                      "ring.hpp") ||                                           \
                      __has_include("native.hpp") ||                           \
                                    __has_include("callback_retirement.hpp")
#error Private provider headers are visible to the installed consumer
#endif

namespace {
namespace sf = sched_flow;
namespace io = sched_flow::io;
using context = io::linux_uring::file_context;
using namespace std::chrono_literals;

[[noreturn]] void fail(char const *message) {
  std::fprintf(stderr, "%s\n", message);
  std::abort();
}

void check(bool valid, char const *message) {
  if (!valid)
    fail(message);
}

template <typename Result> struct receiver {
  using receiver_concept = sf::execution::receiver_t;
  std::optional<Result> *result;
  std::optional<io::io_error> *failure{};

  void set_value(Result value) && noexcept {
    result->emplace(std::move(value));
  }
  void set_value() && noexcept { result->emplace(); }
  void set_error(io::io_error error) && noexcept {
    check(failure != nullptr, "unexpected file error");
    failure->emplace(error);
  }
  void set_stopped() && noexcept { check(false, "unexpected file stop"); }
};

template <typename Result = io::transfer_result>
auto transfer(context &owner, auto sender) {
  std::optional<Result> result;
  auto operation = sf::execution::connect(std::move(sender), receiver{&result});
  sf::execution::start(operation);
  const auto timeout = std::chrono::steady_clock::now() + 2s;
  while (!result && std::chrono::steady_clock::now() < timeout)
    owner.poll();
  if (!result)
    fail("file operation timed out");
  return std::move(*result);
}

void fixed_consumer(char const *release, char const *build) {
  namespace fixed = io::linux_uring;
  using namespace sched_flow::memory;
  root_account root;
  unit_slot first{root}, second{root};
  std::array<std::byte, 8> bytes{}, other{};
  const std::array requests{reserve_request{&first, bytes, bytes.size()},
                            reserve_request{&second, other, other.size()}};
  std::array<reservation, 2> reserved;
  check(root.configure(16, 1, 2) && root.try_reserve(requests, reserved),
        "could not allocate installed fixed fixtures");
  auto region = reserved[0].materialize();
  auto replacement = reserved[1].materialize();
  auto slice = region.slice(2, 3, access_mode::read_write);
  auto registration = region.slice(1, 5, access_mode::read_write);
  check(slice && registration, "could not constrain installed fixed slices");
  auto ordinary = context::start(release, build);
  auto active = context::start(release, build, {.files = 1, .buffers = 1});
  check(ordinary && active, "exact installed fixed startup failed");
  auto &owner = *active;
  const auto disabled = ordinary->register_buffer(0, *registration);
  check(!disabled && disabled.error() == std::errc::operation_not_supported,
        "version matching enabled registrations without opt-in");
  const auto excessive = context::start(release, build, {.files = 1000});
  check(!excessive && excessive.error() == std::errc::no_space_on_device,
        "installed startup ignored fixed retirement CQ accounting");

  auto attach = [&] {
    auto *tmp = std::tmpfile();
    check(tmp, "could not create process-owned fixed file");
    const int fd = ::fcntl(::fileno(tmp), F_DUPFD_CLOEXEC, 0);
    check(std::fclose(tmp) == 0 && fd >= 0, "could not own fixed fixture");
    auto handle = owner.adopt_file(fd);
    check(handle.has_value(), "fixed file could not be adopted");
    return std::pair{fd, std::move(*handle)};
  };
  auto [first_fd, a] = attach();
  auto [second_fd, b] = attach();
  const auto file = owner.register_file(0, a);
  const auto buffer = owner.register_buffer(0, *registration);
  check(file && buffer && !ordinary->remove_file(*file),
        "installed registration failed or crossed the ring");
  const std::array payload{std::byte{1}, std::byte{2}, std::byte{3}};
  check(transfer(owner, io::write_some_at(a, payload, 0)).bytes ==
            payload.size(),
        "installed fixed-file write failed");
  check(
      transfer(owner, fixed::read_fixed_some_at(a, *buffer, *slice, 0)).bytes ==
              payload.size() &&
          bytes == std::array{std::byte{}, std::byte{}, payload[0], payload[1],
                              payload[2], std::byte{}, std::byte{},
                              std::byte{}},
      "installed fixed read escaped or missed its slice");
  const auto new_buffer = owner.update_buffer(*buffer, replacement);
  const auto new_file = owner.update_file(*file, b);
  check(new_buffer && new_file && *new_buffer != *buffer &&
            *new_file != *file && !owner.remove_buffer(*buffer) &&
            !owner.remove_file(*file),
        "installed update preserved an old generation");
  {
    std::optional<io::transfer_result> rejected_success;
    std::optional<io::io_error> failure;
    auto rejected = sf::execution::connect(
        fixed::read_fixed_some_at(a, *new_buffer, *slice, 0),
        receiver{&rejected_success, &failure});
    sf::execution::start(rejected);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!failure && !rejected_success &&
           std::chrono::steady_clock::now() < deadline)
      owner.poll();
    check(!rejected_success && failure &&
              failure->code == std::errc::invalid_argument &&
              failure->effects == io::effect_state::none &&
              failure->identity.native_id == 0,
          "installed fixed bound error allowed native commitment");
  }
  registration->reset();
  slice->reset();
  region.reset();
  replacement.reset();
  transfer<std::monostate>(owner, io::close(a));
  transfer<std::monostate>(owner, io::close(b));
  check(::fcntl(first_fd, F_GETFD) == -1 && errno == EBADF &&
            ::fcntl(second_fd, F_GETFD) == -1 && errno == EBADF &&
            !owner.remove_file(*new_file) && first.idle() && !second.idle(),
        "installed close did not respect descriptor and buffer ownership");
  a = {};
  b = {};
  {
    auto finished = std::move(owner);
  }
  check(second.idle(), "installed owner retained buffer after teardown");
  std::puts("relocated named FIXED consumer passed");
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 4 && std::string_view{argv[1]} == "fixed-pinned") {
    fixed_consumer(argv[2], argv[3]);
    return 0;
  }
  auto refused = context::start("7.3.6-arch1-3", "#unknown");
  check(!refused && refused.error() == std::errc::operation_not_supported,
        "unpinned kernel passed production startup");
  const bool pinned = argc == 4 && std::string_view{argv[1]} == "pinned";
  if (!pinned && (argc != 2 || std::string_view{argv[1]} != "development"))
    return 2;
  std::optional<context> active;
  auto started = pinned ? context::start(argv[2], argv[3])
                        : context::start_development_probe();
  if (!started) {
    std::fprintf(stderr, "%s FILE startup failed: %d\n",
                 pinned ? "named" : "development", started.error().value());
    return 1;
  }
  active.emplace(std::move(*started));
  auto &owner = *active;
  std::array<int, 2> pipe_fds{};
  check(::pipe(pipe_fds.data()) == 0,
        "could not create non-regular descriptor");
  auto non_regular = owner.adopt_file(pipe_fds.front());
  check(!non_regular &&
            non_regular.error().code == std::errc::invalid_argument &&
            ::fcntl(pipe_fds.front(), F_GETFD) != -1,
        "non-regular descriptor was accepted or its ownership changed");
  check(::close(pipe_fds.front()) == 0 && ::close(pipe_fds.back()) == 0,
        "could not close pipe descriptors");
  auto *temporary = std::tmpfile();
  check(temporary != nullptr, "could not create process-owned temporary file");
  const auto fd = ::fcntl(::fileno(temporary), F_DUPFD_CLOEXEC, 0);
  check(std::fclose(temporary) == 0 && fd >= 0, "could not own temporary file");
  {
    auto attached = owner.adopt_file(fd);
    check(attached.has_value(), "regular descriptor rejected");
    auto file = std::move(*attached);
    const std::array input{std::byte{1}, std::byte{2}, std::byte{3}};
    std::array<std::byte, 3> buffer{};
    check(transfer(owner, io::write_all_at(file, input, 2)).bytes ==
                  input.size() &&
              transfer(owner, io::read_exactly_at(file, buffer, 2)).bytes ==
                  input.size() &&
              buffer == input,
          "installed FILE transfer did not round-trip the payload");
    transfer<std::monostate>(owner, io::sync_data(file));
    transfer<std::monostate>(owner, io::sync_all(file));
    transfer<std::monostate>(owner, io::close(file));
    check(::fcntl(fd, F_GETFD) == -1 && errno == EBADF,
          "FILE close completed before descriptor retirement");
  }

  auto *second = std::tmpfile();
  check(second != nullptr, "could not make second temporary file");
  const auto dropped = ::fcntl(::fileno(second), F_DUPFD_CLOEXEC, 0);
  check(std::fclose(second) == 0 && dropped >= 0, "could not own second file");
  {
    auto file = owner.adopt_file(dropped);
    check(file.has_value(), "could not adopt second temporary file");
  }
  active.reset();
  check(::fcntl(dropped, F_GETFD) == -1 && errno == EBADF,
        "owner destruction did not drain last-handle cleanup");
  std::printf(
      "relocated FILE consumer round-trip, sync and close passed (%s)\n",
      pinned ? "named" : "development");
}

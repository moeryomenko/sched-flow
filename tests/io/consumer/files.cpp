#include <sched-flow/files.hpp>
#include <sched-flow/linux_uring.hpp>

#include <fcntl.h>
#include <liburing.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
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
unsigned fixed_submissions{};
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *ring) noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) noexcept {
  for (auto cursor = ring->sq.sqe_head; cursor != ring->sq.sqe_tail; ++cursor) {
    const auto opcode = ring->sq.sqes[cursor & ring->sq.ring_mask].opcode;
    if (opcode == IORING_OP_READ_FIXED || opcode == IORING_OP_WRITE_FIXED)
      ++fixed_submissions;
  }

  return __real_io_uring_submit(ring);
}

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
    owner.wait_until(timeout);
  if (!result)
    fail("file operation timed out");

  return std::move(*result);
}

struct fixed_completion {
  std::optional<io::transfer_result> value;
  std::optional<io::io_error> error;

  bool done() const { return value || error; }
  void wait(context &owner) const {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!done() && std::chrono::steady_clock::now() < deadline)
      owner.poll();

    check(done(), "clone access completion timed out");
  }
};

void check_pending_access(context &first, context &second, auto first_sender,
                          auto make_second_sender, bool conflict) {
  fixed_completion active, challenger;
  auto first_op = sf::execution::connect(
      std::move(first_sender), receiver{&active.value, &active.error});
  auto second_op = sf::execution::connect(
      make_second_sender(), receiver{&challenger.value, &challenger.error});
  const auto before = fixed_submissions;
  sf::execution::start(first_op);
  first.poll();

  check(fixed_submissions == before + 1 && !active.done(),
        "first fixed operation did not submit and stay pending");
  sf::execution::start(second_op);
  challenger.wait(second);

  check(!active.done(), "polling the second owner completed the first");

  const auto after = fixed_submissions;

  active.wait(first);
  check(active.value.has_value(), "first fixed operation failed");

  if (conflict) {
    check(after == before + 1 && !challenger.value && challenger.error &&
              challenger.error->code == std::errc::device_or_resource_busy &&
              challenger.error->effects == io::effect_state::none &&
              challenger.error->confirmed_bytes == 0 &&
              challenger.error->identity.native_id == 0,
          "overlapping fixed access reached native submission or lacked busy "
          "error");
    static_cast<void>(transfer(second, make_second_sender()));
    check(fixed_submissions == after + 1, "fixed access could not retry");
  } else {
    check(after == before + 2 && challenger.value && !challenger.error,
          "non-conflicting fixed access was not admitted");
  }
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

  auto ordinary = release ? context::start(release, build) : context::start();

  const fixed::fixed_registration_config slots{.files = 1, .buffers = 1};
  auto active =
      release ? context::start(release, build, slots) : context::start(slots);
  check(ordinary && active, "installed fixed startup failed");
  auto &owner = *active;

  const auto disabled = ordinary->register_buffer(0, *registration);
  check(!disabled && disabled.error() == std::errc::operation_not_supported,
        "version matching enabled registrations without opt-in");

  const auto excessive =
      context::start(fixed::fixed_registration_config{.files = 1000});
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

void clone_consumer(char const *release, char const *build, bool source_first) {
  namespace fixed = io::linux_uring;

  using namespace sched_flow::memory;

  auto baseline = release ? context::start(release, build) : context::start();

  auto development = context::start_development_probe();

  check(baseline && development, "could not start baseline fixtures");
  for (auto *owner : {&*baseline, &*development}) {
    const auto rejected = context::start_cloned(*owner);
    check(!rejected && rejected.error() == std::errc::operation_not_supported,
          "cloning started on an ineligible context");
  }

  root_account root;
  unit_slot first{root}, third{root};

  std::array first_bytes{std::byte{1}, std::byte{2}, std::byte{3}};

  std::array third_bytes{std::byte{4}, std::byte{5}, std::byte{6}};
  const std::array requests{
      reserve_request{&first, first_bytes, first_bytes.size()},
      reserve_request{&third, third_bytes, third_bytes.size()}};

  std::array<reservation, 2> reserved;
  check(root.configure(6, 1, 2) && root.try_reserve(requests, reserved),
        "could not reserve clone fixtures");
  auto first_access = reserved[0].materialize();
  auto third_access = reserved[1].materialize();

  const fixed::fixed_registration_config slots{.buffers = 3};
  auto started =
      release ? context::start(release, build, slots) : context::start(slots);
  check(started.has_value(), "named clone source failed startup");
  std::optional<context> source{std::move(*started)};
  const auto original_first = source->register_buffer(0, first_access);
  const auto original_third = source->register_buffer(2, third_access);
  check(original_first && original_third, "could not populate sparse source");

  auto cloned = context::start_cloned(*source);
  if (!cloned)
    std::fprintf(stderr, "named clone startup errno=%d\n",
                 cloned.error().value());
  check(cloned.has_value(), "named whole-table clone failed");
  std::optional<context> destination{std::move(*cloned)};
  const auto cloned_first = destination->cloned_buffer(0);
  const auto cloned_third = destination->cloned_buffer(2);
  const auto hole = destination->cloned_buffer(1);
  const auto outside = destination->cloned_buffer(3);
  check(cloned_first && cloned_third && *cloned_first != *original_first &&
            *cloned_third != *original_third && !hole &&
            hole.error() == std::errc::no_such_file_or_directory && !outside &&
            outside.error() == std::errc::invalid_argument &&
            !source->cloned_buffer(0) &&
            !destination->remove_buffer(*cloned_first) &&
            !destination->register_buffer(1, first_access) &&
            !destination->update_buffer(*cloned_third, first_access),
        "clone did not preserve holes, local generations or immutable table");
  const auto over_limit = context::start_cloned(*source);

  const auto chained = context::start_cloned(*destination);
  check(!over_limit &&
            over_limit.error() == std::errc::device_or_resource_busy &&
            !chained && chained.error() == std::errc::operation_not_supported,
        "shared registration bound was not enforced");

  auto *tmp = std::tmpfile();
  check(tmp, "could not create process-owned clone file");
  const auto first_fd = ::fcntl(::fileno(tmp), F_DUPFD_CLOEXEC, 0);
  const auto second_fd = ::fcntl(::fileno(tmp), F_DUPFD_CLOEXEC, 0);
  check(std::fclose(tmp) == 0 && first_fd >= 0 && second_fd >= 0,
        "could not own clone fixture descriptors");
  auto first_file = source->adopt_file(first_fd);

  auto second_file = destination->adopt_file(second_fd);
  check(first_file && second_file, "clone fixtures could not be adopted");

  {
    auto read_only =
        first_access.slice(0, first_bytes.size(), access_mode::read_only);
    check(read_only.has_value(), "could not slice clone fixture access");

    const auto reject_read = [&](auto token, auto const &access, auto code) {
      std::optional<io::transfer_result> success;

      std::optional<io::io_error> failure;
      auto rejected = sf::execution::connect(
          fixed::read_fixed_some_at(*second_file, token, access, 0),
          receiver{&success, &failure});
      sf::execution::start(rejected);
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!failure && !success &&
             std::chrono::steady_clock::now() < deadline)
        destination->poll();

      check(!success && failure && failure->code == code &&
                failure->effects == io::effect_state::none &&
                failure->identity.native_id == 0,
            "clone granted foreign-token or read-only memory access");
    };
    reject_read(*cloned_first, *read_only, std::errc::permission_denied);
    reject_read(*original_first, first_access, std::errc::invalid_argument);
  }

  // Verify content on both rings before the pending-access cases.
  const auto write = [&](context &owner, auto const &file, auto token,
                         auto const &access, auto offset) {
    check(
        transfer(owner, fixed::write_fixed_some_at(file, token, access, offset))
                .bytes == 3,
        "clone fixed write failed");
  };

  const auto read = [&](context &owner, auto const &file, auto token,
                        auto const &access, auto offset) {
    check(
        transfer(owner, fixed::read_fixed_some_at(file, token, access, offset))
                .bytes == 3,
        "clone fixed read failed");
  };

  write(*source, *first_file, *original_first, first_access, 0U);
  write(*destination, *second_file, *cloned_third, third_access, 3U);
  read(*destination, *second_file, *cloned_first, first_access, 3U);
  read(*source, *first_file, *original_third, third_access, 0U);

  check(first_bytes == std::array{std::byte{4}, std::byte{5}, std::byte{6}} &&
            third_bytes == std::array{std::byte{1}, std::byte{2}, std::byte{3}},
        "clone did not preserve shared bytes across fixed SQEs");

  {
    const auto alias = source->register_buffer(1, first_access);
    const auto left = first_access.slice(0, 2, access_mode::read_write);
    const auto overlap = first_access.slice(1, 2, access_mode::read_write);
    const auto right = first_access.slice(2, 1, access_mode::read_write);
    check(alias && left && overlap && right && !destination->cloned_buffer(1),
          "could not expose an independent source alias and access slices");
    // Both memory-writing reads are beyond EOF, even if the guard regresses.
    constexpr auto eof = 4096U;
    check_pending_access(
        *source, *destination,
        fixed::read_fixed_some_at(*first_file, *original_first, *left, eof),
        [&] {
          return fixed::read_fixed_some_at(*second_file, *cloned_first,
                                           *overlap, eof);
        },
        true);
    check_pending_access(
        *destination, *source,
        fixed::read_fixed_some_at(*second_file, *cloned_first, *overlap, eof),
        [&] {
          return fixed::write_fixed_some_at(*first_file, *alias, *left, 8);
        },
        true);
    check_pending_access(
        *source, *destination,
        fixed::write_fixed_some_at(*first_file, *original_first, *left, 8),
        [&] {
          return fixed::read_fixed_some_at(*second_file, *cloned_first,
                                           *overlap, eof);
        },
        true);
    check_pending_access(
        *source, *destination,
        fixed::read_fixed_some_at(*first_file, *original_first, *left, eof),
        [&] {
          return fixed::read_fixed_some_at(*second_file, *cloned_first, *right,
                                           eof);
        },
        false);
    check_pending_access(
        *destination, *source,
        fixed::write_fixed_some_at(*second_file, *cloned_first, *overlap, 16),
        [&] {
          return fixed::write_fixed_some_at(*first_file, *original_first, *left,
                                            8);
        },
        false);
  }

  auto &earlier = source_first ? source : destination;
  auto &later = source_first ? destination : source;

  if (!earlier || !later)
    fail("clone fixture context missing before teardown");

  auto &survivor = *later;

  auto &earlier_file = source_first ? first_file : second_file;
  auto &later_file = source_first ? second_file : first_file;
  const auto survivor_token = source_first ? *cloned_first : *original_first;
  {
    fixed_completion pending;

    auto op = sf::execution::connect(
        fixed::read_fixed_some_at(*later_file, survivor_token, first_access,
                                  4096),
        receiver{&pending.value, &pending.error});

    const auto before = fixed_submissions;

    sf::execution::start(op);

    survivor.poll();

    check(fixed_submissions == before + 1 && !pending.done(),
          "surviving ring did not hold an application-pending access");

    transfer<std::monostate>(*earlier, io::close(*earlier_file));

    earlier_file = {};

    earlier.reset();

    check(!pending.done(), "peer teardown delivered unrelated fixed access");
    pending.wait(survivor);
    check(pending.value && pending.value->bytes == 0,
          "surviving registration lost its pending fixed read");
  }

  read(survivor, *later_file, survivor_token, first_access, 0U);

  check(first_bytes == third_bytes, "first teardown invalidated surviving I/O");

  first_access.reset();

  third_access.reset();

  check(!first.idle() && !third.idle(),
        "first teardown released shared backing");

  transfer<std::monostate>(survivor, io::close(*later_file));

  later_file = {};

  later.reset();

  check(first.idle() && third.idle(), "last teardown did not release backing");

  std::printf("named CLONE passed (%s closed first)\n",
              source_first ? "source" : "destination");
}
} // namespace

int main(int argc, char **argv) {
  constexpr auto pinned_polling = std::identity{}(&context::start_polling);

  if (argc == 2 && std::string_view{argv[1]} == "clone") {
    clone_consumer(nullptr, nullptr, true);

    clone_consumer(nullptr, nullptr, false);

    return 0;
  }
  if (argc == 2 && std::string_view{argv[1]} == "fixed") {
    fixed_consumer(nullptr, nullptr);
    return 0;
  }
  if (argc == 4 && std::string_view{argv[1]} == "clone-pinned") {
    clone_consumer(argv[2], argv[3], true);
    clone_consumer(argv[2], argv[3], false);

    return 0;
  }
  if (argc == 4 && std::string_view{argv[1]} == "fixed-pinned") {
    fixed_consumer(argv[2], argv[3]);
    return 0;
  }

  auto refused = context::start("incorrect-release", "#unknown");
  check(!refused && refused.error() == std::errc::operation_not_supported,
        "incorrect kernel pin passed production startup");

  const bool pinned = argc == 4 && std::string_view{argv[1]} == "pinned";
  if (!pinned && (argc != 2 || std::string_view{argv[1]} != "capabilities"))
    return 2;

  const auto rejected_polling =
      pinned_polling("incorrect-release", "#unknown", {});
  check(!rejected_polling &&
            rejected_polling.error() == std::errc::operation_not_supported,
        "pinned polling accepted an incorrect kernel identity");

  const auto incompatible = context::start_polling_with_capabilities(
      {.sqpoll_idle = 1ms, .iopoll = true});
  check(!incompatible && incompatible.error() == std::errc::invalid_argument,
        "installed provider accepted conflicting polling modes");

  std::optional<context> active;

  auto started = pinned ? context::start(argv[2], argv[3]) : context::start();
  if (!started) {
    std::fprintf(stderr, "%s FILE startup failed: %d\n",
                 pinned ? "named" : "capability-only", started.error().value());
    return 1;
  }
  active.emplace(std::move(*started));
  auto &owner = *active;

  const auto polling = owner.polling();

  check(!polling.sqpoll && !polling.iopoll &&
            !polling.minimum_wait.completions &&
            !polling.batch_issuer_threads && !polling.batch_sq_entries &&
            !polling.batch_cq_entries && !polling.batch_bridge_entries &&
            !polling.control_workers && !polling.storage_workers,
        "installed normal provider activated an optional polling profile");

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
      pinned ? "named" : "capability-only");
}

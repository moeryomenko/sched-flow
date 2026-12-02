#include "ring.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <limits>
#include <optional>
#include <string_view>
#include <thread>

namespace {
std::optional<unsigned> effective_setup_flags;
bool request_short_enter = false;
bool saw_short_enter = false;
bool wrong_liburing_version = false;
std::optional<utsname> simulated_kernel;
} // namespace

// GNU-compatible --wrap requires the exact __real_ and __wrap_ names.
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_minor_version() noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_minor_version() noexcept {
  const int linked_version = __real_io_uring_minor_version();
  return wrong_liburing_version ? linked_version + 1 : linked_version;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_uname(utsname *) noexcept;
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_uname(utsname *kernel) noexcept {
  if (!simulated_kernel)
    return __real_uname(kernel);
  *kernel = *simulated_kernel;
  return 0;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_queue_init_params(unsigned entries, io_uring *ring,
                                  io_uring_params *params) noexcept;

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_queue_init_params(unsigned entries, io_uring *ring,
                                  io_uring_params *params) noexcept {
  const int result = __real_io_uring_queue_init_params(entries, ring, params);
  // Capture the output of the real call made by ring_owner, not another ring.
  effective_setup_flags =
      result == 0 ? std::optional{params->flags} : std::nullopt;
  return result;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *ring) noexcept;

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) noexcept {
  const auto pending = io_uring_sq_ready(ring);
  if (!request_short_enter || pending <= 1)
    return __real_io_uring_submit(ring);
  request_short_enter = false;
  const auto tail = ring->sq.sqe_tail;
  // Present just the first prepared entry to the real kernel. The production
  // owner sees one consumed shared-head entry and the remaining local suffix.
  ring->sq.sqe_tail -= pending - 1;
  const int result = __real_io_uring_submit(ring);
  ring->sq.sqe_tail = tail;
  saw_short_enter = result == 1;
  return result;
}

namespace {
using namespace sched_flow::io::uring;
using namespace std::chrono_literals;

void check(bool value, const char *reason) {
  if (!value) {
    std::fprintf(stderr, "%s\n", reason);
    std::abort();
  }
}

template <typename Result>
Result const &outcome(std::optional<transfer_outcome> const &value) {
  if (value) {
    if (const auto *result = std::get_if<Result>(&*value))
      return *result;
  }
  check(false, "unexpected transfer outcome");
  std::abort();
}

void adopt(void *context) noexcept { ++*static_cast<unsigned *>(context); }

class work_state final : public owner_work {
public:
  bool service_one(phase) noexcept override { return continuous; }

  bool pending() noexcept override {
    if (enter_park && !rendezvous_done) {
      rendezvous_done = true;
      enter_park->count_down();
      posted->wait();
      return false;
    }
    return continuous || (adopted && *adopted != 0);
  }

  std::optional<sched_flow::io::uring::clock::time_point>
  deadline() noexcept override {
    return end;
  }

  bool continuous = false;
  std::latch *enter_park = nullptr;
  std::latch *posted = nullptr;
  bool rendezvous_done = false;
  unsigned *adopted = nullptr;
  std::optional<sched_flow::io::uring::clock::time_point> end;
};

void transfer_done(void *context,
                   sched_flow::io::uring::transfer_outcome outcome) noexcept {
  auto &value = *static_cast<std::optional<transfer_outcome> *>(context);
  check(!value, "native transfer delivered twice");
  value = outcome;
}

void close_done(void *context,
                std::optional<sched_flow::io::io_error> error) noexcept {
  check(!error, "ordinary native close failed");
  ++*static_cast<unsigned *>(context);
}

void live_transfers(ring_owner &ring, native_service &service) {
  using namespace sched_flow::io;
  auto *file = std::tmpfile();
  check(file != nullptr, "could not create process-owned temporary file");
  const int fd = ::fcntl(::fileno(file), F_DUPFD_CLOEXEC, 0);
  check(std::fclose(file) == 0 && fd >= 0,
        "could not own temporary descriptor");
  native_resource resource;
  check(service.attach(resource, {fd, descriptor_kind::ordinary}),
        "could not attach temporary descriptor");

  const std::array first{std::byte{1}, std::byte{2}};
  const std::array second{std::byte{3}, std::byte{4}};
  std::optional<transfer_outcome> first_done, second_done, read_done;
  native_transfer a{resource, const_buffer{first}, 0, transfer_done,
                    &first_done};
  native_transfer b{resource, const_buffer{second}, first.size(), transfer_done,
                    &second_done};
  work_state work;
  work.continuous = true;
  auto drive = [&](auto settled) {
    const auto limit = sched_flow::io::uring::clock::now() + 1s;
    while (!settled() && sched_flow::io::uring::clock::now() < limit)
      static_cast<void>(ring.run_one(work));
    check(settled(), "live operation did not settle");
  };
  check(service.post(a) == start_result::accepted &&
            service.post(b) == start_result::accepted,
        "could not publish both writes");
  request_short_enter = true;
  drive([&] { return first_done && second_done; });
  check(saw_short_enter && outcome<transfer_result>(first_done).bytes == 2 &&
            outcome<transfer_result>(second_done).bytes == 2,
        "real short enter lost a write");

  std::array<std::byte, 4> target{};
  native_transfer read{resource, mutable_buffer{target}, 0, transfer_done,
                       &read_done};
  check(service.post(read) == start_result::accepted, "could not publish read");
  drive([&] { return read_done.has_value(); });
  check(outcome<transfer_result>(read_done).bytes == target.size() &&
            target == std::array{first[0], first[1], second[0], second[1]},
        "private provider did not read expected bytes");

  sched_flow::inplace_stop_source source;
  check(source.request_stop(), "could not request precommit stop");
  std::optional<transfer_outcome> stopped_read;
  native_transfer pre_stopped{resource,
                              mutable_buffer{target},
                              0,
                              transfer_done,
                              &stopped_read,
                              {.stop_token = source.get_token()}};
  check(service.post(pre_stopped) == start_result::accepted,
        "could not publish pre-stopped transfer");
  drive([&] { return stopped_read.has_value(); });
  check(stopped_read && std::holds_alternative<stopped>(*stopped_read),
        "precommit stop did not retire its registered callback");

  unsigned closes = 0;
  native_close release{resource, close_done, &closes};
  native_close joined{resource, close_done, &closes};
  check(service.reserve(release) && service.reserve(joined),
        "could not connect native close waiters");
  service.start(release);
  service.start(joined);
  drive([&] { return closes == 2; });
  check(::fcntl(fd, F_GETFD) == -1 && errno == EBADF && service.quiescent(),
        "close waiters returned before the descriptor was released");
  std::puts(
      "native temporary-file short submit, readback and joined close passed");
}

int provisioning(baseline_pin pin) {
  ring_owner invalid{ring_config{.entries = 1, .commands = 1, .budgets = {}}};
  const auto bad_config = invalid.start_development_probe();
  check(!bad_config && bad_config.error().stage == startup_stage::configuration,
        "invalid configuration reached native startup");
  ring_owner ring{{}};
  check(!ring.notify(), "notifier exposed before startup");
  const auto wrong_release = ring.start({"7.3.6-arch1-3", pin.kernel_build});
  check(!wrong_release &&
            wrong_release.error().stage == startup_stage::baseline_provisioning,
        "unprovisioned release accepted");
  const auto wrong_build = ring.start({pin.kernel_release, "#unknown"});
  check(!wrong_build &&
            wrong_build.error().stage == startup_stage::baseline_provisioning,
        "unprovisioned build accepted");
  simulated_kernel.emplace();
  std::snprintf(simulated_kernel->machine, sizeof(simulated_kernel->machine),
                "x86_64");
  std::snprintf(simulated_kernel->release, sizeof(simulated_kernel->release),
                "7.3.6-arch1-3");
  std::snprintf(simulated_kernel->version, sizeof(simulated_kernel->version),
                "%.*s", static_cast<int>(pin.kernel_build.size()),
                pin.kernel_build.data());
  const auto matching_wrong_release =
      ring.start({simulated_kernel->release, simulated_kernel->version});
  check(!matching_wrong_release && matching_wrong_release.error().stage ==
                                       startup_stage::baseline_provisioning,
        "caller matching an unqualified host release passed");
  std::snprintf(simulated_kernel->release, sizeof(simulated_kernel->release),
                "%.*s", static_cast<int>(pin.kernel_release.size()),
                pin.kernel_release.data());
  std::snprintf(simulated_kernel->version, sizeof(simulated_kernel->version),
                "#different build of the named release");
  const auto matching_wrong_build =
      ring.start({simulated_kernel->release, simulated_kernel->version});
  check(!matching_wrong_build && matching_wrong_build.error().stage ==
                                     startup_stage::baseline_provisioning,
        "caller matching an unqualified host build passed");
  simulated_kernel.reset();
  check(!ring.notify(), "notifier exposed after startup failure");
  check(ring.try_close() == close_result::closed,
        "failed startup retained an obligation");
  std::puts("incorrect release and build refused");
  return 0;
}

int native(std::optional<baseline_pin> pin) {
  if (pin) {
    ring_owner mismatch{{}};
    wrong_liburing_version = true;
    const auto wrong_version = mismatch.start(*pin);
    wrong_liburing_version = false;
    check(
        !wrong_version &&
            wrong_version.error().stage == startup_stage::liburing_identity &&
            !mismatch.notify() && mismatch.try_close() == close_result::closed,
        "named startup did not reject the mismatched linked liburing version");
    std::puts("incorrect linked liburing version refused");
  }
  ring_owner refused{
      ring_config{.entries = std::numeric_limits<unsigned>::max(),
                  .commands = 1,
                  .budgets = {}}};
  const auto invalid_depth = refused.start_development_probe();
  check(!invalid_depth && invalid_depth.error().stage == startup_stage::setup &&
            invalid_depth.error().native_error > 0 && !effective_setup_flags &&
            !refused.notify() && refused.try_close() == close_result::closed,
        "failed native setup did not unwind");

  ring_owner ring{{}};
  device_group device{{8, 4096}, {&ring}};
  native_service service{ring, device};
  const auto started = pin ? ring.start(*pin) : ring.start_development_probe();
  if (!started) {
    const auto error = started.error();
    std::fprintf(
        stderr, "native startup refused: stage=%d errno=%d opcode=%d\n",
        static_cast<int>(error.stage), error.native_error, error.opcode);
    return 1;
  }
  check(started->development == !pin && !started->zero_copy_send,
        "incorrect startup provenance or optional profile enabled");
  if (!effective_setup_flags) {
    std::fputs("successful native setup not captured\n", stderr);
    std::abort();
  }
  std::fprintf(stderr, "startup manifest flags=0x%x; liburing returned=0x%x\n",
               started->setup_flags, *effective_setup_flags);
  check(started->setup_flags == *effective_setup_flags,
        "startup manifest does not report the effective setup flags");
  std::printf("%s: %s %s, liburing=%d.%d flags=0x%x features=0x%x\n",
              pin ? "pinned" : "development", started->kernel.release,
              started->kernel.version, started->liburing_major,
              started->liburing_minor, started->setup_flags, started->features);
  for (std::size_t i = 0; i != mandatory_opcodes.size(); ++i) {
    check(started->supported[i], "mandatory opcode not probed");
    std::printf("opcode %d supported\n", mandatory_opcodes[i]);
  }

  // Publish from another thread in the final park predicate, after the native
  // checks and mailbox recheck. The active poll must retain the wake for wait.
  unsigned calls = 0;
  command record{adopt, &calls};
  std::latch enter_park{1};
  std::latch posted{1};
  work_state work;
  work.enter_park = &enter_park;
  work.posted = &posted;
  work.adopted = &calls;
  work.end = sched_flow::io::uring::clock::now() + 1s;
  std::jthread producer{[&] {
    enter_park.wait();
    check(ring.post(record), "park-racing post rejected");
    posted.count_down();
  }};
  check(ring.run_one(work) == turn_result::wake, "park-racing wake lost");
  producer.join();
  check(ring.run_one(work) == turn_result::active && calls == 1,
        "park-racing command was not adopted");

  // Pending local work keeps the owner out of the wait path. Servicing a real
  // deferred wake CQE in that state requires nonblocking GETEVENTS progress.
  work.continuous = true;
  const auto wakes = ring.wake_events();
  std::jthread notifier{
      [&] { check(ring.notify(), "remote notify rejected"); }};
  notifier.join();
  for (unsigned i = 0; i != 256; ++i) {
    check(ring.run_one(work) == turn_result::active,
          "continuous local work allowed park");
  }
  check(ring.wake_events() > wakes,
        "deferred wake CQE starved under continuous work");

  work.continuous = false;
  work.adopted = nullptr;
  work.end = sched_flow::io::uring::clock::now() + 2ms;
  auto result = ring.run_one(work);
  if (result == turn_result::active) {
    result = ring.run_one(work);
  }
  check(result == turn_result::deadline, "one-completion wait missed timeout");

  live_transfers(ring, service);

  command last{adopt, &calls};
  check(ring.post(last), "final command rejected before seal");
  ring.seal_commands();
  check(!ring.post(record), "sealed command gate accepted publication");
  check(ring.try_close() == close_result::commands_pending,
        "closed with pending command");
  work.end = std::nullopt;
  check(ring.run_one(work) == turn_result::active && calls == 2,
        "accepted command was not drained after seal");

  auto closing = ring.try_close();
  for (unsigned i = 0; i != 256 && closing == close_result::native_pending;
       ++i) {
    closing = ring.try_close();
  }
  check(closing == close_result::closed && !ring.notify() &&
            ring.try_close() == close_result::closed,
        "wake poll, cancellation or notifier failed to retire");
  std::puts(
      "native wake publication, deferred progress, deadline and close passed");
  return 0;
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 4 && std::string_view{argv[1]} == "provisioning") {
    return provisioning({argv[2], argv[3]});
  }
  if (argc == 2 && std::string_view{argv[1]} == "local") {
    return native(std::nullopt);
  }
  if (argc == 4 && std::string_view{argv[1]} == "pinned") {
    return native(baseline_pin{argv[2], argv[3]});
  }
  return 2;
}

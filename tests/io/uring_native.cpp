#include "ring.hpp"
#include <sched-flow/memory/resource.hpp>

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
#include <vector>

namespace {
std::optional<unsigned> effective_setup_flags;
bool request_short_enter = false;
bool saw_short_enter = false;
bool wrong_liburing_version = false;
bool hide_resource_tags = false;
bool fail_setup = false;
bool observe_fixed = false;
unsigned fixed_file_writes = 0;
unsigned fixed_buffer_reads = 0;
unsigned fixed_buffer_writes = 0;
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
  if (fail_setup)
    return -ENOSYS;
  const int result = __real_io_uring_queue_init_params(entries, ring, params);
  // Capture the output of the real call made by ring_owner, not another ring.
  effective_setup_flags =
      result == 0 ? std::optional{params->flags} : std::nullopt;
  if (!result && hide_resource_tags)
    params->features &= ~static_cast<unsigned>(IORING_FEAT_RSRC_TAGS);
  return result;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *ring) noexcept;

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) noexcept {
  if (observe_fixed) {
    for (auto cursor = ring->sq.sqe_head; cursor != ring->sq.sqe_tail;
         ++cursor) {
      const auto &sqe = ring->sq.sqes[cursor & ring->sq.ring_mask];
      if (sqe.opcode == IORING_OP_WRITE && (sqe.flags & IOSQE_FIXED_FILE) &&
          sqe.fd == 0)
        ++fixed_file_writes;
      if (sqe.opcode == IORING_OP_READ_FIXED && sqe.buf_index == 0)
        ++fixed_buffer_reads;

      if (sqe.opcode == IORING_OP_WRITE_FIXED && sqe.buf_index == 0)
        ++fixed_buffer_writes;
    }
  }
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

int owned_file() {
  char path[] = "./sched-flow-native-XXXXXX";
  const int fd = ::mkostemp(path, O_CLOEXEC);
  check(fd >= 0 && ::unlink(path) == 0, "could not own temporary descriptor");

  return fd;
}

void live_fixed(ring_owner &ring, native_service &service) {
  using namespace sched_flow::io;

  using namespace sched_flow::memory;

  const int a_fd = owned_file();

  const int b_fd = owned_file();

  native_resource a, b;
  check(service.attach(a, {a_fd, descriptor_kind::ordinary}) &&
            service.attach(b, {b_fd, descriptor_kind::ordinary}),
        "could not attach fixed-file fixtures");

  auto &table = ring.fixed();

  const auto a_key = table.register_file(0, a);
  check(a_key.has_value(), "fixed file install failed");

  root_account root;
  unit_slot slot{root};

  scheduler_resource backing;
  std::vector<std::byte, allocator<std::byte>> bytes(
      8, std::byte{}, allocator<std::byte>{backing});
  check(backing.fixed_available() &&
            backing.origin(bytes.data()) == allocation_origin::slab,
        "fixed buffer fixture did not use slab backing");
  const std::array requests{reserve_request{&slot, bytes, bytes.size()}};

  std::array<reservation, 1> reserved;
  check(root.configure(bytes.size(), 1, 1).has_value() &&
            root.try_reserve(requests, reserved).has_value(),
        "fixed buffer fixture allocation failed");
  auto whole = reserved.front().materialize();
  auto region = whole.slice(2, 4, access_mode::read_write);
  auto slice = whole.slice(3, 2, access_mode::read_write);
  auto outside = whole.slice(5, 2, access_mode::read_write);
  check(region && slice && outside, "could not slice fixture");
  const auto buffer = table.register_buffer(0, *region);
  check(buffer.has_value(), "fixed buffer install failed");

  work_state work;

  work.continuous = true;

  auto drive = [&](auto settled) {
    const auto limit = sched_flow::io::uring::clock::now() + 1s;
    while (!settled() && sched_flow::io::uring::clock::now() < limit)
      static_cast<void>(ring.run_one(work));

    check(settled(), "live fixed operation did not settle");
  };
  auto settled_transfer = [&](native_transfer &operation, auto &result) {
    check(service.post(operation) == start_result::accepted,
          "fixed operation not accepted");
    drive([&] { return result.has_value(); });
  };

  const std::array source{std::byte{21}, std::byte{42}};

  observe_fixed = true;

  std::optional<transfer_outcome> written, read, bad, stale, replacement_write;
  native_transfer write{a, const_buffer{source}, 0, transfer_done, &written};
  settled_transfer(write, written);
  check(outcome<transfer_result>(written).bytes == source.size(),
        "fixed-file write failed");

  native_transfer fixed_read{a, *buffer,       *slice, operation_kind::read,
                             0, transfer_done, &read};
  settled_transfer(fixed_read, read);
  check(outcome<transfer_result>(read).bytes == source.size() &&
            bytes[3] == source[0] && bytes[4] == source[1] &&
            bytes[2] == std::byte{} && bytes[5] == std::byte{},
        "fixed-buffer read did not respect slice");

  native_transfer out_of_range{a, *buffer,       *outside, operation_kind::read,
                               0, transfer_done, &bad};
  settled_transfer(out_of_range, bad);
  check(outcome<io_error>(bad).effects == effect_state::none,
        "out-of-range slice acquired native effects");

  const auto replaced = table.update_buffer(*buffer, *region);
  check(replaced && *replaced != *buffer,
        "fixed-buffer generation not updated");
  native_transfer stale_read{a, *buffer,       *slice, operation_kind::read,
                             0, transfer_done, &stale};
  settled_transfer(stale_read, stale);
  check(outcome<io_error>(stale).effects == effect_state::none,
        "stale buffer token acquired native effects");

  const auto b_key = table.update_file(*a_key, b);
  check(b_key && *b_key != *a_key && !table.remove_file(*a_key),
        "fixed-file update did not invalidate the old generation");

  native_transfer write_replacement{b,
                                    *replaced,
                                    *slice,
                                    operation_kind::write,
                                    0,
                                    transfer_done,
                                    &replacement_write};
  settled_transfer(write_replacement, replacement_write);

  std::array<std::byte, 2> replacement_bytes{};

  std::optional<transfer_outcome> replacement_read;
  native_transfer read_replacement{b, mutable_buffer{replacement_bytes}, 0,
                                   transfer_done, &replacement_read};
  settled_transfer(read_replacement, replacement_read);
  check(outcome<transfer_result>(replacement_write).bytes == source.size() &&
            outcome<transfer_result>(replacement_read).bytes == source.size() &&
            replacement_bytes == source,
        "fixed-buffer write missed replacement descriptor");

  observe_fixed = false;

  check(fixed_file_writes == 1 && fixed_buffer_reads == 1 &&
            fixed_buffer_writes == 1,
        "real submit missed a fixed SQE or submitted invalid slices");
  std::printf("live fixed SQEs: file-write=%u buffer-read=%u buffer-write=%u\n",
              fixed_file_writes, fixed_buffer_reads, fixed_buffer_writes);

  outside->reset();

  region->reset();

  slice->reset();

  whole.reset();

  check(!slot.idle() &&
            backing.origin(bytes.data()) == allocation_origin::slab &&
            bytes[3] == source[0] && bytes[4] == source[1],
        "registered backing was released while still registered");

  check(table.remove_buffer(*replaced).has_value(),
        "fixed-buffer removal not accepted");

  check(!slot.idle() &&
            backing.origin(bytes.data()) == allocation_origin::slab &&
            bytes[3] == source[0] && bytes[4] == source[1],
        "registered backing was released before the retirement event");
  drive([&] { return slot.idle(); });

  check(bytes[3] == source[0] && bytes[4] == source[1],
        "fixed buffer contents changed during retirement");

  unsigned closes = 0;
  native_close release_a{a, close_done, &closes};
  native_close release_b{b, close_done, &closes};
  check(service.reserve(release_a) && service.reserve(release_b),
        "could not reserve fixed close waiters");
  service.start(release_a);
  service.start(release_b);

  drive([&] { return closes == 2; });
  check(::fcntl(a_fd, F_GETFD) == -1 && errno == EBADF &&
            ::fcntl(b_fd, F_GETFD) == -1 && errno == EBADF &&
            !table.remove_file(*b_key) && service.quiescent(),
        "fixed file close left an fd or registered generation live");
  std::puts("fixed-file/buffer update, checked slice and close passed");
}

void live_transfers(ring_owner &ring, native_service &service) {
  using namespace sched_flow::io;

  const int fd = owned_file();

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

int provisioning() {
  ring_owner invalid{ring_config{.entries = 1, .commands = 1, .budgets = {}}};
  const auto bad_config = invalid.start_development_probe();
  check(!bad_config && bad_config.error().stage == startup_stage::configuration,
        "invalid configuration reached native startup");

  ring_owner ring{{}};
  check(!ring.notify(), "notifier exposed before startup");

  simulated_kernel.emplace();
  std::snprintf(simulated_kernel->machine, sizeof(simulated_kernel->machine),
                "synthetic");
  std::snprintf(simulated_kernel->release, sizeof(simulated_kernel->release),
                "8.0-portable-test");
  std::snprintf(simulated_kernel->version, sizeof(simulated_kernel->version),
                "#synthetic-build");
  const baseline_pin actual{simulated_kernel->release,
                            simulated_kernel->version};

  for (const auto mismatched :
       {baseline_pin{"wrong release", actual.kernel_build},
        baseline_pin{actual.kernel_release, "wrong build"}, baseline_pin{}}) {
    const auto rejected = ring.start(mismatched);
    check(!rejected &&
              rejected.error().stage == startup_stage::baseline_provisioning,
          "mismatched caller pin reached native setup");
  }

  fail_setup = true;
  for (auto result : {ring.start(actual), ring.start()}) {
    check(!result && result.error().stage == startup_stage::setup &&
              result.error().native_error == ENOSYS,
          "matching or omitted caller pin did not reach native setup");
  }
  fail_setup = false;

  simulated_kernel.reset();

  check(!ring.notify(), "notifier exposed after startup failure");
  check(ring.try_close() == close_result::closed,
        "failed startup retained an obligation");

  std::puts("incorrect release and build refused");

  return 0;
}

int native(std::optional<baseline_pin> pin, bool fixed = false) {
  const fixed_config config = fixed ? fixed_config{1, 1} : fixed_config{};
  if (fixed) {
    ring_owner unsupported{{.budgets = {}, .fixed = config}};

    hide_resource_tags = true;

    const auto rejected =
        pin ? unsupported.start(*pin) : unsupported.start_development_probe();

    hide_resource_tags = false;
    check(!rejected && rejected.error().stage == startup_stage::features &&
              rejected.error().native_error == EOPNOTSUPP &&
              !unsupported.notify() &&
              unsupported.try_close() == close_result::closed,
          "fixed startup exposed a ring without resource tags");
  }
  sched_flow::memory::root_account root;
  sched_flow::memory::unit_slot resident{root};

  std::array<std::byte, 8> resident_bytes{};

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

  ring_owner ring{{.budgets = {}, .fixed = config}};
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
  check(started->development == !pin && !started->zero_copy_send &&
            !started->cloned_buffers,
        "incorrect startup provenance or optional profile enabled");
  check(started->fixed.files == config.files &&
            started->fixed.buffers == config.buffers,
        "incorrect runtime fixed profile manifest");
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

  // An external publication can arrive after the caller's scan. The turn
  // which drains its CQE must return for a rescan even when pending() is false.
  std::latch notify_at_park{1};

  std::latch notification_posted{1};

  work_state rescan;

  rescan.enter_park = &notify_at_park;
  rescan.posted = &notification_posted;
  rescan.end = sched_flow::io::uring::clock::now() + 1s;

  std::jthread late_notifier{[&] {
    notify_at_park.wait();

    check(ring.notify(), "park-racing notification rejected");

    notification_posted.count_down();
  }};
  check(ring.run_one(rescan) == turn_result::wake,
        "park-racing notification did not reach the poll");

  late_notifier.join();

  const auto wakes_before_rescan = ring.wake_events();

  rescan.end = sched_flow::io::uring::clock::now();

  check(ring.run_one(rescan) == turn_result::active &&
            ring.wake_events() > wakes_before_rescan,
        "consumed notification did not request a rescan");

  live_transfers(ring, service);
  if (fixed) {
    live_fixed(ring, service);

    using namespace sched_flow::memory;

    const std::array requests{
        reserve_request{&resident, resident_bytes, resident_bytes.size()}};

    std::array<reservation, 1> reserved;
    check(root.configure(resident_bytes.size(), 1, 1).has_value() &&
              root.try_reserve(requests, reserved).has_value() &&
              ring.fixed().register_buffer(0, reserved[0].materialize()) &&
              !resident.idle(),
          "ring failed to retain registered backing for teardown");
  }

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

  check(closing == close_result::closed && resident.idle() && !ring.notify() &&
            ring.try_close() == close_result::closed,
        "wake poll, cancellation or notifier failed to retire");

  std::puts(
      "native wake publication, deferred progress, deadline and close passed");

  return 0;
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view{argv[1]} == "provisioning") {
    return provisioning();
  }
  if (argc == 2 && std::string_view{argv[1]} == "local") {
    return native(std::nullopt);
  }
  if (argc == 4 && std::string_view{argv[1]} == "pinned") {
    return native(baseline_pin{argv[2], argv[3]});
  }
  if (argc == 2 && std::string_view{argv[1]} == "fixed-local") {
    return native(std::nullopt, true);
  }
  if (argc == 4 && std::string_view{argv[1]} == "fixed-pinned") {
    return native(baseline_pin{argv[2], argv[3]}, true);
  }

  return 2;
}

#include "audit.hpp"
#include "native-audit.hpp"

#include <sched-flow/runtime.hpp>
#include <sched-flow/static-connect.hpp>

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error "The STATIC runtime consumer must compile without exceptions"
#endif

namespace sf = sched_flow;
namespace ex = sf::execution;
namespace fl = sf::flow;
using namespace std::chrono_literals;
using static_test::check;
using static_test::native_snapshot;
using static_test::snapshot;
using static_test::unchanged;

namespace {

bool native_unavailable(const sf::initialization_error &error) {
  return error.field == sf::runtime_field::native_io &&
         (error.cause == sf::initialization_failure::unsupported ||
          error.native_status == EPERM || error.native_status == EACCES ||
          error.native_status == ENOSYS || error.native_status == EOPNOTSUPP);
}

void report_unavailable(const sf::initialization_error &error) {
  std::fprintf(stderr,
               "Native runtime unavailable: cause=%u field=%u errno=%d "
               "provider_stage=%d\n",
               static_cast<unsigned>(error.cause),
               static_cast<unsigned>(error.field), error.native_status,
               error.provider_stage);
}

struct fixture {
  sf::memory::root_account root;
  sf::memory::reclamation_domain reclamation;
  sf::runtime_control control;
  sf::runtime_config config;
  sf::runtime_layout layout;
  std::unique_ptr<void, decltype(&std::free)> bytes{nullptr, &std::free};

  fixture(sf::runtime_agent_mode mode, std::string_view release,
          std::string_view build)
      : config{.agent_mode = mode,
               .cpu = ::sched_getcpu(),
               .authorized_threads =
                   mode == sf::runtime_agent_mode::runtime_owned ? 3U : 0U,
               .kernel_release = release,
               .kernel_build = build,
               .development_probe = release.empty(),
               .storage = {.account = &root, .reclamation = &reclamation},
               .control = &control} {
    check(config.cpu >= 0);
    if (mode == sf::runtime_agent_mode::caller_driven) {
      cpu_set_t affinity{};
      CPU_SET(config.cpu, &affinity);
      check(::sched_setaffinity(0, sizeof(affinity), &affinity) == 0);
    }

    const auto before = snapshot();
    const auto native_before = native_snapshot();
    check(root.configure(64, 64, 1).has_value());
    check(reclamation.start({0, 1}).has_value());
    auto plan = sf::runtime_requirements(config);
    check(plan.has_value());
    layout = *plan;
    check(layout.threads == config.authorized_threads &&
          layout.notifier_descriptors == 1 && layout.file_descriptors == 2 &&
          layout.ring_entries == 8 && layout.control_bytes == sizeof(control) &&
          layout.control_alignment == alignof(sf::runtime_control));
    unchanged(before);
    check(native_snapshot() == native_before);

    // Explicit caller purchase. The library sees only the exact byte span.
    void *backing{};
    check(::posix_memalign(&backing, layout.alignment, layout.bytes + 1) == 0);
    bytes.reset(backing);
    config.backing = {static_cast<std::byte *>(backing), layout.bytes};
  }

  ~fixture() {
    const auto before = snapshot();
    check(control.idle());
    check(reclamation.finish().has_value());
    unchanged(before);
  }
};

void check_released(static_test::native_calls before, bool ready) {
  const auto after = native_snapshot();
  check(after.mapping == before.mapping && after.unmapping == before.unmapping);
  check(after.notifier_attempt - before.notifier_attempt <= 1 &&
        after.ring_attempt - before.ring_attempt <= 1);
  check(after.notifier_open - before.notifier_open ==
            after.notifier_close - before.notifier_close &&
        after.ring_open - before.ring_open ==
            after.ring_close - before.ring_close);
  if (ready) {
    check(after.notifier_open == before.notifier_open + 1 &&
          after.ring_open == before.ring_open + 1);
  }
}

void validate_backing(fixture &test) {
  const auto before = snapshot();
  const auto native_before = native_snapshot();
  auto config = test.config;
  using cause = sf::initialization_failure;
  const auto reject = [&](cause error, sf::runtime_field field) {
    const auto result = sf::make_runtime(config);
    check(!result && result.error().cause == error &&
          result.error().field == field && test.control.idle());
  };
  ++config.authorized_threads;
  reject(cause::invalid_configuration, sf::runtime_field::agent_mode);
  config = test.config;
  config.backing = config.backing.first(config.backing.size() - 1);
  reject(cause::short_backing, sf::runtime_field::backing);
  config.backing = {test.config.backing.data() + 1, test.layout.bytes};
  reject(cause::misaligned_backing, sf::runtime_field::backing);
  config = test.config;
  config.control = std::construct_at(
      reinterpret_cast<sf::runtime_control *>(config.backing.data()));
  reject(cause::overlapping_backing, sf::runtime_field::backing);
  std::destroy_at(config.control);
  unchanged(before);
  check(native_snapshot() == native_before);
}

bool unwind(fixture &test) {
  validate_backing(test);
  auto config = test.config;
  if (test.layout.threads) {
    constexpr std::array fields{sf::runtime_field::cpu,
                                sf::runtime_field::retirement,
                                sf::runtime_field::native_io};
    for (unsigned started = 0; started < fields.size(); ++started) {
      const auto before = snapshot();
      const auto native_before = native_snapshot();
      static_test::fail_thread_attempt(before.thread_attempt + started + 1);
      const auto failed = sf::make_runtime(config);
      static_test::fail_thread_attempt(0);
      check(!failed &&
            failed.error().cause ==
                sf::initialization_failure::native_failure &&
            failed.error().native_status == EAGAIN &&
            failed.error().field == fields[started] && test.control.idle());
      unchanged(before, started, started, 1);
      check(native_snapshot() == native_before);
    }
  }

  for (const auto failure : {static_test::setup_failure::notifier,
                             static_test::setup_failure::ring}) {
    const auto before = snapshot();
    const auto native_before = native_snapshot();
    static_test::fail_setup(failure);
    const auto failed = sf::make_runtime(config);
    static_test::fail_setup(static_test::setup_failure::none);
    check(!failed &&
          failed.error().cause == sf::initialization_failure::native_failure &&
          failed.error().native_status == EMFILE &&
          failed.error().field == sf::runtime_field::native_io &&
          failed.error().provider_stage >= 0 && test.control.idle());
    unchanged(before, test.layout.threads, test.layout.threads);
    auto want = native_before;
    ++want.notifier_attempt;
    if (failure == static_test::setup_failure::ring) {
      ++want.notifier_open;
      ++want.notifier_close;
      ++want.ring_attempt;
    }
    check(native_snapshot() == want);
  }

  using step = sf::runtime_startup_step;
  constexpr std::array steps{step::bind_control, step::start_cpu,
                             step::start_retirement, step::start_io,
                             step::ready_io};
  constexpr std::array fields{
      sf::runtime_field::control, sf::runtime_field::cpu,
      sf::runtime_field::retirement, sf::runtime_field::native_io,
      sf::runtime_field::native_io};
  config.checkpoint = +[](void *context, step current) noexcept {
    return current == *static_cast<const step *>(context) ? ECANCELED : 0;
  };
  for (unsigned index = 0; index != steps.size(); ++index) {
    auto current = steps[index];
    config.checkpoint_context = &current;
    const auto before = snapshot();
    const auto native_before = native_snapshot();
    const auto failed = sf::make_runtime(config);
    check(!failed && test.control.idle());
    const auto started = std::min<std::size_t>(index, test.layout.threads);
    unchanged(before, started, started);
    check_released(native_before, false);
    if (current == step::ready_io && native_unavailable(failed.error())) {
      report_unavailable(failed.error());
      std::puts(
          "Pre-publication startup fault checks passed; ready_io unavailable");
      return false;
    }
    check(failed.error().native_status == ECANCELED &&
          failed.error().provider_stage == -1 &&
          failed.error().field == fields[index]);
    if (current == step::ready_io)
      check_released(native_before, true);
  }
  std::puts("Startup rejection and partial agent/provider unwind checked");
  return true;
}

void drive_to_retirement(sf::runtime &runtime) {
  constexpr std::array lanes{sf::runtime_lane::cpu, sf::runtime_lane::io,
                             sf::runtime_lane::retirement};
  std::array<bool, lanes.size()> retired{};
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!retired[0] || !retired[1] || !retired[2]) {
    for (std::size_t i = 0; i != lanes.size(); ++i) {
      if (!retired[i]) {
        const auto result = runtime.drive(lanes[i], 4);
        check(result != sf::runtime_progress::wrong_agent);
        retired[i] = result == sf::runtime_progress::retired;
      }
    }
    check(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
}

enum class outcome : std::uint8_t { pending, value, stopped, busy, capacity };

struct schedule_receiver {
  using receiver_concept = ex::receiver_t;
  std::atomic<outcome> *result;
  std::latch *entered{};
  std::latch *resume{};

  void set_value() && noexcept {
    record(outcome::value);
    if (entered) {
      entered->count_down();
      resume->wait();
    }
  }
  void set_stopped() && noexcept { record(outcome::stopped); }
  void set_error(ex::fixed_pool_error error) && noexcept {
    record(error == ex::fixed_pool_error::busy ? outcome::busy
                                               : outcome::capacity);
  }
  void set_error(sf::runtime_error error) && noexcept {
    check(error == sf::runtime_error::busy ||
          error == sf::runtime_error::capacity);
    record(error == sf::runtime_error::busy ? outcome::busy
                                            : outcome::capacity);
  }

private:
  void record(outcome next) noexcept {
    check(result->exchange(next) == outcome::pending);
  }
};

template <class Sender> struct slot {
  static constexpr auto need =
      *ex::static_connection_requirements<Sender, schedule_receiver>();
  alignas(need.alignment) std::array<std::byte, need.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  std::optional<ex::static_operation> op;
  std::atomic<outcome> result{outcome::pending};

  void submit(Sender const &sender, std::latch *entered = nullptr,
              std::latch *resume = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
      op.reset();
      check(storage.idle());
      result = outcome::pending;
      auto prepared = ex::try_prepare_static_connection(
          storage, Sender{sender}, schedule_receiver{&result, entered, resume});
      check(prepared.has_value());
      op.emplace(std::move(*prepared));
      ex::start(*op);
      check(std::chrono::steady_clock::now() < deadline);
      if (result != outcome::busy)
        return;
      std::this_thread::yield();
    } while (true);
  }
};

struct coordinator {
  pthread_t handle{};
  std::atomic<sf::runtime *> runtime{};
  std::latch joining{1};
  sf::runtime_join result{};

  void start() {
    check(::pthread_create(
              &handle, nullptr,
              +[](void *p) -> void * {
                auto &self = *static_cast<coordinator *>(p);
                self.runtime.wait(nullptr);
                self.joining.count_down();
                self.result = self.runtime.load()->join();
                return nullptr;
              },
              this) == 0);
  }
  void begin(sf::runtime &owner) {
    runtime = &owner;
    runtime.notify_one();
    joining.wait();
  }
  void finish() {
    check(::pthread_join(handle, nullptr) == 0);
    check(result == sf::runtime_join::joined);
  }
};

struct flow_result {
  unsigned deliveries{};
  unsigned cleanup{};
  sf::memory::lease retained;
  fl::outcome read{};
  std::size_t transferred{};

  auto receiver() noexcept -> sf::runtime_flow_completion {
    return {this, +[](void *context, sf::runtime_flow_result result) noexcept {
              auto &self = *static_cast<flow_result *>(context);
              check(++self.deliveries == 1 && result.future.size() == 1 &&
                    result.nodes.size() == 2 &&
                    result.file_close_errors.size() == 1 &&
                    !result.file_close_errors[0]);
              self.read = result.nodes[0].outcome;
              if (const auto *transfer = std::get_if<sf::io::transfer_result>(
                      &result.nodes[0].detail))
                self.transferred = transfer->bytes;
              self.retained = std::move(result.future[0]);
            }};
  }
};

struct file_flow {
  alignas(64) std::array<std::byte, 64> bytes{};
  sf::memory::unit_slot unit;
  flow_result result;
  int fd{};

  explicit file_flow(sf::memory::root_account &root) : unit(root) {
    fd = ::memfd_create("sched-flow STATIC test", MFD_CLOEXEC);
    std::array<std::byte, 64> data;
    data.fill(std::byte{0x2a});
    check(fd >= 0 && ::pwrite(fd, data.data(), data.size(), 0) ==
                         static_cast<ssize_t>(data.size()));
  }

  auto submit(sf::runtime &runtime) {
    constexpr fl::route io_route{fl::domain::io, 0, 0};
    constexpr fl::route control_route{fl::domain::control, 0, 0};
    const std::array accesses{
        fl::access{0, 0, 64, sf::memory::access_mode::read_write}};
    const std::array nodes{
        fl::node{io_route, accesses},
        fl::node{control_route, {}, fl::stage_kind::cleanup}};
    const std::array edges{fl::edge{0, 1, fl::dependency::after_terminal}};
    const std::array<sf::runtime_stage, 2> stages{
        sf::runtime_file_stage{sf::runtime_file_action::read_exactly, 0, 0},
        sf::runtime_task_stage{
            &result, +[](void *state, fl::node_id, const fl::stage &) noexcept {
              check(++static_cast<flow_result *>(state)->cleanup == 1);
              return fl::outcome::success;
            }}};
    const std::array promises{
        sf::memory::reserve_request{&unit, bytes, 64, 64}};
    auto file = sf::runtime_file::inspect(fd);
    check(file.has_value());
    const std::array files{*file};
    return runtime.try_submit({nodes, edges, {}, promises}, stages, files,
                              result.receiver());
  }
};

void saturate_and_close(fixture &test, sf::runtime_owner &owner,
                        coordinator *external) {
  auto late = owner->when_quiescent();
  const auto before = snapshot();
  const auto native_before = native_snapshot();
  const auto cpu = ex::schedule(owner->task_scheduler());
  const auto io = owner->io_scheduler().schedule_after(1h);
  const bool owned = test.layout.threads != 0;
  std::latch entered{1};
  std::latch resume{1};
  slot<decltype(ex::schedule(owner->task_scheduler()))> active_cpu;
  if (owned) {
    active_cpu.submit(cpu, &entered, &resume);
    entered.wait();
  }
  constexpr std::size_t capacity = 8;
  check(test.layout.cpu_application_slots == capacity &&
        test.layout.io_application_slots == capacity &&
        test.layout.quiescence_slots == capacity);
  std::array<slot<decltype(ex::schedule(owner->task_scheduler()))>,
             capacity + 1>
      cpu_queue;
  std::array<slot<decltype(owner->io_scheduler().schedule())>, capacity + 1>
      io_queue;
  std::array<slot<decltype(late)>, capacity + 1> observers;
  for (std::size_t i = 0; i <= capacity; ++i) {
    cpu_queue[i].submit(cpu);
    io_queue[i].submit(io);
    observers[i].submit(late);
    if (i < capacity) {
      check(cpu_queue[i].result == outcome::pending &&
            io_queue[i].result == outcome::pending &&
            observers[i].result == outcome::pending);
    }
  }
  check(cpu_queue.back().result == outcome::capacity &&
        io_queue.back().result == outcome::capacity &&
        observers.back().result == outcome::capacity);
  if (external)
    external->begin(*owner);
  owner->request_shutdown(sf::shutdown_mode::cancel);
  slot<decltype(owner->io_scheduler().schedule())> closed;
  closed.submit(io);
  check(closed.result == outcome::stopped);
  unchanged(before);
  if (owned) {
    resume.count_down();
    check(owner->join() == sf::runtime_join::joined);
  } else {
    check(owner->join() == sf::runtime_join::would_deadlock);
    drive_to_retirement(*owner);
    external->finish();
  }
  for (std::size_t i = 0; i < capacity; ++i) {
    // CPU cancellation is asynchronous: a runnable CPU item can win
    // before cancellation reaches the fabric. It still completes once.
    const auto cpu_result = cpu_queue[i].result.load();
    check((cpu_result == outcome::stopped || cpu_result == outcome::value) &&
          io_queue[i].result == outcome::stopped &&
          observers[i].result == outcome::value);
  }
  unchanged(before, 0, owned ? test.layout.threads : 1);
  auto want = native_before;
  ++want.notifier_close;
  ++want.ring_close;
  check(native_snapshot() == want);
  std::puts(
      "CPU, I/O and observer pools saturated; cancellation and join completed");
}

void drain_file(fixture &test, sf::runtime_owner &owner,
                coordinator *external) {
  file_flow file{test.root};
  const auto before = snapshot();
  const auto native_before = native_snapshot();
  alignas(64) std::array<std::byte, 64> other{};
  sf::memory::unit_slot held{test.root};
  const std::array requests{sf::memory::reserve_request{&held, other, 64, 64}};
  std::array<sf::memory::reservation, 1> reservations;
  check(test.root.try_reserve(requests, reservations).has_value());
  auto lease = reservations.front().materialize();
  const auto exhausted = file.submit(*owner);
  check(!exhausted && exhausted.error() == fl::flow_error::capacity_exhausted &&
        ::fcntl(file.fd, F_GETFD) >= 0 && file.result.deliveries == 0);
  check(test.root.try_usage()->retained == 64);
  lease.reset();
  check(test.root.try_usage()->retained == 0);
  const auto accepted = file.submit(*owner);
  check(accepted.has_value());
  owner->request_shutdown(sf::shutdown_mode::drain);
  const auto sealed = owner->try_submit({}, {}, {}, {});
  check(!sealed && sealed.error() == fl::flow_error::roots_sealed);
  if (external) {
    external->begin(*owner);
    drive_to_retirement(*owner);
    external->finish();
  } else {
    check(owner->join() == sf::runtime_join::joined);
  }
  check(file.result.deliveries == 1 && file.result.cleanup == 1 &&
        file.result.read == fl::outcome::success &&
        file.result.transferred == 64);
  check(::fcntl(file.fd, F_GETFD) < 0 && errno == EBADF);
  const auto retained = file.result.retained.bytes();
  check(retained.size() == 64 &&
        std::ranges::all_of(
            retained, [](std::byte byte) { return byte == std::byte{0x2a}; }));
  check(test.root.try_usage()->retained == 64);
  file.result.retained.reset();
  check(test.root.try_usage()->retained == 0);
  unchanged(before, 0, external ? 1 : test.layout.threads);
  auto want = native_before;
  ++want.notifier_close;
  ++want.ring_close;
  check(native_snapshot() == want);
  std::puts("Retention exhaustion rejected without effects; FILE drained and "
            "lease reclaimed");
}

using work = void (*)(fixture &, sf::runtime_owner &, coordinator *);

bool run(fixture &test, work exercise = nullptr) {
  coordinator external;
  const auto setup_before = snapshot();
  const auto native_before = native_snapshot();
  auto owner = sf::make_runtime(test.config);
  if (!owner) {
    check(native_unavailable(owner.error()) && test.control.idle());
    unchanged(setup_before, test.layout.threads, test.layout.threads);
    check_released(native_before, false);
    report_unavailable(owner.error());
    return false;
  }
  unchanged(setup_before, test.layout.threads);
  auto want = native_before;
  ++want.notifier_attempt;
  ++want.notifier_open;
  ++want.ring_attempt;
  ++want.ring_open;
  check(native_snapshot() == want);

  if (exercise) {
    const bool needs_external = test.layout.threads == 0;
    if (needs_external) {
      const auto before = snapshot();
      external.start();
      unchanged(before, 1);
    }
    exercise(test, *owner, needs_external ? &external : nullptr);
  } else {
    const auto before = snapshot();
    (*owner)->request_shutdown(sf::shutdown_mode::drain);
    if (!test.layout.threads)
      drive_to_retirement(**owner);
    check((*owner)->join() == sf::runtime_join::joined);
    unchanged(before, 0, test.layout.threads);
  }
  const auto destruction = snapshot();
  owner = std::unexpected(sf::initialization_error{});
  check(test.control.idle());
  unchanged(destruction);
  check_released(native_before, true);
  return true;
}

} // namespace

int main(int argc, char **argv) {
  check(argc == 3);
  const std::string_view mode = argv[1];
  const std::string_view phase = argv[2];
  check(mode == "caller" || mode == "owned");
  check(phase == "unwind" || phase == "development" || phase == "named");
  std::string_view release;
  std::string_view build;
  if (phase == "named") {
    const char *release_var = std::getenv("SCHED_FLOW_STATIC_KERNEL_RELEASE");
    const char *build_var = std::getenv("SCHED_FLOW_STATIC_KERNEL_BUILD");
    if (!release_var && !build_var) {
      std::puts("Named Linux 6.12 tuple not provisioned");
      return 77;
    }
    check(release_var && build_var && *build_var);
    release = release_var;
    build = build_var;
    check(release == "6.12" || release.starts_with("6.12."));
  }
  static_test::verify_instrumentation();
  static_test::verify_native_instrumentation();
  fixture test(mode == "caller" ? sf::runtime_agent_mode::caller_driven
                                : sf::runtime_agent_mode::runtime_owned,
               release, build);
  if (phase == "unwind") {
    const auto all_checkpoints = unwind(test);
    return all_checkpoints && run(test) ? 0 : 77;
  }
  if (phase == "named")
    check(unwind(test));
  const bool ran = run(test, saturate_and_close) && run(test, drain_file);
  check(phase != "named" || ran);
  return ran ? 0 : 77;
}

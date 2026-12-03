#include "audit.hpp"
#include "native-audit.hpp"

#include <sched-flow/runtime.hpp>
#include <sched-flow/static-connect.hpp>

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/utsname.h>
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
#include <source_location>
#include <span>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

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

using samples = std::array<float, 16>;
static_assert(sizeof(samples) == 64);
constexpr auto block_bytes = sizeof(samples);
constexpr fl::route io_route{fl::domain::io, 0, 0};
constexpr fl::route cpu_route{fl::domain::cpu, 0, 0};
constexpr fl::route control_route{fl::domain::control, 0, 0};

void report_unavailable(const sf::initialization_error &error) {
  std::fprintf(stderr,
               "Native runtime unavailable: cause=%u field=%u errno=%d "
               "provider_stage=%d\n",
               static_cast<unsigned>(error.cause),
               static_cast<unsigned>(error.field), error.native_status,
               error.provider_stage);
}

struct fixture {
  alignas(64) samples input{};
  alignas(64) samples output{};
  sf::memory::root_account root;
  sf::memory::reclamation_domain reclamation;
  sf::memory::arena input_arena{root};
  sf::memory::arena output_arena{root};
  sf::runtime_hardware_sampler sampler;
  std::optional<std::uint64_t> sampled_faults;
  std::uint64_t input_generation{};
  std::uint64_t output_generation{};
  sf::runtime_control control;
  sf::runtime_config config;
  sf::runtime_layout layout;
  std::unique_ptr<void, decltype(&std::free)> bytes{nullptr, &std::free};

  fixture(sf::runtime_agent_mode mode, std::string_view release,
          std::string_view build, bool development = false,
          std::size_t units = 2)
      : config{.agent_mode = mode,
               .cpu = ::sched_getcpu(),
               .authorized_threads =
                   mode == sf::runtime_agent_mode::runtime_owned ? 3U : 0U,
               .kernel_release = release,
               .kernel_build = build,
               .development_probe = development,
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
    check(root.configure(units * block_bytes, 64, units).has_value());
    check(reclamation.start({2 * block_bytes, 2}).has_value());
    auto plan = sf::runtime_requirements(config);
    check(plan.has_value());
    layout = *plan;
    check(layout.threads == config.authorized_threads &&
          layout.notifier_descriptors == 1 && layout.file_descriptors == 2 &&
          layout.ring_entries == 8 && layout.control_bytes == sizeof(control) &&
          layout.control_alignment == alignof(sf::runtime_control));
    unchanged(before);
    check(native_snapshot() == native_before);

    // The overlap probes also construct a control or sampler here. Keep
    // those constructions within the allocation while passing the runtime
    // only its exact execution span.
    const auto alignment = std::max({layout.alignment, layout.control_alignment,
                                     alignof(sf::runtime_hardware_sampler)});
    const auto bytes_needed = std::max({layout.bytes + 1, layout.control_bytes,
                                        sizeof(sf::runtime_hardware_sampler)});
    void *backing{};
    check(::posix_memalign(&backing, alignment, bytes_needed) == 0);
    bytes.reset(backing);
    config.backing = {static_cast<std::byte *>(backing), layout.bytes};
  }

  ~fixture() {
    const auto before = snapshot();
    check(control.idle());
    check(reclamation.finish().has_value());
    unchanged(before);
  }

  void prepare_arenas(bool sample_hardware = true) {
    const auto before = snapshot();
    const auto native_before = native_snapshot();
    const sf::memory::arena_descriptor options{block_bytes, 64};
    auto in = reclamation.prepare(input_arena, options,
                                  std::as_writable_bytes(std::span{input}));
    auto out = reclamation.prepare(output_arena, options,
                                   std::as_writable_bytes(std::span{output}));
    check(in && out);
    input_generation = in->generation;
    output_generation = out->generation;
    config.storage.input = &input_arena;
    config.storage.output = &output_arena;
    if (sample_hardware) {
      check(sampler.prepare({.sample_thread_pmu = false}));
      sampler.collect();
      sampled_faults = sampler.latest().page_faults;
      check(sampled_faults.has_value());
      config.hardware_sampler = &sampler;
    }
    unchanged(before);
    check(native_snapshot() == native_before);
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

  config = test.config;
  auto *sampler = std::construct_at(
      reinterpret_cast<sf::runtime_hardware_sampler *>(config.backing.data()));
  config.hardware_sampler = sampler;
  // If validation regresses, stop startup before any native resource opens.
  config.checkpoint =
      +[](void *, sf::runtime_startup_step) noexcept { return ECANCELED; };
  reject(cause::overlapping_backing, sf::runtime_field::backing);
  std::destroy_at(sampler);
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
    if (current == step::ready_io && failed.error().provider_stage >= 0) {
      report_unavailable(failed.error());
      std::puts("Pre-publication startup fault checks passed; required "
                "ready_io failed");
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
  void set_error(sf::cpu::dispatch_error error) && noexcept {
    check(error == sf::cpu::dispatch_error::busy ||
          error == sf::cpu::dispatch_error::queue_full);
    record(error == sf::cpu::dispatch_error::busy ? outcome::busy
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

using owner_slot = std::optional<sf::runtime_owner>;

constexpr sf::runtime_cpu_charge fixed_burst{514, 257, 64, 64};

struct affine_buffers {
  sf::memory::unit_slot input_unit;
  sf::memory::unit_slot output_unit;
  sf::memory::lease input;
  sf::memory::lease output;

  affine_buffers(fixture &test)
      : affine_buffers(test.root, test.input, test.output) {}

  affine_buffers(sf::memory::root_account &root, samples &in, samples &out)
      : input_unit(root), output_unit(root) {
    in.fill(2.0F);
    const std::array requests{
        sf::memory::reserve_request{&input_unit,
                                    std::as_writable_bytes(std::span{in}),
                                    block_bytes, 64},
        sf::memory::reserve_request{&output_unit,
                                    std::as_writable_bytes(std::span{out}),
                                    block_bytes, 64}};
    std::array<sf::memory::reservation, requests.size()> reservations;
    check(root.try_reserve(requests, reservations).has_value());
    input = reservations[0].materialize();
    output = reservations[1].materialize();
  }

  auto dispatch(sf::runtime &runtime, sf::cpu::kernel_handle kernel) const {
    const auto source =
        sf::memory::const_buffer_lease::slice(input, 0, block_bytes);
    check(source.has_value());
    return sf::cpu::dispatch(runtime.vector_scheduler(), std::move(kernel),
                             {*source, output}, {2.0F, 1.0F});
  }
};

template <bool cpu_first = false>
void refill_and_cancel(fixture &test, owner_slot &owner,
                       coordinator *external) {
  if (!owner)
    static_test::fail(std::source_location::current());
  auto &runtime = **owner;
  affine_buffers buffers{test};
  const auto kernel = sf::cpu::register_kernel(runtime.vector_scheduler(), {});
  check(kernel.has_value());
  const auto sender = buffers.dispatch(runtime, *kernel);
  slot<decltype(buffers.dispatch(runtime, *kernel))> spend;
  const auto turn = [&] {
    if (external) {
      check(runtime.drive(sf::runtime_lane::io, 1) !=
            sf::runtime_progress::wrong_agent);
      check(runtime.drive(sf::runtime_lane::cpu, 1) !=
            sf::runtime_progress::wrong_agent);
    }
    std::this_thread::yield();
  };
  const auto start = std::chrono::steady_clock::now();
  spend.submit(sender);
  while (spend.result == outcome::pending) {
    check(std::chrono::steady_clock::now() < start + 1s);
    turn();
  }
  const auto spent = std::chrono::steady_clock::now();
  check(spend.result == outcome::value &&
        std::ranges::all_of(test.output, [](float x) { return x == 5.0F; }));
  test.output.fill(-1.0F);
  sf::inplace_stop_source source;
  using enum sf::memory::access_mode;
  const std::array bindings{
      fl::binding{&buffers.input, buffers.input.identity()},
      fl::binding{&buffers.output, buffers.output.identity()}};
  const std::array accesses{fl::access{0, 0, block_bytes, read_only},
                            fl::access{1, 0, block_bytes, read_write}};
  const std::array nodes{fl::node{cpu_route, accesses}};
  const std::array<sf::runtime_stage, 1> stages{
      sf::runtime_vector_stage{*kernel, 0, 1, {}, {2.0F, 1.0F}}};
  std::atomic<unsigned> delivered{};
  const auto accepted = runtime.try_submit(
      {nodes, {}, bindings, {}}, stages, {},
      {&delivered,
       +[](void *context, sf::runtime_flow_result result) noexcept {
         check(result.nodes.size() == 1);
         const unsigned value =
             result.nodes[0].outcome == fl::outcome::stopped   ? 1
             : result.nodes[0].outcome == fl::outcome::success ? 2
                                                               : 3;
         check(!static_cast<std::atomic<unsigned> *>(context)->exchange(value));
       }},
      source.get_token());
  check(accepted.has_value());
  for (;;) {
    const auto cpu = runtime.metrics().cpu;
    if (cpu && cpu->occupied_slots == 1 && cpu->active_permits == 0)
      break;
    check(!delivered && std::chrono::steady_clock::now() < start + 1s);
    turn();
  }
  if constexpr (cpu_first) {
    check(external != nullptr);
    check(runtime.drive(sf::runtime_lane::cpu, 1) ==
          sf::runtime_progress::idle);
  }
  check(!delivered && source.request_stop());
  if constexpr (cpu_first) {
    // Withhold I/O after stop publication. The elapsed time only opens the
    // refill gate; the controlled CPU turn decides the ordering.
    std::this_thread::sleep_until(spent + 2s);
    check(runtime.drive(sf::runtime_lane::cpu, 1) ==
          sf::runtime_progress::progress);
    const auto cpu = runtime.metrics().cpu;
    if (!cpu)
      static_test::fail(std::source_location::current());
    check(cpu->active_permits == 0 && cpu->occupied_slots == 0);
    std::fprintf(stderr, "FLOW CPU-first remaining credits: %llu/%llu\n",
                 static_cast<unsigned long long>(cpu->root_token_credits[0]),
                 static_cast<unsigned long long>(cpu->root_token_credits[1]));
    check(cpu->root_token_credits[0] == 514'000'000'000ULL &&
          cpu->root_token_credits[1] == 257'000'000'000ULL);
  }
  while (!delivered) {
    check(std::chrono::steady_clock::now() < start + (cpu_first ? 5s : 1s));
    turn();
  }
  check(delivered == 1 &&
        std::ranges::all_of(test.output, [](float x) { return x == -1.0F; }));
  // The full affine charge cannot refill for two seconds. A new accepted
  // dispatch must wait for that credit and then run without another publisher.
  slot<decltype(buffers.dispatch(runtime, *kernel))> refill;
  refill.submit(sender);
  while (refill.result == outcome::pending) {
    check(std::chrono::steady_clock::now() < start + 5s);
    turn();
  }
  check(std::chrono::steady_clock::now() >= start + 2s &&
        refill.result == outcome::value &&
        std::ranges::all_of(test.output, [](float x) { return x == 5.0F; }));
  runtime.request_shutdown(sf::shutdown_mode::drain);
  if (external) {
    external->begin(runtime);
    drive_to_retirement(runtime);
    external->finish();
  } else {
    check(runtime.join() == sf::runtime_join::joined);
  }
  std::puts("Fixed CPU admission: deferred FLOW stop and timed refill passed");
}

struct cancelled_read {
  int fd;
  fl::flow_handle accepted{};
  std::optional<sf::io::request_identity> target{};
  std::optional<int> result{};
  bool retiring{};
  bool retired{};
  bool terminal{};
  unsigned cleanup{};
  unsigned delivered{};

  void observe(sf::runtime_trace_event const &event) {
    if (event.flow != accepted || event.node != 0)
      return;
    using enum sf::runtime_transition;
    switch (event.transition) {
    case native_committed:
      check(!target && event.request && event.request->valid() &&
            event.request->native_id != 0 && event.bytes == block_bytes);
      target = event.request;
      break;
    case native_result:
      check(target && event.request == target && event.native_result &&
            !result && event.stop == sf::io::stop_reason::requested &&
            event.bytes == block_bytes);
      result = event.native_result;
      break;
    case callback_retirement_started:
      check(result && !retiring && !retired && event.request == target);
      retiring = true;
      break;
    case callback_retired:
      check(retiring && !retired && event.request == target);
      retired = true;
      break;
    case node_terminal:
      check(retired && !terminal && event.outcome == fl::outcome::failed);
      terminal = true;
      break;
    default:
      break;
    }
  }
};

void cancel_under_pressure(fixture &test, owner_slot &owner,
                           coordinator *external) {
  if (!owner)
    static_test::fail(std::source_location::current());
  check(external != nullptr);
  auto &runtime = **owner;
  using enum sf::runtime_lane;
  affine_buffers buffers{test};
  const auto kernel = sf::cpu::register_kernel(runtime.vector_scheduler(), {});
  check(kernel.has_value());
  const auto dispatch = buffers.dispatch(runtime, *kernel);
  slot<decltype(buffers.dispatch(runtime, *kernel))> spend;
  slot<decltype(buffers.dispatch(runtime, *kernel))> denied;
  const auto schedule = ex::schedule(runtime.task_scheduler());
  const auto timer = runtime.io_scheduler().schedule_at(
      sf::io::scheduler::clock::time_point::max());
  std::array<slot<decltype(ex::schedule(runtime.task_scheduler()))>, 8>
      cpu_queue;
  std::array<slot<decltype(runtime.io_scheduler().schedule())>, 9> io_queue;
  check(test.layout.cpu_application_slots == cpu_queue.size() &&
        test.layout.io_application_slots == io_queue.size() - 1);

  constexpr auto prefix_size = block_bytes / 2;
  constexpr std::byte pattern{0x42};
  std::array<std::byte, prefix_size> prefix;
  prefix.fill(pattern);
  const int fd = ::memfd_create("STATIC committed read", MFD_CLOEXEC);
  check(fd >= 0);
  check(::pwrite(fd, prefix.data(), prefix.size(), 0) == prefix_size);
  const auto file = sf::runtime_file::inspect(fd);
  check(file.has_value());
  const std::array files{*file};
  alignas(64) std::array<std::byte, block_bytes> bytes{};
  sf::memory::unit_slot unit{test.root};
  const std::array storage{
      sf::memory::reserve_request{&unit, bytes, block_bytes, 64}};
  const std::array accesses{
      fl::access{0, 0, block_bytes, sf::memory::access_mode::read_write}};
  const std::array nodes{fl::node{io_route, accesses},
                         fl::node{control_route, {}, fl::stage_kind::cleanup}};
  const std::array edges{fl::edge{0, 1, fl::dependency::after_terminal}};
  cancelled_read seen{.fd = fd};
  const std::array<sf::runtime_stage, 2> stages{
      sf::runtime_file_stage{sf::runtime_file_action::read_exactly, 0, 0},
      sf::runtime_task_stage{&seen, +[](void *context, fl::node_id node,
                                        fl::stage const &stage) noexcept {
                               auto &state =
                                   *static_cast<cancelled_read *>(context);
                               check(node == 1 && stage.stop_requested() &&
                                     state.terminal && ++state.cleanup == 1 &&
                                     !state.delivered &&
                                     ::fcntl(state.fd, F_GETFD) >= 0);
                               return fl::outcome::success;
                             }}};
  const sf::runtime_flow_completion complete{
      &seen, +[](void *context, sf::runtime_flow_result result) noexcept {
        auto &state = *static_cast<cancelled_read *>(context);
        check(++state.delivered == 1 && state.cleanup == 1 &&
              result.identity == state.accepted && result.nodes.size() == 2 &&
              result.nodes[1].outcome == fl::outcome::success &&
              result.file_close_errors.size() == 1 &&
              !result.file_close_errors[0] &&
              ::fcntl(state.fd, F_GETFD) == -1 && errno == EBADF);
        const auto *error =
            std::get_if<sf::io::io_error>(&result.nodes[0].detail);
        check(error && error->code == std::errc::operation_canceled &&
              error->operation == sf::io::operation_kind::read &&
              error->identity == state.target &&
              error->stop == sf::io::stop_reason::requested);
        check(result.future.size() == 1 && result.future[0] &&
              result.future[0].bytes().size() == block_bytes);
        if (state.result == static_cast<int>(prefix_size)) {
          check(error->confirmed_bytes == prefix_size &&
                error->effects == sf::io::effect_state::confirmed_prefix &&
                std::ranges::all_of(result.future[0].bytes().first(prefix_size),
                                    [](std::byte b) { return b == pattern; }));
        } else {
          check(state.result == -ECANCELED && error->confirmed_bytes == 0 &&
                error->effects == sf::io::effect_state::unknown);
        }
      }};
  sf::inplace_stop_source source;
  const auto heap = snapshot();
  const auto native = native_snapshot();
  constexpr std::uint64_t credits_per_unit = 1'000'000'000;
  const auto initial = runtime.metrics().cpu;
  check(initial && initial->root_token_credits[0] == 514 * credits_per_unit &&
        initial->root_token_credits[1] == 257 * credits_per_unit);
  spend.submit(dispatch);
  const auto pressure_end = std::chrono::steady_clock::now() + 5s;
  check(runtime.drive(cpu, 1) == sf::runtime_progress::progress &&
        spend.result == outcome::value &&
        std::ranges::all_of(test.output, [](float v) { return v == 5.0F; }));
  const auto debited = runtime.metrics().cpu;
  check(debited && debited->active_permits == 0 &&
        debited->root_token_credits[0] == 0 &&
        debited->root_token_credits[1] == 0);
  test.output.fill(-1.0F);
  denied.submit(dispatch);
  check(runtime.drive(cpu, 1) == sf::runtime_progress::idle &&
        denied.result == outcome::pending);

  constexpr auto scheduled_cpu = 7;
  constexpr auto scheduled_io = 8;
  for (auto &entry : std::span{cpu_queue}.first(scheduled_cpu))
    entry.submit(schedule);
  for (auto &entry : std::span{io_queue}.first(scheduled_io))
    entry.submit(timer);
  // Neither queue can run while CPU turns are withheld and timers are nondue.
  // The actual debit plus at most five units of refill cannot fund the witness.
  const auto pressure = [&] {
    check(std::chrono::steady_clock::now() < pressure_end);
    const auto sample = runtime.metrics();
    check(sample.cpu && sample.cpu->occupied_slots == 8 &&
          sample.cpu->active_permits == 0 && denied.result == outcome::pending);
    check(std::ranges::all_of(
        std::span{cpu_queue}.first(scheduled_cpu),
        [](auto const &s) { return s.result == outcome::pending; }));
    check(std::ranges::all_of(
        std::span{io_queue}.first(scheduled_io),
        [](auto const &s) { return s.result == outcome::pending; }));
    cpu_queue.back().submit(schedule);
    io_queue.back().submit(timer);
    check(cpu_queue.back().result == outcome::capacity &&
          io_queue.back().result == outcome::capacity);
    return sample;
  };
  pressure();
  const auto accepted = runtime.try_submit({nodes, edges, {}, storage}, stages,
                                           files, complete, source.get_token());
  check(accepted.has_value());
  seen.accepted = *accepted;
  const auto io_turn = [&] {
    check(std::chrono::steady_clock::now() < pressure_end);
    const auto progress = runtime.drive(io, 1);
    check(progress == sf::runtime_progress::progress ||
          progress == sf::runtime_progress::idle);
    std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> trace{};
    const auto count = runtime.drain_trace(sf::runtime_trace_lane::io, trace);
    for (const auto &event : std::span{trace}.first(count))
      seen.observe(event);
    std::this_thread::yield();
  };
  while (!seen.target)
    io_turn();
  const auto committed = pressure();
  check(!seen.result && !seen.retiring && !seen.cleanup && !seen.delivered &&
        committed.managed_slot_occupied && committed.device.operations == 1 &&
        committed.device.bytes == block_bytes && !unit.idle() &&
        committed.retention &&
        committed.retention->retained == 3 * block_bytes &&
        ::fcntl(fd, F_GETFD) >= 0);
  check(source.request_stop());
  while (!seen.retiring)
    io_turn();
  for (unsigned i = 0; i != 2; ++i) {
    const auto held = pressure();
    check(seen.result && !seen.retired && !seen.terminal && !seen.cleanup &&
          !seen.delivered && held.managed_slot_occupied &&
          held.device.operations == 0 && held.device.bytes == 0 &&
          !unit.idle() && ::fcntl(fd, F_GETFD) >= 0);
    if (i == 0)
      io_turn();
  }
  check(runtime.drive(retirement, 1) == sf::runtime_progress::progress &&
        !seen.cleanup && !seen.delivered);
  while (!seen.delivered) {
    io_turn();
    pressure();
  }
  const auto completed = pressure();
  check(seen.retired && seen.terminal && seen.cleanup == 1 &&
        seen.delivered == 1 && completed.active_flows == 0 &&
        !completed.managed_slot_occupied && completed.device.operations == 0 &&
        completed.device.bytes == 0 && unit.idle() && completed.retention &&
        completed.retention->retained == 2 * block_bytes &&
        completed.retention->reserved == 0 &&
        std::ranges::all_of(completed.trace_losses,
                            [](auto n) { return n == 0; }));
  unchanged(heap);
  check(native_snapshot() == native);

  runtime.request_shutdown(sf::shutdown_mode::cancel);
  // Apply the CPU cancellation on the I/O owner before driving CPU again;
  // otherwise uncharged fillers can run before the asynchronous seal.
  check(runtime.drive(io, 1) == sf::runtime_progress::progress);
  external->begin(runtime);
  drive_to_retirement(runtime);
  external->finish();
  check(runtime.shutdown_status().execution_quiescent &&
        denied.result == outcome::stopped &&
        std::ranges::all_of(test.output, [](float v) { return v == -1.0F; }));
  check(std::ranges::all_of(
      std::span{cpu_queue}.first(scheduled_cpu),
      [](auto const &s) { return s.result == outcome::stopped; }));
  check(std::ranges::all_of(
      std::span{io_queue}.first(scheduled_io),
      [](auto const &s) { return s.result == outcome::stopped; }));
  unchanged(heap, 0, 1);
  auto closed = native;
  ++closed.notifier_close;
  ++closed.ring_close;
  check(native_snapshot() == closed);
  if (!seen.result)
    static_test::fail(std::source_location::current());
  std::printf("Real FILE target CQE: %d; retirement and close with full queues "
              "and insufficient CPU traffic credits\n",
              *seen.result);
}

struct file_pair {
  int input = ::memfd_create("STATIC input", MFD_CLOEXEC);
  int output = ::memfd_create("STATIC output", MFD_CLOEXEC);
  int readback = ::dup(output);

  file_pair() {
    check(input >= 0 && output >= 0 && readback >= 0);
    samples values{};
    for (std::size_t i = 0; i != values.size(); ++i)
      values[i] = static_cast<float>(i);
    check(::pwrite(input, values.data(), block_bytes, 0) == block_bytes);
  }

  ~file_pair() { check(::close(readback) == 0); }

  auto inspect() const {
    const auto in = sf::runtime_file::inspect(input);
    const auto out = sf::runtime_file::inspect(output);
    check(in && out);
    return std::array{*in, *out};
  }

  void check_output_pending() const {
    float value{};
    check(::pread(readback, &value, sizeof(value), 0) == 0);
  }

  void check_result(sf::memory::lease const &output_lease) const {
    check(::fcntl(input, F_GETFD) < 0 && errno == EBADF);
    check(::fcntl(output, F_GETFD) < 0 && errno == EBADF);
    samples values{};
    check(::pread(readback, values.data(), block_bytes, 0) == block_bytes);
    for (std::size_t i = 0; i != values.size(); ++i)
      check(values[i] == 2.0F * static_cast<float>(i) + 1.0F);
    check(std::ranges::equal(output_lease.bytes(),
                             std::as_bytes(std::span{values})));
  }
};

struct cpu_barrier {
  std::latch entered{1};
  std::latch resume{1};
  slot<decltype(ex::schedule(std::declval<sf::cpu::task_scheduler>()))> active;

  explicit cpu_barrier(sf::runtime &runtime, bool owned) {
    // Keep the sole worker inside an ordinary schedule receiver. No managed
    // callback blocks a runtime lane. A caller driver can simply withhold CPU.
    if (owned) {
      active.submit(ex::schedule(runtime.task_scheduler()), &entered, &resume);
      entered.wait();
    }
  }
};

void check_frontier_full(sf::runtime &owner) {
  const std::array nodes{fl::node{control_route, {}}};
  const std::array<sf::runtime_stage, 1> stages{sf::runtime_task_stage{
      nullptr, +[](void *, fl::node_id, const fl::stage &) noexcept {
        check(false);
        return fl::outcome::failed;
      }}};
  const auto full =
      owner.try_submit({nodes, {}, {}, {}}, stages, {},
                       {nullptr, +[](void *, sf::runtime_flow_result) noexcept {
                          check(false);
                        }});
  check(!full && full.error() == fl::flow_error::frontier_exhausted);
}

void seal_and_drain(sf::runtime &owner, coordinator *external,
                    cpu_barrier &barrier) {
  owner.request_shutdown(sf::shutdown_mode::drain);
  const auto sealed = owner.try_submit({}, {}, {}, {});
  check(!sealed && sealed.error() == fl::flow_error::roots_sealed);
  barrier.resume.count_down();
  if (external) {
    external->begin(owner);
    drive_to_retirement(owner);
    external->finish();
  } else {
    check(owner.join() == sf::runtime_join::joined);
  }
}

void check_observation(sf::runtime &runtime, std::uint64_t expected_rejections,
                       std::optional<std::uint64_t> sampled_faults) {
  const auto sample = runtime.metrics();
  check(sample.owner_generation != 0 && sample.active_flows == 0 &&
        !sample.managed_slot_occupied && sample.cpu.has_value() &&
        sample.device.operations == 0 && sample.device.bytes == 0);
  check(sample.offers.offered == expected_rejections + 1 &&
        sample.offers.accepted == 1 && sample.offers.delivered == 1 &&
        sample.offers.rejected == expected_rejections &&
        sample.offers.validating == 0 && !sample.offers.unfinished);
  check(sample.hardware.page_faults == sampled_faults &&
        !sample.hardware.pmu_scaling && !sample.hardware.mapped_bytes &&
        !sample.hardware.memory_traffic);
  using enum sf::runtime_trace_lane;
  for (auto lane : {submission, io, cpu}) {
    std::array<sf::runtime_trace_event, 2> trace{};
    trace.back().offer = 99;
    check(runtime.drain_trace(lane, {}) == 0);
    check(runtime.drain_trace(lane, std::span{trace}.first(1)) == 1 &&
          trace.front().owner_generation == sample.owner_generation &&
          trace.back().offer == 99);
  }
}

void saturate_and_close(fixture &test, owner_slot &lifetime,
                        coordinator *external) {
  if (!lifetime)
    static_test::fail(std::source_location::current());
  auto &owner = *lifetime;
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

void drain_plan(fixture &test, owner_slot &lifetime, coordinator *external) {
  if (!lifetime)
    static_test::fail(std::source_location::current());
  auto &owner = *lifetime;
  file_pair file;
  cpu_barrier barrier{*owner, external == nullptr};
  alignas(64) samples input{};
  alignas(64) samples output{};
  sf::memory::unit_slot input_unit{test.root};
  sf::memory::unit_slot output_unit{test.root};
  const std::array promises{
      sf::memory::reserve_request{&input_unit,
                                  std::as_writable_bytes(std::span{input}),
                                  block_bytes, 64},
      sf::memory::reserve_request{&output_unit,
                                  std::as_writable_bytes(std::span{output}),
                                  block_bytes, 64}};
  using enum sf::memory::access_mode;
  const std::array read_access{fl::access{0, 0, block_bytes, read_write}};
  const std::array vector_access{fl::access{0, 0, block_bytes, read_only},
                                 fl::access{1, 0, block_bytes, read_write}};
  const std::array write_access{fl::access{1, 0, block_bytes, read_only}};
  const std::array nodes{
      fl::node{io_route, read_access}, fl::node{control_route, {}},
      fl::node{cpu_route, vector_access}, fl::node{io_route, write_access},
      fl::node{control_route, {}, fl::stage_kind::cleanup}};
  const std::array edges{fl::edge{0, 1}, fl::edge{1, 2}, fl::edge{2, 3},
                         fl::edge{3, 4, fl::dependency::after_terminal}};
  const auto kernel = sf::cpu::register_kernel(owner->vector_scheduler(), {});
  check(kernel.has_value());
  struct observation {
    std::atomic<bool> read_done{};
    std::atomic<unsigned> cleanup{};
    std::atomic<unsigned> deliveries{};
    fl::flow_handle handle;
    std::array<sf::memory::lease, 2> leases;
  } observed;
  const std::array<sf::runtime_stage, 5> stages{
      sf::runtime_file_stage{sf::runtime_file_action::read_exactly, 0, 0},
      sf::runtime_task_stage{
          &observed,
          +[](void *state, fl::node_id, const fl::stage &) noexcept {
            auto &flag = static_cast<observation *>(state)->read_done;
            check(!flag.exchange(true));
            flag.notify_one();
            return fl::outcome::success;
          }},
      sf::runtime_vector_stage{*kernel, 0, 1, {}, {2.0F, 1.0F}},
      sf::runtime_file_stage{sf::runtime_file_action::write_all, 1, 0},
      sf::runtime_task_stage{
          &observed, +[](void *state, fl::node_id, const fl::stage &) noexcept {
            check(++static_cast<observation *>(state)->cleanup == 1);
            return fl::outcome::success;
          }}};
  const sf::runtime_flow_completion completion{
      &observed, +[](void *state, sf::runtime_flow_result result) noexcept {
        auto &seen = *static_cast<observation *>(state);
        check(++seen.deliveries == 1 && seen.cleanup == 1);
        check(result.nodes.size() == 5 && result.future.size() == 2 &&
              result.file_close_errors.size() == 2 &&
              !result.file_close_errors[0] && !result.file_close_errors[1]);
        check(std::ranges::all_of(result.nodes, [](const auto &node) {
          return node.outcome == fl::outcome::success;
        }));
        for (auto index : {0, 3}) {
          const auto *transfer =
              std::get_if<sf::io::transfer_result>(&result.nodes[index].detail);
          check(transfer && transfer->bytes == block_bytes);
        }
        seen.handle = result.identity;
        std::ranges::move(result.future, seen.leases.begin());
      }};
  const auto files = file.inspect();
  const auto submit = [&] {
    return owner->try_submit({nodes, edges, {}, promises}, stages, files,
                             completion);
  };
  alignas(64) std::array<std::byte, block_bytes> other{};
  sf::memory::unit_slot held{test.root};
  const std::array requests{
      sf::memory::reserve_request{&held, other, block_bytes, 64}};
  std::array<sf::memory::reservation, 1> reservations;
  check(test.root.try_reserve(requests, reservations).has_value());
  auto lease = reservations.front().materialize();
  const auto exhausted = submit();
  check(!exhausted && exhausted.error() == fl::flow_error::capacity_exhausted &&
        ::fcntl(file.input, F_GETFD) >= 0 &&
        ::fcntl(file.output, F_GETFD) >= 0 && observed.deliveries == 0 &&
        input_unit.idle() && output_unit.idle());
  check(test.root.try_usage()->retained == block_bytes &&
        test.root.try_usage()->reserved == 0);
  lease.reset();
  check(test.root.try_usage()->retained == 0);
  const auto accepted = submit();
  check(accepted.has_value());
  check_frontier_full(*owner);

  // READ has finished, but its VES successor cannot execute while the sole
  // worker is held (owned mode) or CPU drives are withheld (caller mode).
  if (external) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    constexpr std::array lanes{sf::runtime_lane::io,
                               sf::runtime_lane::retirement};
    while (!observed.read_done) {
      for (auto lane : lanes) {
        const auto progress = owner->drive(lane, 4);
        check(progress == sf::runtime_progress::progress ||
              progress == sf::runtime_progress::idle);
      }
      check(std::chrono::steady_clock::now() < deadline);
      std::this_thread::yield();
    }
  } else {
    observed.read_done.wait(false);
  }
  check(observed.cleanup == 0 && observed.deliveries == 0);
  file.check_output_pending();
  seal_and_drain(*owner, external, barrier);
  check_observation(*owner, 3, {});
  lifetime.reset();
  check(observed.deliveries == 1 && observed.cleanup == 1 &&
        observed.handle == *accepted);
  file.check_result(observed.leases[1]);
  check(test.root.try_usage()->retained == 2 * block_bytes);
  for (auto &retained : observed.leases)
    retained.reset();
  check(test.root.try_usage()->retained == 0);
  std::puts("Declared FILE -> VES -> WRITE and cleanup drained after seal");
}

struct transform_receiver {
  using receiver_concept = ex::receiver_t;
  std::optional<sf::file_transform_result> *result;

  void set_value(sf::file_transform_result value) && noexcept {
    check(!*result);
    result->emplace(std::move(value));
  }
  void set_error(const sf::file_transform_error &) && noexcept { check(false); }
  void set_error(sf::runtime_error) && noexcept { check(false); }
};

void drain_transform(fixture &test, owner_slot &lifetime,
                     coordinator *external) {
  if (!lifetime)
    static_test::fail(std::source_location::current());
  auto &owner = *lifetime;
  file_pair file;
  cpu_barrier barrier{*owner, external == nullptr};
  const auto files = file.inspect();
  auto read = test.input_arena.try_reserve(test.input_generation);
  auto write = test.output_arena.try_reserve(test.output_generation);
  check(read && write);
  std::optional<sf::file_transform_result> result;
  auto sender = owner->transform_file({files[0],
                                       files[1],
                                       read->materialize(),
                                       write->materialize(),
                                       0,
                                       0,
                                       {2.0F, 1.0F},
                                       {}});
  constexpr auto need =
      *ex::static_connection_requirements<decltype(sender),
                                          transform_receiver>();
  alignas(need.alignment) std::array<std::byte, need.bytes> bytes{};
  ex::static_operation_storage storage{bytes};
  auto op = ex::try_prepare_static_connection(storage, std::move(sender),
                                              transform_receiver{&result});
  check(op.has_value());
  ex::start(*op);
  check_frontier_full(*owner);
  file.check_output_pending();
  seal_and_drain(*owner, external, barrier);
  check_observation(*owner, 2, test.sampled_faults);
  lifetime.reset();
  check(test.sampler.latest().page_faults == test.sampled_faults);
  if (!result)
    static_test::fail(std::source_location::current());
  auto &completed = *result;
  check(completed.read.bytes == block_bytes &&
        completed.written.bytes == block_bytes);
  file.check_result(completed.output);
  op->reset();
  check(storage.idle());
  check(test.reclamation.reclaim() == 1 &&
        test.root.try_usage()->retained == block_bytes);
  completed.output.reset();
  check(test.reclamation.reclaim() == 1 &&
        test.root.try_usage()->retained == 0);
  std::puts("Checked transform_file affine sender drained and read back");
}

using work = void (*)(fixture &, owner_slot &, coordinator *);

enum class task_stop_order : std::uint8_t {
  cpu_first,
  both_on_cpu,
  both_on_io,
  callback,
};

template <task_stop_order order, fl::outcome produced = fl::outcome::stopped>
void task_stop_sources(fixture &, owner_slot &owner, coordinator *external) {
  if (!owner || !external)
    static_test::fail(std::source_location::current());
  auto &runtime = **owner;
  using enum sf::runtime_lane;
  using enum sf::io::stop_reason;
  using enum task_stop_order;
  const std::array nodes{fl::node{cpu_route, {}}, fl::node{control_route, {}},
                         fl::node{cpu_route, {}, fl::stage_kind::cleanup}};
  const std::array edges{fl::edge{0, 1, fl::dependency::after_terminal},
                         fl::edge{1, 2, fl::dependency::after_terminal}};
  struct observation {
    std::array<unsigned, 3> invocations{};
    std::array<fl::outcome, 3> outcomes{};
    unsigned deliveries{};
  } seen;
  std::array<sf::runtime_stage, 3> stages;
  for (auto &stage : stages)
    stage = sf::runtime_task_stage{
        &seen,
        +[](void *context, fl::node_id node, fl::stage const &) noexcept {
          ++static_cast<observation *>(context)->invocations[node];
          return node == 0 ? produced : fl::outcome::stopped;
        }};
  sf::inplace_stop_source source;
  const auto accepted = runtime.try_submit(
      {nodes, edges, {}, {}}, stages, {},
      {&seen,
       +[](void *context, sf::runtime_flow_result result) noexcept {
         auto &state = *static_cast<observation *>(context);
         check(++state.deliveries == 1 && result.nodes.size() == 3 &&
               result.future.empty() && result.file_close_errors.empty());
         for (std::size_t node = 0; node != result.nodes.size(); ++node)
           state.outcomes[node] = result.nodes[node].outcome;
       }},
      source.get_token());
  check(accepted.has_value());

  if constexpr (order != both_on_io) {
    check(runtime.drive(io, 1) == sf::runtime_progress::progress);
    const auto queued = runtime.metrics().cpu;
    check(queued && queued->occupied_slots == 1 && queued->active_permits == 0);
  }
  if constexpr (order != callback)
    check(source.request_stop());
  if constexpr (order == both_on_cpu || order == both_on_io)
    runtime.request_shutdown(sf::shutdown_mode::cancel);
  if constexpr (order != both_on_io) {
    check(runtime.drive(cpu, 1) == sf::runtime_progress::progress);
    const auto settled = runtime.metrics().cpu;
    check(settled && settled->occupied_slots == 0 &&
          settled->active_permits == 0 && settled->delivering == 0 &&
          seen.invocations[0] == (order == callback ? 1U : 0U) &&
          seen.deliveries == 0);
  }
  if constexpr (order == cpu_first || order == callback)
    runtime.request_shutdown(sf::shutdown_mode::cancel);

  external->begin(runtime);
  drive_to_retirement(runtime);
  external->finish();
  check(runtime.shutdown_status().execution_quiescent && seen.deliveries == 1 &&
        (seen.invocations ==
         std::array<unsigned, 3>{order == callback ? 1U : 0U, 0, 1}));
  check((seen.outcomes ==
         std::array{order == callback ? produced : fl::outcome::stopped,
                    fl::outcome::stopped, fl::outcome::stopped}));
  std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> trace{};
  const auto count = runtime.drain_trace(sf::runtime_trace_lane::io, trace);
  std::array<unsigned, 3> terminals{};
  std::array<sf::io::stop_reason, 3> reasons{};
  for (const auto &event : std::span{trace}.first(count)) {
    if (event.flow != *accepted ||
        (event.transition != sf::runtime_transition::node_terminal &&
         event.transition != sf::runtime_transition::skipped))
      continue;
    if (!event.node)
      static_test::fail(std::source_location::current());
    const auto node = *event.node;
    check(node < 3 && ++terminals[node] == 1 &&
          event.outcome == seen.outcomes[node]);
    if (node == 1)
      check(event.transition == sf::runtime_transition::skipped);
    reasons[node] = event.stop;
  }
  const auto flow_reason = order == cpu_first ? requested : shutdown;
  std::fprintf(stderr, "Task/successor/cleanup reasons: %u/%u/%u; joined\n",
               static_cast<unsigned>(reasons[0]),
               static_cast<unsigned>(reasons[1]),
               static_cast<unsigned>(reasons[2]));
  check((terminals == std::array<unsigned, 3>{1, 1, 1}) &&
        (reasons == std::array{order == callback ? none : flow_reason,
                               flow_reason, none}));
}

std::atomic<unsigned> io_snapshot_barrier{};

void wait_until(auto &&condition) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!condition()) {
    check(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
}

void stop_with_stale_io_mode(sf::runtime &runtime,
                             sf::inplace_stop_source &source,
                             sf::io::stop_reason expected) {
  wait_until([&] {
    const auto cpu = runtime.metrics().cpu;
    return cpu && cpu->occupied_slots == 1 && cpu->active_permits == 0;
  });
  io_snapshot_barrier.store(1, std::memory_order_release);
  wait_until(
      [&] { return io_snapshot_barrier.load(std::memory_order_acquire) == 2; });

  if (expected == sf::io::stop_reason::requested)
    check(source.request_stop());
  else
    runtime.request_shutdown(sf::shutdown_mode::cancel);
  wait_until([&] {
    const auto cpu = runtime.metrics().cpu;
    return cpu && cpu->occupied_slots == 0 && cpu->active_permits == 0 &&
           cpu->delivering == 0;
  });
  // The worker has already frozen the requested stop. Shutdown must not
  // replace its reason before the I/O owner consumes the result.
  runtime.request_shutdown(sf::shutdown_mode::cancel);
  io_snapshot_barrier.store(3, std::memory_order_release);
  check(runtime.join() == sf::runtime_join::joined);
  io_snapshot_barrier.store(0, std::memory_order_release);
}

struct stop_environment {
  sf::inplace_stop_token token;
  auto query(sf::get_stop_token_t) const noexcept { return token; }
};

struct stopped_dispatch_receiver : schedule_receiver {
  stop_environment env;
  auto get_env() const noexcept { return env; }
};

struct cancelled_transform_receiver {
  using receiver_concept = ex::receiver_t;
  stop_environment env;
  std::optional<sf::file_transform_error> *result;

  auto get_env() const noexcept { return env; }
  void set_value(const sf::file_transform_result &) && noexcept {
    check(false);
  }
  void set_error(sf::runtime_error) && noexcept { check(false); }
  void set_error(const sf::file_transform_error &error) && noexcept {
    check(!*result);
    result->emplace(error);
  }
};

void spend_affine(sf::runtime &runtime, affine_buffers const &buffers,
                  sf::cpu::kernel_handle const &kernel) {
  const auto sender = buffers.dispatch(runtime, kernel);
  slot<decltype(buffers.dispatch(runtime, kernel))> spend;
  spend.submit(sender);
  wait_until([&] { return spend.result != outcome::pending; });
  check(spend.result == outcome::value);
}

template <sf::io::stop_reason expected>
void managed_stale_io_mode(fixture &test, owner_slot &owner,
                           coordinator *external) {
  if (!owner || external)
    static_test::fail(std::source_location::current());
  auto &runtime = **owner;
  affine_buffers buffers{test};
  const auto kernel = sf::cpu::register_kernel(runtime.vector_scheduler(), {});
  check(kernel.has_value());
  spend_affine(runtime, buffers, *kernel);
  test.output.fill(-1.0F);
  sf::inplace_stop_source source;
  using enum sf::memory::access_mode;
  const std::array bindings{
      fl::binding{&buffers.input, buffers.input.identity()},
      fl::binding{&buffers.output, buffers.output.identity()}};
  const std::array accesses{fl::access{0, 0, block_bytes, read_only},
                            fl::access{1, 0, block_bytes, read_write}};
  const std::array nodes{fl::node{cpu_route, accesses},
                         fl::node{control_route, {}, fl::stage_kind::cleanup}};
  const std::array edges{fl::edge{0, 1, fl::dependency::after_terminal}};
  const std::array<sf::runtime_stage, 2> stages{
      sf::runtime_vector_stage{*kernel, 0, 1, {}, {2.0F, 1.0F}},
      sf::runtime_task_stage{
          nullptr, +[](void *, fl::node_id, fl::stage const &) noexcept {
            return fl::outcome::stopped;
          }}};
  std::optional<fl::outcome> seen;
  const auto accepted = runtime.try_submit(
      {nodes, edges, bindings, {}}, stages, {},
      {&seen,
       +[](void *context, sf::runtime_flow_result result) noexcept {
         auto &node = *static_cast<std::optional<fl::outcome> *>(context);
         check(!node && result.nodes.size() == 2 &&
               result.nodes[1].outcome == fl::outcome::stopped);
         node = result.nodes[0].outcome;
       }},
      source.get_token());
  check(accepted.has_value());
  stop_with_stale_io_mode(runtime, source, expected);
  check(seen == fl::outcome::stopped &&
        std::ranges::all_of(test.output, [](float v) { return v == -1.0F; }));
  std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> trace{};
  const auto count = runtime.drain_trace(sf::runtime_trace_lane::io, trace);
  unsigned terminals{}, unrelated{};
  for (const auto &event : std::span{trace}.first(count)) {
    if (event.flow == *accepted && event.node == 1 &&
        event.transition == sf::runtime_transition::node_terminal) {
      check(event.outcome == fl::outcome::stopped &&
            event.stop == sf::io::stop_reason::none && ++unrelated == 1);
    }
    if (event.flow == *accepted && event.node == 0 &&
        event.transition == sf::runtime_transition::node_terminal) {
      check(event.outcome == fl::outcome::stopped && ++terminals == 1);
      std::fprintf(stderr, "Managed stale I/O mode: stop=%u expected=%u\n",
                   static_cast<unsigned>(event.stop),
                   static_cast<unsigned>(expected));
      check(event.stop == expected);
    }
  }
  check(terminals == 1 && unrelated == 1);
}

template <sf::io::stop_reason expected>
void transform_stale_io_mode(fixture &test, owner_slot &owner,
                             coordinator *external) {
  if (!owner || external)
    static_test::fail(std::source_location::current());
  auto &runtime = **owner;
  {
    alignas(64) samples in{}, out{};
    affine_buffers buffers{test.root, in, out};
    const auto kernel =
        sf::cpu::register_kernel(runtime.vector_scheduler(), {});
    check(kernel.has_value());
    spend_affine(runtime, buffers, *kernel);
  }
  file_pair file;
  const auto files = file.inspect();
  auto read = test.input_arena.try_reserve(test.input_generation);
  auto write = test.output_arena.try_reserve(test.output_generation);
  check(read && write);
  test.output.fill(-1.0F);
  sf::inplace_stop_source source;
  std::optional<sf::file_transform_error> result;
  auto op =
      ex::connect(runtime.transform_file({files[0],
                                          files[1],
                                          read->materialize(),
                                          write->materialize(),
                                          0,
                                          0,
                                          {2.0F, 1.0F},
                                          {}}),
                  cancelled_transform_receiver{{source.get_token()}, &result});
  ex::start(op);
  stop_with_stale_io_mode(runtime, source, expected);
  if (!result)
    static_test::fail(std::source_location::current());
  check(result->stage == sf::file_transform_stage::vector &&
        result->read.bytes == block_bytes && result->written.bytes == 0 &&
        !result->cleanup_errors[0] && !result->cleanup_errors[1]);
  check(std::ranges::all_of(test.output, [](float v) { return v == -1.0F; }));
  check(::fcntl(file.input, F_GETFD) == -1 && errno == EBADF);
  check(::fcntl(file.output, F_GETFD) == -1 && errno == EBADF);
  file.check_output_pending();
  check(test.reclamation.reclaim() == 2 &&
        test.root.try_usage()->retained == 0);
  const auto *cause = std::get_if<sf::io::stop_reason>(&result->cause);
  std::fprintf(stderr, "Transform stale I/O mode: cause=%u expected=%u\n",
               cause ? static_cast<unsigned>(*cause) : 255U,
               static_cast<unsigned>(expected));
  check(cause && *cause == expected);
}

void dispatch_stop_first(fixture &test, owner_slot &owner,
                         coordinator *external) {
  if (!owner || !external)
    static_test::fail(std::source_location::current());
  auto &runtime = **owner;
  constexpr auto cpu = sf::runtime_lane::cpu;
  affine_buffers buffers{test};
  const auto kernel = sf::cpu::register_kernel(runtime.vector_scheduler(), {});
  check(kernel.has_value());
  const auto sender = buffers.dispatch(runtime, *kernel);
  slot<decltype(buffers.dispatch(runtime, *kernel))> spend;
  spend.submit(sender);
  check(runtime.drive(cpu, 1) == sf::runtime_progress::progress &&
        spend.result == outcome::value);
  const auto refill = std::chrono::steady_clock::now() + 2s;
  test.output.fill(-1.0F);
  sf::inplace_stop_source source;
  std::atomic<outcome> result{outcome::pending};
  auto op = ex::connect(
      sender, stopped_dispatch_receiver{{&result}, {source.get_token()}});
  ex::start(op);
  check(result == outcome::pending &&
        runtime.drive(cpu, 1) == sf::runtime_progress::idle);
  check(source.request_stop());
  std::this_thread::sleep_until(refill);
  check(runtime.drive(cpu, 1) == sf::runtime_progress::progress);
  const auto accounted = runtime.metrics().cpu;
  if (!accounted)
    static_test::fail(std::source_location::current());
  check(accounted->active_permits == 0 && accounted->occupied_slots == 0);
  std::fprintf(
      stderr, "Dispatch CPU-first remaining credits: %llu/%llu\n",
      static_cast<unsigned long long>(accounted->root_token_credits[0]),
      static_cast<unsigned long long>(accounted->root_token_credits[1]));
  check(result == outcome::stopped &&
        accounted->root_token_credits[0] == 514'000'000'000ULL &&
        accounted->root_token_credits[1] == 257'000'000'000ULL &&
        std::ranges::all_of(test.output, [](float x) { return x == -1.0F; }));
  runtime.request_shutdown(sf::shutdown_mode::drain);
  external->begin(runtime);
  drive_to_retirement(runtime);
  external->finish();
}

template <bool stop_after>
void transform_stop_order(fixture &test, owner_slot &owner,
                          coordinator *external) {
  if (!owner || !external)
    static_test::fail(std::source_location::current());
  auto &runtime = **owner;
  using enum sf::runtime_lane;
  {
    // Warm up the same fabric without using the transform's arena ranges.
    alignas(64) samples in{}, out{};
    affine_buffers buffers{test.root, in, out};
    const auto kernel =
        sf::cpu::register_kernel(runtime.vector_scheduler(), {});
    check(kernel.has_value());
    const auto sender = buffers.dispatch(runtime, *kernel);
    slot<decltype(buffers.dispatch(runtime, *kernel))> spend;
    spend.submit(sender);
    check(runtime.drive(cpu, 1) == sf::runtime_progress::progress &&
          spend.result == outcome::value);
  }
  const auto refill = std::chrono::steady_clock::now() + 2s;
  file_pair file;
  const auto files = file.inspect();
  auto read = test.input_arena.try_reserve(test.input_generation);
  auto write = test.output_arena.try_reserve(test.output_generation);
  check(read && write);
  test.output.fill(-1.0F);
  sf::inplace_stop_source source;
  std::optional<sf::file_transform_error> result;
  auto op =
      ex::connect(runtime.transform_file({files[0],
                                          files[1],
                                          read->materialize(),
                                          write->materialize(),
                                          0,
                                          0,
                                          {2.0F, 1.0F},
                                          {}}),
                  cancelled_transform_receiver{{source.get_token()}, &result});
  ex::start(op);
  const auto turn_io = [&] {
    check(std::chrono::steady_clock::now() < refill + 3s);
    check(runtime.drive(io, 1) != sf::runtime_progress::wrong_agent);
    check(runtime.drive(retirement, 1) != sf::runtime_progress::wrong_agent);
  };
  for (;;) {
    const auto sample = runtime.metrics().cpu;
    if (sample && sample->occupied_slots == 1 && sample->active_permits == 0)
      break;
    check(!result && std::chrono::steady_clock::now() < refill - 1s);
    turn_io();
  }
  check(runtime.drive(cpu, 1) == sf::runtime_progress::idle);
  if constexpr (!stop_after)
    check(source.request_stop());
  // The gates are open for the next legal CPU admission, but the I/O
  // owner cannot yet consume the stop or the vector's terminal result.
  std::this_thread::sleep_until(refill);
  check(runtime.drive(cpu, 1) == sf::runtime_progress::progress);
  if constexpr (stop_after)
    check(source.request_stop());
  const auto accounted = runtime.metrics().cpu;
  if (!accounted)
    static_test::fail(std::source_location::current());
  check(accounted->active_permits == 0 && accounted->occupied_slots == 0);
  std::fprintf(
      stderr, "Transform remaining credits: %llu/%llu\n",
      static_cast<unsigned long long>(accounted->root_token_credits[0]),
      static_cast<unsigned long long>(accounted->root_token_credits[1]));
  while (!result)
    turn_io();
  check(result->stage == (stop_after ? sf::file_transform_stage::write
                                     : sf::file_transform_stage::vector) &&
        std::get_if<sf::io::stop_reason>(&result->cause) &&
        std::get<sf::io::stop_reason>(result->cause) ==
            sf::io::stop_reason::requested &&
        result->read.bytes == block_bytes && result->written.bytes == 0 &&
        !result->cleanup_errors[0] && !result->cleanup_errors[1]);
  check(accounted->root_token_credits[0] ==
            (stop_after ? 0 : 514'000'000'000ULL) &&
        accounted->root_token_credits[1] ==
            (stop_after ? 0 : 257'000'000'000ULL));
  for (std::size_t i = 0; i != test.output.size(); ++i)
    check(test.output[i] ==
          (stop_after ? 2.0F * static_cast<float>(i) + 1.0F : -1.0F));
  file.check_output_pending();
  check(::fcntl(file.input, F_GETFD) == -1 && errno == EBADF);
  check(::fcntl(file.output, F_GETFD) == -1 && errno == EBADF);
  runtime.request_shutdown(sf::shutdown_mode::drain);
  external->begin(runtime);
  drive_to_retirement(runtime);
  external->finish();
  check(test.reclamation.reclaim() == 2 &&
        test.root.try_usage()->retained == 0);
}

bool run(fixture &test, work exercise = nullptr,
         std::optional<sf::runtime_fixed_cpu_profile> fixed = {}) {
  coordinator external;
  const auto setup_before = snapshot();
  const auto native_before = native_snapshot();
  auto initialized = fixed ? sf::make_runtime_fixed_cpu(test.config, *fixed)
                           : sf::make_runtime(test.config);
  if (!initialized) {
    report_unavailable(initialized.error());
    check(test.control.idle());
    unchanged(setup_before, test.layout.threads, test.layout.threads);
    check_released(native_before, false);
    return false;
  }
  owner_slot owner{std::move(*initialized)};
  unchanged(setup_before, test.layout.threads);
  auto want = native_before;
  ++want.notifier_attempt;
  ++want.notifier_open;
  ++want.ring_attempt;
  ++want.ring_open;
  check(native_snapshot() == want);

  const bool needs_external = exercise && test.layout.threads == 0;
  if (needs_external) {
    const auto before = snapshot();
    external.start();
    unchanged(before, 1);
  }
  const auto protected_before = snapshot();
  {
    auto task = ex::schedule((*owner)->task_scheduler());
    auto vector = ex::schedule((*owner)->vector_scheduler());
    auto io = ex::schedule((*owner)->io_scheduler());
    auto quiescence = (*owner)->when_quiescent();
    if (exercise) {
      exercise(test, owner, needs_external ? &external : nullptr);
    } else {
      (*owner)->request_shutdown(sf::shutdown_mode::drain);
      if (!test.layout.threads)
        drive_to_retirement(**owner);
      check((*owner)->join() == sf::runtime_join::joined);
    }

    owner.reset();
    check(!test.control.idle());
    slot<decltype(task)> task_late;
    slot<decltype(vector)> vector_late;
    slot<decltype(io)> io_late;
    slot<decltype(quiescence)> observed_late;
    task_late.submit(task);
    vector_late.submit(vector);
    io_late.submit(io);
    observed_late.submit(quiescence);
    check(task_late.result == outcome::stopped &&
          vector_late.result == outcome::stopped &&
          io_late.result == outcome::stopped &&
          observed_late.result == outcome::value);
  }
  check(test.control.idle());
  unchanged(protected_before, 0, needs_external ? 1 : test.layout.threads);
  check_released(native_before, true);
  return true;
}

} // namespace

// Interpose one existing I/O edge. Forward the real object and its original
// mode after the CPU retires; clocks, submission and CQ processing are real.
extern "C" bool real_flow_turn(void *, unsigned) asm(
    "__real__ZN10sched_flow14runtime_detail5state9flow_turnEj");
extern "C" bool wrap_flow_turn(void *, unsigned) asm(
    "__wrap__ZN10sched_flow14runtime_detail5state9flow_turnEj");
bool wrap_flow_turn(void *state, unsigned mode) {
  unsigned armed = 1;
  if (io_snapshot_barrier.compare_exchange_strong(armed, 2)) {
    check(mode == 0);
    wait_until([&] {
      return io_snapshot_barrier.load(std::memory_order_acquire) == 3;
    });
  }
  return real_flow_turn(state, mode);
}

int main(int argc, char **argv) {
  check(argc == 3 || argc == 5);
  const std::string_view mode = argv[1];
  const std::string_view phase = argv[2];
  const bool stale_mode = phase.starts_with("stale-");
  const bool task_order = phase.starts_with("task-stop-");
  check(mode == "caller" || mode == "owned");
  check(phase == "unwind" || phase == "capabilities" ||
        phase == "development" || phase == "named" || phase == "fixed" ||
        phase == "cancel-pressure" || phase == "fixed-cpu-first" ||
        phase == "dispatch-stop-first" || phase == "transform-stop-first" ||
        phase == "transform-stop-after" || stale_mode || task_order);
  std::string_view release;
  std::string_view build;
  if (phase == "named") {
    if (argc == 3) {
      std::puts("Named Linux io_uring tuple not provisioned");
      return 77;
    }
    release = argv[3];
    build = argv[4];
    utsname actual{};
    if (::uname(&actual) != 0 || release != actual.release ||
        build != actual.version) {
      std::fputs(
          "Configured named Linux io_uring tuple does not match the host\n",
          stderr);
      return 1;
    }
  }
  static_test::verify_instrumentation();
  static_test::verify_native_instrumentation();
  fixture test(mode == "caller" ? sf::runtime_agent_mode::caller_driven
                                : sf::runtime_agent_mode::runtime_owned,
               release, build, phase == "development",
               phase == "cancel-pressure"             ? 3
               : phase.starts_with("stale-transform") ? 4
                                                      : 2);
  if (task_order) {
    check(mode == "caller");
    using enum task_stop_order;
    using namespace std::string_view_literals;
    const std::array selectors{
        std::pair{"task-stop-cpu-first"sv, &task_stop_sources<cpu_first>},
        std::pair{"task-stop-both-on-cpu"sv, &task_stop_sources<both_on_cpu>},
        std::pair{"task-stop-both-on-io"sv, &task_stop_sources<both_on_io>},
        std::pair{"task-stop-callback-success"sv,
                  &task_stop_sources<callback, fl::outcome::success>},
        std::pair{"task-stop-callback-stopped"sv, &task_stop_sources<callback>},
        std::pair{"task-stop-callback-failed"sv,
                  &task_stop_sources<callback, fl::outcome::failed>}};
    for (const auto &[name, exercise] : selectors)
      if (phase == name)
        return run(test, exercise) ? 0 : 1;
    return 1;
  }
  if (stale_mode) {
    using enum sf::io::stop_reason;
    check(mode == "owned");
    work exercise{};
    if (phase == "stale-managed-shutdown")
      exercise = managed_stale_io_mode<shutdown>;
    if (phase == "stale-managed-requested")
      exercise = managed_stale_io_mode<requested>;
    if (phase.starts_with("stale-transform")) {
      test.prepare_arenas(false);
      if (phase == "stale-transform-shutdown")
        exercise = transform_stale_io_mode<shutdown>;
      if (phase == "stale-transform-requested")
        exercise = transform_stale_io_mode<requested>;
    }
    check(exercise != nullptr);
    return run(test, exercise,
               sf::runtime_fixed_cpu_profile{{257, 129, 1, 1}, fixed_burst})
               ? 0
               : 1;
  }
  if (phase == "unwind") {
    const auto all_checkpoints = unwind(test);
    return all_checkpoints && run(test) ? 0 : 1;
  }
  if (phase == "fixed")
    return run(test, refill_and_cancel<>,
               sf::runtime_fixed_cpu_profile{{257, 129, 1, 1}, fixed_burst})
               ? 0
               : 1;
  if (phase == "fixed-cpu-first") {
    check(mode == "caller");
    return run(test, refill_and_cancel<true>,
               sf::runtime_fixed_cpu_profile{{257, 129, 1, 1}, fixed_burst})
               ? 0
               : 1;
  }
  if (phase == "dispatch-stop-first" || phase == "transform-stop-first" ||
      phase == "transform-stop-after") {
    check(mode == "caller");
    work exercise = dispatch_stop_first;
    if (phase != "dispatch-stop-first") {
      test.prepare_arenas(false);
      exercise = phase == "transform-stop-first" ? transform_stop_order<false>
                                                 : transform_stop_order<true>;
    }
    return run(test, exercise,
               sf::runtime_fixed_cpu_profile{{257, 129, 1, 1}, fixed_burst})
               ? 0
               : 1;
  }
  if (phase == "cancel-pressure") {
    check(mode == "caller");
    return run(test, cancel_under_pressure,
               sf::runtime_fixed_cpu_profile{{1, 1, 1, 1}, fixed_burst})
               ? 0
               : 1;
  }
  if (phase == "named" && !unwind(test))
    return 1;
  if (!run(test, saturate_and_close) || !run(test, drain_plan))
    return 1;
  test.prepare_arenas();
  return run(test, drain_transform) ? 0 : 1;
}

#include <sched-flow/cpu.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/runtime.hpp>
#include <sched-flow/sync_wait.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cpuid.h>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cerrno>
#include <iostream>
#include <immintrin.h>
#include <memory>
#include <sched.h>
#include <span>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>

#include "batch.hpp"
#include "actual_work.hpp"
#include "measurement.hpp"
#include "overlap.hpp"
#include "placement.hpp"
#include "validity.hpp"
#include "verify.hpp"
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
#include "../../src/memory/diagnostic/perf.hpp"
#endif

// Diagnostic-only linkage to the exact object used by registered dispatch.
namespace sched_flow::cpu::kernels {
void affine_avx2(std::span<std::byte const>, std::span<std::byte>,
                 dispatch_options, store_mode) noexcept;
}

namespace {
namespace sf = sched_flow;
namespace ex = sf::execution;
using clock_type = std::chrono::steady_clock;

#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
constexpr std::string_view runtime_hooks_compiled = "true";
#else
constexpr std::string_view runtime_hooks_compiled = "false";
#endif

struct unsupported : std::runtime_error {
  using std::runtime_error::runtime_error;
};

void configure_ves_geometry(std::uint32_t elements, std::uint32_t segment) {
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
  if (segment > 4096 && elements > 4096)
    throw unsupported("VES segment larger than the admission limit");
  if (!sf::perf_obs02::configure_affine_segment(std::min(segment, 4096U)))
    throw std::runtime_error("invalid or repeated diagnostic geometry setup");
#else
  if (segment != 4096 && !(elements <= 4096 && segment >= elements))
    throw unsupported("registered VES has fixed 4096-element segments");
#endif
}

struct reclamation_session {
  sf::memory::reclamation_domain domain;
  reclamation_session() {
    if (!domain.start({0, 1}))
      throw std::runtime_error("reclamation setup failed");
  }
  ~reclamation_session() {
    if (!domain.finish())
      std::terminate();
  }
};

template <typename Execute> void with_runtime(Execute execute) {
  const int cpu = ::sched_getcpu();
  if (cpu < 0)
    throw unsupported("no effective CPU");

  sf::memory::root_account account;
  if (!account.configure(4096, 1, 1))
    throw std::runtime_error("runtime account setup failed");

  reclamation_session reclamation;

  sf::runtime_control control;
  sf::runtime_config config{
      .agent_mode = sf::runtime_agent_mode::runtime_owned,
      .cpu = cpu,
      .authorized_threads = 3,
      .development_probe = true,
      .storage = {.account = &account, .reclamation = &reclamation.domain},
      .control = &control};

  const auto layout = sf::runtime_requirements(config);
  if (!layout)
    throw unsupported("runtime layout unavailable");

  void *allocation{};
  if (::posix_memalign(&allocation, layout->alignment, layout->bytes) != 0)
    throw std::runtime_error("runtime backing allocation failed");

  const std::unique_ptr<void, decltype(&std::free)> backing(allocation,
                                                            &std::free);
  config.backing = {static_cast<std::byte *>(backing.get()), layout->bytes};

  auto owner = sf::make_runtime(config);
  if (!owner) {
    const auto error = owner.error();
    if (error.cause == sf::initialization_failure::unsupported ||
        (error.cause == sf::initialization_failure::native_failure &&
         (error.native_status == EPERM || error.native_status == EACCES ||
          error.native_status == ENOSYS)))
      throw unsupported("managed runtime provider unavailable");
    throw std::runtime_error("managed runtime startup failed");
  }
  auto &runtime = **owner;
  try {
    execute(runtime);
  } catch (...) {
    runtime.request_shutdown(sf::shutdown_mode::cancel);

    if (runtime.join() != sf::runtime_join::joined)
      std::terminate();

    throw;
  }

  runtime.request_shutdown(sf::shutdown_mode::drain);

  if (runtime.join() != sf::runtime_join::joined)
    std::terminate();
}

auto number(std::string_view text) -> std::uint32_t {
  std::uint32_t result{};

  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), result);
  if (error != std::errc{} || end != text.data() + text.size())
    throw std::invalid_argument("expected an unsigned integer");

  return result;
}

struct placement_observation {
  std::uint64_t wall_ns{};
  std::uint64_t caller_cpu_ns{};
  bool caller_cpu_valid{};
};

auto capture_placement_after(perf_placement::snapshot &after)
    -> placement_observation {
  placement_observation result;

  std::uint64_t cpu_start{}, cpu_end{};
  const bool cpu_start_valid = perf_batch::thread_cpu_ns(cpu_start);

  const auto wall_start = clock_type::now();

  after = perf_placement::capture();

  const auto wall_end = clock_type::now();

  const bool cpu_end_valid = perf_batch::thread_cpu_ns(cpu_end);

  result.wall_ns = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(wall_end -
                                                           wall_start)
          .count());

  result.caller_cpu_valid =
      cpu_start_valid && cpu_end_valid && cpu_end >= cpu_start;
  if (result.caller_cpu_valid)
    result.caller_cpu_ns = cpu_end - cpu_start;

  return result;
}

void run_segments(std::span<float const> input, std::span<float> output,
                  std::size_t segment) noexcept {
  for (std::size_t offset = 0; offset < input.size();) {
    const auto size = std::min(segment, input.size() - offset);
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
    const bool first_kernel_sample = sf::perf_obs02::kernel_begin();
#endif
    sf::cpu::kernels::affine_avx2(
        std::as_bytes(input.subspan(offset, size)),
        std::as_writable_bytes(output.subspan(offset, size)),
        {.scale = 1.0F, .bias = 1.0F}, sf::cpu::store_mode::temporal);
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
    sf::perf_obs02::kernel_end(first_kernel_sample);
#endif
    offset += size;
  }
}

auto prepare_cache(std::span<float> buffer, std::string_view mode)
    -> std::uint64_t {
  if (mode == "none")
    return 0;

  unsigned eax{}, ebx{}, ecx{}, edx{};
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx))
    throw unsupported("cache line information unavailable");

  const auto line_bytes = std::size_t{8} * ((ebx >> 8U) & 0xFFU);
  if (line_bytes < sizeof(float) || line_bytes % sizeof(float) != 0 ||
      (mode == "cold" && !(edx & (1U << 19U))))
    throw unsupported("cache preparation requires CLFLUSH and cache-line size");

  const auto stride = line_bytes / sizeof(float);

  std::uint64_t prime_sum{};

  for (std::size_t index = 0; index < buffer.size(); index += stride) {
    if (mode == "cold")
      _mm_clflush(&buffer[index]);
    else
      prime_sum += static_cast<std::uint64_t>(buffer[index]);
  }
  if (mode == "cold") {
    _mm_clflush(&buffer.back());

    _mm_mfence();
  } else {
    prime_sum += static_cast<std::uint64_t>(buffer.back());
  }

  return prime_sum;
}

int run_batch(std::string_view arm, std::uint32_t count, std::uint32_t elements,
              std::uint32_t segment, std::uint32_t lanes,
              std::uint32_t pool_size, std::string_view cache,
              bool diagnostic) {
  if (count == 0 || count > 1'000'000 || elements == 0 ||
      elements > (1U << 24) || segment == 0 || lanes == 0 ||
      lanes > perf_batch::max_inflight || pool_size < lanes ||
      pool_size > perf_batch::max_inflight ||
      std::uint64_t{count} * elements > (1ULL << 32))
    throw std::invalid_argument("workload exceeds execution bounds");

  if (arm != "ts-managed" && arm != "ves-registered")
    throw unsupported("bounded batch is supported only by managed arms");
  if (arm == "ves-registered")
    configure_ves_geometry(elements, segment);

  const auto pinned_cpu = perf_placement::only_allowed_cpu();
  if (pinned_cpu < 0)
    throw unsupported("caller affinity must contain exactly one CPU");

  if (!__builtin_cpu_supports("avx2"))
    throw unsupported("AVX2 unavailable");

  std::array<perf_batch::buffers, perf_batch::max_inflight> work;
  for (std::size_t lane = 0; lane < pool_size; ++lane) {
    work[lane].data[0].resize(elements);

    work[lane].data[1].resize(elements);
    if (!affine_buffer_is_aligned(work[lane].data[0]) ||
        !affine_buffer_is_aligned(work[lane].data[1]))
      throw std::runtime_error("batch buffer alignment mismatch");
    for (std::uint32_t i = 0; i != elements; ++i)
      work[lane].data[0][i] = static_cast<float>(i % 1024);
  }

  perf_batch::counters stats;

  std::uint64_t prime_sum{};

  perf_placement::snapshot placement_before, placement_after;

  placement_observation placement_observer;

  std::uint64_t caller_cpu_start{}, caller_cpu_end{};

  bool caller_cpu_valid{};
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
  auto runtime_phases =
      diagnostic ? std::make_unique<sf::perf_obs02::phase_record[]>(count)
                 : nullptr;
#endif
  std::vector<perf_batch::phase_sample> samples(diagnostic ? count : 0);
  const auto retry_capacity =
      diagnostic
          ? std::min<std::uint64_t>(65'536, std::uint64_t{count} * 8 + 16)
          : 0;
  std::vector<perf_batch::retry_sample> retry_storage(retry_capacity);
  perf_batch::retry_trace retry_samples{retry_storage};
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
  for (std::size_t i = 0; i < samples.size(); ++i)
    samples[i].runtime_phase = &runtime_phases[i];
#endif
  // The final notification can still be returning after the wait observes
  // completion, so keep these records alive until after the runtime joins.
  std::array<perf_batch::completion, perf_batch::max_inflight> completions;

  perf_measure::window timing;

  auto completed = [&](std::size_t, std::uint32_t operation) noexcept {
    ++work[operation % pool_size].turns;
  };
  const auto measure = [&](auto factory) {
    placement_before = perf_placement::capture();

    for (std::size_t lane = 0; lane < pool_size; ++lane)
      for (auto &buffer : work[lane].data)
        prime_sum += prepare_cache(buffer, cache);
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
    struct counter_scope {
      bool active;
      explicit counter_scope(bool enabled) : active(enabled) {
        if (active && !sf::perf_obs02::enable())
          throw std::runtime_error("runtime counters can only be enabled once");
      }
      ~counter_scope() {
        if (active)
          sf::perf_obs02::disable();
      }
      void stop() noexcept {
        if (active) {
          sf::perf_obs02::disable();
          active = false;
        }
      }
    } counters(diagnostic);
#endif
    if (diagnostic)
      caller_cpu_valid = perf_batch::thread_cpu_ns(caller_cpu_start);

    timing.begin();
    perf_batch::execute(count, lanes, pool_size, factory, completed, stats,
                        samples, completions, retry_samples);
    timing.finish_execution();

    placement_observer = capture_placement_after(placement_after);

    if (diagnostic)
      caller_cpu_valid =
          perf_batch::thread_cpu_ns(caller_cpu_end) && caller_cpu_valid;
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
    counters.stop();
#endif
  };
  with_runtime([&](sf::runtime &runtime) {
    if (arm == "ts-managed") {
      const auto scheduler = runtime.task_scheduler();
      measure([&](std::size_t, std::uint32_t operation) noexcept {
        const auto slot = operation % pool_size;
        const auto side = work[slot].turns % 2;

        return ex::then(ex::schedule(scheduler), [&, slot, side]() noexcept {
          run_segments(work[slot].data[side], work[slot].data[1 - side],
                       segment);
        });
      });

      return;
    }

    const auto scheduler = runtime.vector_scheduler();

    const auto handle = sf::cpu::register_kernel(scheduler, {});
    if (!handle)
      throw unsupported("registered AVX2 kernel unavailable");

    perf_batch::ves_storage storage(work, pool_size, elements);
    measure([&](std::size_t, std::uint32_t operation) noexcept {
      const auto slot = operation % pool_size;

      return sf::cpu::dispatch(scheduler, *handle,
                               storage.bindings[slot][work[slot].turns % 2],
                               {.scale = 1.0F, .bias = 1.0F});
    });
  });

  timing.finish_drain();

  const bool batch_ok = stats.failure_code == perf_batch::failure::none;
  bool useful_work_valid = batch_ok;

  std::uint64_t checksum{};

  if (batch_ok) {
    for (std::size_t lane = 0; lane < pool_size; ++lane) {
      const auto turns = work[lane].turns;

      std::uint64_t lane_checksum{};
      if (!verify_affine_pair(work[lane].data[0], work[lane].data[1], turns,
                              lane_checksum))
        useful_work_valid = false;

      checksum += lane_checksum;
    }
  }

  const bool completion_cpu_valid =
      !diagnostic || std::all_of(samples.begin(), samples.end(),
                                 [pinned_cpu](const auto &sample) {
                                   return !sample.attempted ||
                                          sample.completion_cpu == pinned_cpu;
                                 });
  const bool placement_valid =
      completion_cpu_valid &&
      perf_placement::matched(placement_before, placement_after, pinned_cpu);

  std::size_t observed_overlap{};

  if (diagnostic) {
    std::vector<perf_overlap::interval> intervals;

    intervals.reserve(samples.size());
    for (const auto &sample : samples)
      if (sample.attempted && sample.outcome == perf_batch::result::value)
        intervals.push_back({sample.start_return_ns, sample.completion_ns});

    observed_overlap = perf_overlap::lower_bound(intervals);
  }

  const bool depth_valid =
      diagnostic
          ? perf_overlap::requested_depth_proven(count, lanes, observed_overlap)
          : lanes == 1;

  bool counter_trace_valid = true;

  bool phases_valid = true;
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
  const auto recorded =
      diagnostic ? sf::perf_obs02::collect() : sf::perf_obs02::snapshot{};

  counter_trace_valid = !recorded.overflow;

  if (diagnostic && batch_ok) {
    using point = sf::perf_obs02::phase_point;

    phases_valid =
        std::all_of(samples.begin(), samples.end(), [&](const auto &sample) {
          const auto &times = sample.runtime_phase->timestamps;
          const auto has = [&](point item) {
            return times[static_cast<std::size_t>(item)].load(
                       std::memory_order_relaxed) != 0;
          };

          return has(point::queue) && has(point::eligible) &&
                 has(point::kernel_start) && has(point::kernel_end) &&
                 has(point::submit) && has(point::completion_publish) &&
                 has(point::wait_return) &&
                 (arm != "ves-registered" ||
                  (has(point::lease_acquire) && has(point::lease_release)));
        });
  }
#endif
  const auto invalid_reason =
      !batch_ok ? perf_batch::failure_name(stats.failure_code)
      : !useful_work_valid
          ? std::string_view{"useful_work_mismatch"}
          : perf_validity::reason(placement_valid, !retry_samples.overflow,
                                  counter_trace_valid, phases_valid,
                                  depth_valid);

  std::cout << "{\"status\":\"" << (invalid_reason.empty() ? "ok" : "invalid")
            << "\",\"arm\":\"" << arm << "\",\"mode\":\""
            << (diagnostic ? "diagnostic" : "primary")
            << "\",\"instrumentation\":\"completion-accounting\""
            << ",\"runtime_hooks_compiled\":" << runtime_hooks_compiled
            << ",\"release_eligible\":false"
            << ",\"completed_operations\":" << stats.completed
            << ",\"successful_completions\":" << stats.completed
            << ",\"elements\":" << elements
            << ",\"segment_elements\":" << segment
            << ",\"segments_per_operation\":"
            << (std::uint64_t{elements} + segment - 1) / segment
            << ",\"planned_segments\":"
            << std::uint64_t{count} *
                   ((std::uint64_t{elements} + segment - 1) / segment)
            << ",\"planned_logical_bytes\":"
            << std::uint64_t{count} * elements * 8 << ',';
  perf_batch::write_actual_work(
      std::cout, batch_ok && useful_work_valid, stats.completed,
      (std::uint64_t{elements} + segment - 1) / segment, elements);

  std::cout << ",\"effective_segment_limit\":"
            << (arm == "ves-registered" ? std::min(segment, 4096U) : segment)
            << ",\"buffer_pool_size\":" << pool_size
            << ",\"combined_buffer_bytes\":"
            << std::uint64_t{elements} * 8 * pool_size
            << ",\"buffer_alignment_bytes\":64"
            << ",\"requested_inflight\":" << lanes << ",\"cache_protocol\":\""
            << cache << "\""
            << ",\"cache_prime_sum\":" << prime_sum
            << ",\"max_unreaped\":" << stats.max_unreaped
            << ",\"attempts\":" << stats.attempts
            << ",\"busy_retries\":" << stats.busy
            << ",\"queue_full_retries\":" << stats.full
            << ",\"wall_ns\":" << timing.execution_wall_ns
            << ",\"execution_process_cpu_ns\":" << timing.execution_cpu_ns
            << ",\"drain_inclusive_wall_ns\":" << timing.drain_wall_ns
            << ",\"process_cpu_ns\":" << timing.drain_cpu_ns
            << ",\"placement_observer_wall_ns\":" << placement_observer.wall_ns
            << ",\"placement_observer_caller_cpu_ns\":";
  if (placement_observer.caller_cpu_valid)
    std::cout << placement_observer.caller_cpu_ns;
  else
    std::cout << "null";

  std::cout << ",\"useful_work_check\":\""
            << (!batch_ok           ? "NOT_RUN"
                : useful_work_valid ? "PASS"
                                    : "FAIL")
            << "\",\"checksum\":";
  if (useful_work_valid)
    std::cout << checksum;
  else
    std::cout << "null";

  std::cout << ",\"buffer_operations\":[";

  for (std::size_t slot = 0; slot < pool_size; ++slot) {
    if (slot != 0)
      std::cout << ',';

    std::cout << work[slot].turns;
  }

  std::cout << ']' << ",\"batch_error\":";
  if (batch_ok)
    std::cout << "null";
  else
    std::cout << '\"' << perf_batch::failure_name(stats.failure_code) << '\"';

  if (!invalid_reason.empty())
    std::cout << ",\"invalid_reason\":\"" << invalid_reason << '\"';

  if (diagnostic)
    std::cout << ",\"observed_overlap_lower_bound\":" << observed_overlap;
  else
    std::cout << ",\"observed_overlap_lower_bound\":null";
  if (diagnostic) {
    std::cout << ",\"caller_thread_cpu_ns\":";
    if (caller_cpu_valid)
      std::cout << caller_cpu_end - caller_cpu_start;
    else
      std::cout << "null";
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
    std::cout << ",\"unsupported_phases\":[\"complete_queue_residence\","
                 "\"complete_lease_duration\",\"kernel_total\"]";
    std::cout << ",\"unsupported_counters\":[\"wakeups\","
                 "\"per_thread_errors\",\"per_thread_cpu_totals\"]";

    constexpr std::array names{"submission_attempts",
                               "queue_attempts",
                               "queue_busy",
                               "queue_full",
                               "queue_accepted",
                               "segment_admissions",
                               "segment_settlements",
                               "dispatches",
                               "segments",
                               "lease_acquisitions",
                               "lease_releases",
                               "park_returns",
                               "fabric_notify_one_calls",
                               "completions",
                               "fabric_terminal_errors"};

    static_assert(names.size() == sf::perf_obs02::event_count);

    std::array<std::uint64_t, sf::perf_obs02::event_count> totals{};

    for (std::size_t i = 0; i < recorded.size; ++i)
      for (std::size_t e = 0; e < names.size(); ++e)
        totals[e] += recorded.threads[i].counts[e];

    std::cout
        << ",\"runtime_counters\":{\"overflow\":"
        << (recorded.overflow ? "true" : "false")
        << ",\"thread_coverage\":\"recording_threads_only\""
           ",\"thread_cpu_coverage\":\"sampled_between_diagnostic_events\""
           ",\"totals\":{";

    for (std::size_t e = 0; e < names.size(); ++e) {
      if (e != 0)
        std::cout << ',';

      std::cout << '\"' << names[e] << "\":" << totals[e];
    }

    std::cout << "},\"threads\":[";

    for (std::size_t i = 0; i < recorded.size; ++i) {
      if (i != 0)
        std::cout << ',';

      const auto &thread = recorded.threads[i];

      std::cout << "{\"tid\":" << thread.tid
                << ",\"thread_cpu_samples\":" << thread.thread_cpu_samples
                << ",\"thread_cpu_valid\":"
                << (thread.thread_cpu_valid ? "true" : "false")
                << ",\"sampled_thread_cpu_ns\":";
      if (thread.thread_cpu_valid)
        std::cout << thread.sampled_thread_cpu_ns;
      else
        std::cout << "null";

      std::cout << ",\"counts\":{";

      for (std::size_t e = 0; e < names.size(); ++e) {
        if (e != 0)
          std::cout << ',';

        std::cout << '\"' << names[e] << "\":" << thread.counts[e];
      }

      std::cout << "}}";
    }

    std::cout << "]}";
#else
    std::cout << ",\"unsupported_phases\":[\"queue_residence\",\"lease\","
                 "\"kernel\"]"
                 ",\"runtime_counters\":null,\"unsupported_counters\":["
                 "\"per_thread_submissions\",\"per_thread_queue_attempts\","
                 "\"lease_acquisitions\",\"lease_releases\",\"dispatches\","
                 "\"segments\",\"wakeups\",\"per_thread_errors\"]";
#endif
    std::cout << ",\"retry_trace_overflow\":"
              << (retry_samples.overflow ? "true" : "false")
              << ",\"retry_phase_samples\":[";

    for (std::size_t i = 0; i < retry_samples.used; ++i) {
      const auto &retry = retry_samples.storage[i];
      if (i != 0)
        std::cout << ',';

      std::cout << "{\"operation\":" << retry.operation
                << ",\"attempt\":" << retry.attempt << ",\"reason\":\""
                << (retry.reason == perf_batch::result::busy ? "busy"
                                                             : "queue_full")
                << "\",\"submit_ns\":" << retry.submit_ns
                << ",\"completion_ns\":" << retry.completion_ns
                << ",\"start_return_ns\":" << retry.start_return_ns << '}';
    }

    std::cout << "],\"phase_samples\":[";

    bool first_sample = true;

    for (std::size_t i = 0; i < samples.size(); ++i) {
      const auto &sample = samples[i];

      if (!sample.attempted)
        continue;

      if (!first_sample)
        std::cout << ',';

      first_sample = false;

      std::cout << "{\"operation\":" << i << ",\"outcome\":\""
                << (sample.outcome == perf_batch::result::value  ? "value"
                    : sample.outcome == perf_batch::result::busy ? "busy"
                    : sample.outcome == perf_batch::result::full ? "queue_full"
                    : sample.outcome == perf_batch::result::stopped ? "stopped"
                    : sample.outcome == perf_batch::result::error   ? "error"
                                                                    : "pending")
                << "\""
                << ",\"first_attempt_ns\":" << sample.first_attempt_ns
                << ",\"submit_ns\":" << sample.submit_ns
                << ",\"start_return_ns\":" << sample.start_return_ns
                << ",\"completion_ns\":";
      if (sample.completion_ns)
        std::cout << sample.completion_ns;
      else
        std::cout << "null";

      std::cout << ",\"wait_return_ns\":";
      if (sample.wait_return_ns)
        std::cout << sample.wait_return_ns;
      else
        std::cout << "null";

      std::cout << ",\"completion_tid\":";
      if (sample.completion_tid > 0)
        std::cout << sample.completion_tid;
      else
        std::cout << "null";

      std::cout << ",\"completion_cpu\":";
      if (sample.completion_cpu >= 0)
        std::cout << sample.completion_cpu;
      else
        std::cout << "null";

      std::cout << ",\"completion_thread_cpu_snapshot_ns\":";
      if (sample.completion_thread_cpu_valid)
        std::cout << sample.completion_thread_cpu_ns;
      else
        std::cout << "null";
#if defined(PERF_OBS_02_RUNTIME_COUNTERS)
      const auto &phase = *sample.runtime_phase;

      const auto print_phase = [&](std::string_view name,
                                   sf::perf_obs02::phase_point point) {
        const auto value =
            phase.timestamps[static_cast<std::size_t>(point)].load(
                std::memory_order_relaxed);

        std::cout << ",\"" << name << "\":";
        if (value != 0)
          std::cout << value;
        else
          std::cout << "null";
      };

      using point = sf::perf_obs02::phase_point;

      std::cout << ",\"runtime_phases\":{";
      std::cout << "\"scope\":\"first_segment_and_scoped_lease_events\"";

      print_phase("submit_ns", point::submit);
      print_phase("first_queue_ns", point::queue);
      print_phase("first_eligible_ns", point::eligible);
      print_phase("first_dispatched_ns", point::dispatched);
      print_phase("first_started_ns", point::started);
      print_phase("first_ended_ns", point::ended);
      print_phase("first_settled_ns", point::settled);
      print_phase("first_lease_acquire_ns", point::lease_acquire);
      print_phase("last_lease_release_ns", point::lease_release);
      print_phase("first_kernel_start_ns", point::kernel_start);
      print_phase("first_kernel_end_ns", point::kernel_end);
      print_phase("completion_publish_ns", point::completion_publish);
      print_phase("wait_return_ns", point::wait_return);

      std::cout << '}';
#else
      std::cout << ",\"runtime_phases\":null";
#endif
      std::cout << '}';
    }

    std::cout << ']';
  }

  perf_placement::write(std::cout, placement_before, placement_after,
                        pinned_cpu);
  std::cout << "}\n";

  return invalid_reason.empty() ? 0 : 1;
}

int run(std::string_view arm, std::uint32_t count, std::uint32_t elements,
        std::uint32_t segment, std::string_view cache) {
  if (count == 0 || count > 1'000'000 || elements == 0 ||
      elements > (1U << 24) || segment == 0 ||
      std::uint64_t{count} * elements > (1ULL << 32))
    throw std::invalid_argument("workload exceeds execution bounds");

  if (arm != "direct-full" && arm != "direct-segmented" && arm != "ts-inline" &&
      arm != "ts-managed" && arm != "ves-registered") {
    throw std::invalid_argument("unknown arm");
  }
  if (arm == "ves-registered")
    configure_ves_geometry(elements, segment);

  const auto pinned_cpu = perf_placement::only_allowed_cpu();
  if (pinned_cpu < 0)
    throw unsupported("caller affinity must contain exactly one CPU");

  if (!__builtin_cpu_supports("avx2")) {
    std::cerr << "UNSUPPORTED: AVX2 unavailable\n";
    return 77;
  }

  affine_buffer_resource resource;

  std::array buffers{std::pmr::vector<float>{&resource},
                     std::pmr::vector<float>{&resource}};
  for (auto &buffer : buffers) {
    buffer.resize(elements);

    if (!affine_buffer_is_aligned(buffer))
      throw std::runtime_error("buffer alignment mismatch");
  }
  for (std::uint32_t i = 0; i != elements; ++i)
    buffers[0][i] = static_cast<float>(i % 1024);

  const auto chunk = arm == "direct-full" ? elements : segment;

  std::uint64_t retries{}, prime_sum{};

  perf_placement::snapshot placement_before, placement_after;

  placement_observation placement_observer;

  perf_measure::window timing;

  const auto measure = [&](auto execute) {
    placement_before = perf_placement::capture();

    for (auto &buffer : buffers)
      prime_sum += prepare_cache(buffer, cache);

    timing.begin();

    for (std::uint32_t turn = 0; turn != count; ++turn)
      execute(turn);

    timing.finish_execution();

    placement_observer = capture_placement_after(placement_after);
  };

  const auto body = [&](std::uint32_t turn) noexcept {
    run_segments(buffers[turn % 2], buffers[1 - turn % 2], chunk);
  };
  if (arm == "direct-full" || arm == "direct-segmented") {
    measure(body);
  } else if (arm == "ts-inline") {
    measure([&](std::uint32_t turn) {
      auto sender = ex::then(ex::schedule(ex::inline_scheduler{}),
                             [&, turn]() noexcept { body(turn); });
      sf::this_thread::sync_wait(std::move(sender)).value();
    });
  } else {
    with_runtime([&](sf::runtime &runtime) {
      if (arm == "ts-managed") {
        measure([&](std::uint32_t turn) {
          auto deadline = clock_type::time_point{};

          for (;;) {
            try {
              auto sender = ex::then(ex::schedule(runtime.task_scheduler()),
                                     [&, turn]() noexcept { body(turn); });
              sf::this_thread::sync_wait(std::move(sender)).value();

              return;
            } catch (ex::fixed_pool_error error) {
              const auto now = clock_type::now();
              if (deadline == clock_type::time_point{})
                deadline = now + std::chrono::seconds{1};
              if (error != ex::fixed_pool_error::busy || now >= deadline)
                throw std::runtime_error("managed TS rejected work");

              ++retries;

              std::this_thread::yield();
            }
          }
        });

        return;
      }

      auto scheduler = runtime.vector_scheduler();

      const auto handle = sf::cpu::register_kernel(scheduler, {});
      if (!handle)
        throw unsupported("registered AVX2 kernel unavailable");

      namespace memory = sf::memory;

      memory::root_account root;

      const auto length = elements * sizeof(float);
      if (!root.configure(2 * length, 1, 2))
        throw std::runtime_error("buffer account configuration failed");

      memory::unit_slot first(root), second(root);
      const std::array requests{
          memory::reserve_request{&first,
                                  std::as_writable_bytes(std::span{buffers[0]}),
                                  length, alignof(float)},
          memory::reserve_request{&second,
                                  std::as_writable_bytes(std::span{buffers[1]}),
                                  length, alignof(float)}};

      std::array<memory::reservation, 2> reservations;
      if (!root.try_reserve(requests, reservations))
        throw std::runtime_error("buffer reservation failed");

      const std::array leases{reservations[0].materialize(),
                              reservations[1].materialize()};
      const std::array bindings{
          sf::cpu::kernel_bindings{
              memory::const_buffer_lease::slice(leases[0], 0, length).value(),
              leases[1]},
          sf::cpu::kernel_bindings{
              memory::const_buffer_lease::slice(leases[1], 0, length).value(),
              leases[0]}};
      measure([&](std::uint32_t turn) {
        auto deadline = clock_type::time_point{};

        for (;;) {
          try {
            auto sender =
                sf::cpu::dispatch(scheduler, *handle, bindings[turn % 2],
                                  {.scale = 1.0F, .bias = 1.0F});
            sf::this_thread::sync_wait(std::move(sender)).value();

            return;
          } catch (sf::cpu::dispatch_error error) {
            const auto now = clock_type::now();
            if (deadline == clock_type::time_point{})
              deadline = now + std::chrono::seconds{1};
            if (error != sf::cpu::dispatch_error::busy || now >= deadline)
              throw std::runtime_error("registered VES rejected work");

            ++retries;

            std::this_thread::yield();
          }
        }
      });
    });
  }

  timing.finish_drain();

  std::uint64_t checksum{};
  if (!verify_affine_pair(buffers[0], buffers[1], count, checksum))
    throw std::runtime_error("affine output differs from reference");

  const bool placement_valid =
      perf_placement::matched(placement_before, placement_after, pinned_cpu);

  std::cout << "{\"status\":\"" << (placement_valid ? "ok" : "invalid")
            << "\",\"arm\":\"" << arm
            << "\",\"runtime_hooks_compiled\":" << runtime_hooks_compiled
            << ",\"release_eligible\":false"
            << ",\"completed_operations\":" << count
            << ",\"elements\":" << elements << ",\"segment_elements\":" << chunk
            << ",\"segments_per_operation\":"
            << (std::uint64_t{elements} + chunk - 1) / chunk
            << ",\"planned_segments\":"
            << std::uint64_t{count} *
                   ((std::uint64_t{elements} + chunk - 1) / chunk)
            << ",\"planned_logical_bytes\":"
            << std::uint64_t{count} * elements * 8 << ',';
  perf_batch::write_actual_work(std::cout, true, count,
                                (std::uint64_t{elements} + chunk - 1) / chunk,
                                elements);

  std::cout << ",\"effective_segment_limit\":"
            << (arm == "ves-registered" ? std::min(chunk, 4096U) : chunk)
            << ",\"combined_buffer_bytes\":" << std::uint64_t{elements} * 8
            << ",\"buffer_alignment_bytes\":64"
            << ",\"cache_protocol\":\"" << cache << "\""
            << ",\"cache_prime_sum\":" << prime_sum
            << ",\"wall_ns\":" << timing.execution_wall_ns
            << ",\"execution_process_cpu_ns\":" << timing.execution_cpu_ns
            << ",\"drain_inclusive_wall_ns\":" << timing.drain_wall_ns
            << ",\"process_cpu_ns\":" << timing.drain_cpu_ns
            << ",\"placement_observer_wall_ns\":" << placement_observer.wall_ns
            << ",\"placement_observer_caller_cpu_ns\":";
  if (placement_observer.caller_cpu_valid)
    std::cout << placement_observer.caller_cpu_ns;
  else
    std::cout << "null";

  std::cout << ",\"busy_retries\":" << retries << ",\"checksum\":" << checksum;
  perf_placement::write(std::cout, placement_before, placement_after,
                        pinned_cpu);
  std::cout << "}\n";

  return placement_valid ? 0 : 1;
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc < 5 || argc > 11)
      throw std::invalid_argument(
          "usage: perf-obs-02 ARM COUNT ELEMENTS SEGMENT "
          "[INFLIGHT] [--cache warm|cold] [--diagnostic]");

    int next = 5;

    std::uint32_t lanes{};

    const bool lanes_supplied =
        next < argc && std::string_view(argv[next]).substr(0, 2) != "--";
    if (lanes_supplied)
      lanes = number(argv[next++]);

    std::string_view cache = "none";

    bool diagnostic = false;

    std::uint32_t pool_size = lanes;

    bool pool_supplied = false;

    while (next < argc) {
      const std::string_view option = argv[next++];
      if (option == "--diagnostic" && !diagnostic) {
        diagnostic = true;
      } else if (option == "--pool" && next < argc && !pool_supplied) {
        pool_size = number(argv[next++]);
        pool_supplied = true;
      } else if (option == "--cache" && cache == "none" && next < argc) {
        cache = argv[next++];
        if (cache != "warm" && cache != "cold")
          throw std::invalid_argument("expected --cache warm|cold");
      } else {
        throw std::invalid_argument("unexpected command argument");
      }
    }
    if (next != argc)
      throw std::invalid_argument("unexpected command argument");

    if (pool_supplied && !lanes_supplied)
      throw std::invalid_argument("--pool requires an INFLIGHT argument");

    if (lanes != 0)
      return run_batch(argv[1], number(argv[2]), number(argv[3]),
                       number(argv[4]), lanes, pool_size, cache, diagnostic);

    if (argc > 5 && std::string_view(argv[5]).substr(0, 2) != "--")
      throw std::invalid_argument("in-flight bound must be positive");

    if (diagnostic)
      throw unsupported("phase diagnostics require a managed batch");

    return run(argv[1], number(argv[2]), number(argv[3]), number(argv[4]),
               cache);
  } catch (unsupported const &error) {
    std::cerr << "UNSUPPORTED: " << error.what() << '\n';
    return 77;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

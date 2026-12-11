#include "contention_fixture.hpp"

#include <sched-flow/execution.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/sync_wait.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {
namespace sf = sched_flow;
namespace ex = sf::execution;
using contention_fixture::clock_type;
using contention_fixture::ns;
using contention_fixture::number;

struct metrics {
  unsigned completed{};
  std::uint64_t busy{}, full{};
  ns accepted_attempt_to_body{}, body_to_wakeup{};
  ns idle_time{}, idle_overshoot{};
  std::vector<ns> latency;
};

void run(unsigned submitters, unsigned workers, unsigned capacity,
         unsigned per_submitter, std::span<const int> placement,
         std::chrono::microseconds idle, bool report_latency, bool pinned) {
  if (submitters * per_submitter > 4'000'000)
    throw std::invalid_argument("operation budget exceeds benchmark bounds");
  if (idle * (per_submitter - 1) > std::chrono::seconds{5})
    throw std::invalid_argument(
        "idle schedule exceeds five seconds per submitter");

  ex::fixed_thread_pool pool(workers, capacity,
                             pinned ? ex::fixed_pool_placement::pinned_vector
                                    : ex::fixed_pool_placement::portable);
  auto scheduler = pool.get_scheduler();

  std::vector<metrics> rows(submitters);
  if (report_latency)
    for (auto &row : rows)
      row.latency.reserve(per_submitter);

  const auto elapsed = contention_fixture::run_workers(
      submitters, placement,
      [&](unsigned id, const std::atomic_bool &failed,
          clock_type::time_point deadline) {
        auto &row = rows[id];

        std::optional<clock_type::time_point> first_attempt;

        while (!failed.load(std::memory_order_relaxed) &&
               row.completed != per_submitter) {
          const auto operation = id * per_submitter + row.completed;

          const auto submitted = clock_type::now();
          if (submitted >= deadline)
            throw std::runtime_error("scheduler exceeded fixture deadline");
          if (report_latency && !first_attempt)
            first_attempt = submitted;

          try {
            auto source =
                ex::then(ex::schedule(scheduler), [operation]() noexcept {
                  return std::pair{operation, clock_type::now()};
                });
            const auto outcome = sf::this_thread::sync_wait(std::move(source));

            const auto delivered = clock_type::now();

            if (!outcome)
              throw std::runtime_error("scheduler stopped accepted operation");

            const auto [observed, body] = std::get<0>(*outcome);
            if (observed != operation || body < submitted || delivered < body)
              throw std::runtime_error(
                  "completion identity or timestamp invalid");

            ++row.completed;
            row.accepted_attempt_to_body +=
                std::chrono::duration_cast<ns>(body - submitted);

            row.body_to_wakeup +=
                std::chrono::duration_cast<ns>(delivered - body);
            if (first_attempt) {
              row.latency.push_back(
                  std::chrono::duration_cast<ns>(delivered - *first_attempt));
              first_attempt.reset();
            }

            if (idle.count() && row.completed < per_submitter) {
              const auto wake = delivered + idle;
              std::this_thread::sleep_until(wake);

              const auto resumed = clock_type::now();
              if (resumed < wake)
                throw std::runtime_error(
                    "submitter resumed before its idle boundary");

              row.idle_time +=
                  std::chrono::duration_cast<ns>(resumed - delivered);
              row.idle_overshoot +=
                  std::chrono::duration_cast<ns>(resumed - wake);
            }
          } catch (ex::fixed_pool_error error) {
            if (error == ex::fixed_pool_error::busy)
              ++row.busy;
            else if (error == ex::fixed_pool_error::queue_full)
              ++row.full;
            else
              throw;

            std::this_thread::yield();
          }
        }
      });

  pool.finish();
  pool.join();

  if (elapsed.failed)
    throw std::runtime_error(
        "scheduler did not deliver all expected operation IDs");

  for (const auto &row : rows)
    if (row.completed != per_submitter)
      throw std::runtime_error(
          "scheduler completion count disagrees with offers");

  std::cout
      << "{\"schema_version\":1,\"benchmark\":\"hosted-scheduler-contention\""
      << ",\"submitters\":" << submitters << ",\"workers\":" << workers
      << ",\"capacity\":" << capacity
      << ",\"completed\":" << submitters * per_submitter
      << ",\"wall_ns\":" << elapsed.wall.count() << ",\"process_cpu_ns\":";
  if (elapsed.cpu)
    std::cout << elapsed.cpu->count()
              << ",\"process_cpu_status\":\"available\"";
  else
    std::cout << "null,\"process_cpu_status\":\"clock-unavailable\"";

  const auto write_counter = [](std::optional<std::uint64_t> value) {
    if (value)
      std::cout << *value;
    else
      std::cout << "null";
  };

  std::cout << ",\"idle_us\":" << idle.count()
            << ",\"process_voluntary_context_switches\":";

  write_counter(elapsed.voluntary_switches);

  std::cout << ",\"process_involuntary_context_switches\":";

  write_counter(elapsed.involuntary_switches);
  if (elapsed.voluntary_switches && elapsed.involuntary_switches)
    std::cout << ",\"context_switch_status\":\"available\"";
  else
    std::cout << ",\"context_switch_status\":\"unavailable\",\"context_switch_"
                 "reason\":"
                 "\"getrusage-unavailable-or-invalid-delta\"";

  std::cout << ",\"submitter_metrics\":[";

  for (unsigned id = 0; id < rows.size(); ++id) {
    const auto &row = rows[id];
    if (id)
      std::cout << ',';

    std::cout << "{\"completed\":" << row.completed << ",\"busy\":" << row.busy
              << ",\"queue_full\":" << row.full
              << ",\"accepted_attempt_to_body_total_ns\":"
              << row.accepted_attempt_to_body.count()
              << ",\"body_to_submitter_wakeup_total_ns\":"
              << row.body_to_wakeup.count()
              << ",\"idle_total_ns\":" << row.idle_time.count()
              << ",\"idle_overshoot_total_ns\":" << row.idle_overshoot.count()
              << '}';
  }

  std::cout << ']';
  if (pinned)
    std::cout << ",\"worker_placement\":\"distinct-physical-cores\"";

  if (report_latency) {
    std::vector<ns> samples;

    samples.reserve(submitters * per_submitter);
    for (const auto &row : rows)
      samples.insert(samples.end(), row.latency.begin(), row.latency.end());

    const auto p99 =
        samples.begin() +
        static_cast<std::ptrdiff_t>((99 * samples.size() + 99) / 100 - 1);
    std::ranges::nth_element(samples, p99);
    std::cout << ",\"first_attempt_to_delivery_p99_ns\":" << p99->count();
  }

  contention_fixture::write_placement(elapsed);

  std::cout << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    const char *cpu_list = nullptr;

    std::chrono::microseconds idle{};

    bool report_latency{};

    bool pinned{};

    for (int index = 5; index < argc; index += 2) {
      if (index + 1 >= argc)
        throw std::invalid_argument("missing scheduler fixture option value");

      const auto option = std::string_view{argv[index]};
      if (option == "--cpus" && !cpu_list)
        cpu_list = argv[index + 1];
      else if (option == "--idle-us" && !idle.count())
        idle = std::chrono::microseconds{number(argv[index + 1], 500'000)};
      else if (option == "--latency" && !report_latency &&
               std::string_view{argv[index + 1]} == "1")
        report_latency = true;
      else if (option == "--pinned" && !pinned &&
               std::string_view{argv[index + 1]} == "1")
        pinned = true;
      else
        throw std::invalid_argument(
            "unknown or repeated scheduler fixture option");
    }
    if (argc < 5)
      throw std::invalid_argument("usage: scheduler-contention SUBMITTERS "
                                  "WORKERS CAPACITY OPS_PER_SUBMITTER [--cpus "
                                  "CPU_LIST] [--idle-us US] [--latency 1] "
                                  "[--pinned 1]");

    const auto submitters = number(argv[1], 32);
    const auto placement =
        cpu_list ? contention_fixture::worker_cpus(cpu_list, submitters)
                 : std::vector<int>{};
    run(submitters, number(argv[2], 32), number(argv[3], 65'536),
        number(argv[4], 1'000'000), placement, idle, report_latency, pinned);

    return 0;
  } catch (const cpu_fixture::unsupported &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

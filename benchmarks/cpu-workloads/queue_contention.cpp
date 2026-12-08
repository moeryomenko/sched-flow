#include "contention_fixture.hpp"

#include <sched-flow/ext/queue.hpp>
#include <sched-flow/static-connect.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
using contention_fixture::clock_type;
using contention_fixture::number;
using cpu_fixture::unsupported;
using sched_flow::queue_status;
namespace ex = sched_flow::execution;

struct static_receiver {
  using receiver_concept = ex::receiver_t;
  unsigned *result;
  bool *complete;

  auto get_env() const noexcept -> ex::empty_env { return {}; }
  void set_value(unsigned value) && noexcept {
    *result = value;
    *complete = true;
  }
};

struct operation_slot {
  static constexpr auto layout =
      *ex::static_connection_requirements<decltype(ex::just(0U)),
                                          static_receiver>();
  alignas(layout.alignment) std::array<std::byte, layout.bytes> backing{};
  ex::static_operation_storage storage{backing};
};

void run_operations(unsigned workers, unsigned slot_count, unsigned operations,
                    std::span<const int> placement) {
  const auto total = workers * operations;
  if (total > 4'000'000)
    throw std::invalid_argument("operation budget exceeds benchmark bounds");

  auto slots = std::make_unique<operation_slot[]>(slot_count);

  std::vector<std::uint64_t> busy(workers);

  const auto elapsed = contention_fixture::run_workers(
      workers, placement,
      [&](unsigned worker, const std::atomic_bool &failed,
          clock_type::time_point deadline) {
        for (unsigned index = 0; index != operations;) {
          if (failed.load(std::memory_order_relaxed))
            return;

          auto &slot = slots[worker % slot_count].storage;
          const auto id = worker * operations + index;

          unsigned delivered{};

          bool complete = false;

          auto operation = ex::try_prepare_static_connection(
              slot, ex::just(id), static_receiver{&delivered, &complete});
          if (!operation) {
            if (operation.error() != ex::static_storage_error::busy)
              throw std::runtime_error(
                  "valid static slot rejected preparation");

            if (clock_type::now() >= deadline)
              throw std::runtime_error(
                  "static operation reservation timed out");

            ++busy[worker];

            std::this_thread::yield();

            continue;
          }

          operation->start();

          if (!complete || delivered != id)
            throw std::runtime_error(
                "static operation completed with the wrong identity");

          operation->reset();

          ++index;
        }
      });
  for (unsigned slot = 0; slot < slot_count; ++slot)
    if (!slots[slot].storage.idle())
      throw std::runtime_error(
          "static operation reservation survived retirement");

  std::cout << "{\"schema_version\":1,\"benchmark\":\"static-operation-state\""
            << ",\"workers\":" << workers << ",\"slots\":" << slot_count
            << ",\"backing_bytes_per_slot\":" << operation_slot::layout.bytes
            << ",\"completed\":" << total
            << ",\"wall_ns\":" << elapsed.wall.count()
            << ",\"process_cpu_ns\":";
  if (elapsed.cpu)
    std::cout << elapsed.cpu->count()
              << ",\"process_cpu_status\":\"available\"";
  else
    std::cout << "null,\"process_cpu_status\":\"clock-unavailable\"";

  std::cout << ",\"busy_by_worker\":[";

  for (unsigned worker = 0; worker != workers; ++worker) {
    if (worker)
      std::cout << ',';

    std::cout << busy[worker];
  }

  std::cout << ']';

  contention_fixture::write_placement(elapsed);

  std::cout << "}\n";
}

void run_counters(std::string_view layout, unsigned workers, unsigned updates,
                  std::span<const int> placement) {
  using counter = std::atomic_uint64_t;

  const bool shared = layout == "counter-shared";

  const bool padded = layout == "counter-padded";
  if (!shared && !padded && layout != "counter-packed")
    throw std::invalid_argument("unknown counter layout");

  if (workers * updates > 4'000'000)
    throw std::invalid_argument("operation budget exceeds benchmark bounds");
  const auto line = ::sysconf(_SC_LEVEL1_DCACHE_LINESIZE);
  const bool known_line = line >= static_cast<long>(sizeof(counter)) &&
                          line <= 4096 && line % sizeof(counter) == 0;
  if (!known_line && !shared)
    throw unsupported("the cache line size is unavailable");

  const auto cache_line = known_line ? static_cast<std::size_t>(line) : 0U;
  const auto slots = known_line ? cache_line / sizeof(counter) : 1U;
  const auto stride = padded ? slots : 1U;
  std::vector<counter> storage(workers * stride + slots);
  const auto address = reinterpret_cast<std::uintptr_t>(storage.data());

  const auto shift =
      known_line ? (cache_line - address % cache_line) % cache_line : 0U;
  if (shift % sizeof(counter) != 0 || !counter::is_always_lock_free)
    throw unsupported("an aligned lock-free counter layout is unavailable");

  auto *const counters = storage.data() + shift / sizeof(counter);
  const auto elapsed = contention_fixture::run_workers(
      workers, placement,
      [&](unsigned id, const std::atomic_bool &failed,
          clock_type::time_point deadline) {
        auto &target = counters[shared ? 0 : id * stride];

        for (unsigned index = 0; index != updates;) {
          if (failed.load(std::memory_order_relaxed))
            return;

          if (clock_type::now() >= deadline)
            throw std::runtime_error("counter update timed out");

          const auto end = index + std::min(updates - index, 4096U);
          for (; index != end; ++index)
            target.fetch_add(1, std::memory_order_seq_cst);
        }
      });

  const auto total = workers * updates;
  for (unsigned id = 0; id < (shared ? 1U : workers); ++id)
    if (counters[id * stride].load(std::memory_order_relaxed) !=
        (shared ? total : updates))
      throw std::runtime_error("counter total differs from completed work");

  std::cout << "{\"schema_version\":1,\"benchmark\":\"atomic-counter\""
            << ",\"layout\":\"" << layout << "\",\"workers\":" << workers
            << ",\"completed\":" << total
            << ",\"wall_ns\":" << elapsed.wall.count()
            << ",\"counter_stride_bytes\":"
            << (shared ? 0 : stride * sizeof(counter))
            << ",\"cache_line_bytes\":";
  if (known_line)
    std::cout << cache_line;
  else
    std::cout << "null";

  std::cout << ",\"cache_line_status\":\""
            << (known_line ? "available" : "unavailable") << "\""
            << ",\"process_cpu_ns\":";
  if (elapsed.cpu)
    std::cout << elapsed.cpu->count()
              << ",\"process_cpu_status\":\"available\"";
  else
    std::cout << "null,\"process_cpu_status\":\"clock-unavailable\"";

  contention_fixture::write_placement(elapsed);

  std::cout << "}\n";
}

struct worker_metrics {
  std::uint64_t completed{};
  std::uint64_t busy{};
  std::uint64_t backpressure{};
  std::uint64_t yields{};
};

void run(unsigned producers, unsigned consumers, unsigned capacity,
         unsigned per_producer, std::span<const int> placement) {
  const auto total = producers * per_producer;
  if (total > 4'000'000)
    throw std::invalid_argument("operation budget exceeds benchmark bounds");

  sched_flow::bounded_queue<unsigned> queue(capacity);

  std::vector<unsigned> transferred(total);

  std::vector<worker_metrics> metrics(producers + consumers);

  std::atomic_uint consumed{};

  const auto retry = [&](worker_metrics &row, queue_status status,
                         queue_status expected,
                         clock_type::time_point deadline) {
    if (status == queue_status::busy)
      ++row.busy;
    else if (status == expected)
      ++row.backpressure;
    else
      return false;

    ++row.yields;

    std::this_thread::yield();

    return clock_type::now() < deadline;
  };
  const auto elapsed = contention_fixture::run_workers(
      producers + consumers, placement,
      [&](unsigned id, std::atomic_bool &failed,
          clock_type::time_point deadline) {
        auto &row = metrics[id];
        if (id < producers) {
          while (!failed.load(std::memory_order_relaxed) &&
                 row.completed != per_producer) {
            const auto operation =
                id * per_producer + static_cast<unsigned>(row.completed);

            const auto status = queue.try_push(operation);
            if (status == queue_status::success)
              ++row.completed;
            else if (!retry(row, status, queue_status::full, deadline))
              failed.store(true, std::memory_order_relaxed);
          }

          return;
        }

        while (!failed.load(std::memory_order_relaxed) &&
               consumed.load(std::memory_order_relaxed) < total) {
          const auto item = queue.try_pop();
          if (!item) {
            if (!retry(row, item.error(), queue_status::empty, deadline))
              failed.store(true, std::memory_order_relaxed);

            continue;
          }

          const auto index = consumed.fetch_add(1, std::memory_order_relaxed);
          if (index >= total) {
            failed.store(true, std::memory_order_relaxed);
            break;
          }

          transferred[index] = *item;
          ++row.completed;
        }
      });
  queue.close();

  const auto remaining = queue.try_pop();
  if (elapsed.failed || consumed.load() != total || remaining ||
      remaining.error() != queue_status::closed)
    throw std::runtime_error("queue did not transfer each ID exactly once");

  if (consumers == 1) {
    std::vector<unsigned> next(producers);
    for (const auto value : transferred) {
      if (value >= total ||
          value % per_producer != next[value / per_producer]++)
        throw std::runtime_error(
            "single consumer observed non-FIFO producer order");
    }
  }

  std::ranges::sort(transferred);
  for (unsigned index = 0; index < total; ++index)
    if (transferred[index] != index)
      throw std::runtime_error("queue transferred a duplicate or unknown ID");

  std::cout << "{\"schema_version\":1,\"benchmark\":\"bounded-queue\""
            << ",\"producers\":" << producers << ",\"consumers\":" << consumers
            << ",\"capacity\":" << capacity << ",\"completed\":" << total
            << ",\"wall_ns\":" << elapsed.wall.count()
            << ",\"process_cpu_ns\":";
  if (!elapsed.cpu)
    std::cout << "null,\"process_cpu_status\":\"clock-unavailable\"";
  else
    std::cout << elapsed.cpu->count()
              << ",\"process_cpu_status\":\"available\"";

  std::cout << ",\"workers\":[";

  for (unsigned id = 0; id < metrics.size(); ++id) {
    const auto &row = metrics[id];
    if (id)
      std::cout << ',';

    std::cout << "{\"role\":\"" << (id < producers ? "producer" : "consumer")
              << "\",\"completed\":" << row.completed
              << ",\"busy\":" << row.busy
              << ",\"backpressure\":" << row.backpressure
              << ",\"yields\":" << row.yields << '}';
  }

  std::cout << ']';

  contention_fixture::write_placement(elapsed);

  std::cout << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    const char *cpu_list = nullptr;
    if (argc >= 3 && std::string_view{argv[argc - 2]} == "--cpus") {
      cpu_list = argv[argc - 1];
      argc -= 2;
    }
    if (argc == 4) {
      const auto workers = number(argv[2], 32);
      const auto placement =
          cpu_list ? contention_fixture::worker_cpus(cpu_list, workers)
                   : std::vector<int>{};
      run_counters(argv[1], workers, number(argv[3], 1'000'000), placement);

      return 0;
    }
    if (argc != 5)
      throw std::invalid_argument(
          "usage: queue-contention PRODUCERS CONSUMERS "
          "CAPACITY OPS_PER_PRODUCER [--cpus CPU_LIST]");

    if (std::string_view{argv[1]} == "operation-state") {
      const auto workers = number(argv[2], 32);
      const auto placement =
          cpu_list ? contention_fixture::worker_cpus(cpu_list, workers)
                   : std::vector<int>{};
      run_operations(workers, number(argv[3], 32), number(argv[4], 1'000'000),
                     placement);

      return 0;
    }

    const auto producers = number(argv[1], 32);
    const auto consumers = number(argv[2], 32);
    const auto placement =
        cpu_list
            ? contention_fixture::worker_cpus(cpu_list, producers + consumers)
            : std::vector<int>{};
    run(producers, consumers, number(argv[3], 65'536),
        number(argv[4], 1'000'000), placement);

    return 0;
  } catch (const unsupported &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

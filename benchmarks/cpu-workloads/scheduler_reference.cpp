#include "contention_fixture.hpp"

#include <bit>
#include <condition_variable>
#include <cstdint>
#include <dlfcn.h>
#include <mutex>
#include <stdexcept>
#include <string_view>

#ifdef SCHED_FLOW_COMPARE_TBB
#include <oneapi/tbb/task_arena.h>
#include <oneapi/tbb/version.h>
#else
#include <sched-flow/hosted.hpp>
#include <sched-flow/sync_wait.hpp>
#endif

namespace {
namespace cf = contention_fixture;

std::uint64_t useful_work(std::uint64_t input) {
  for (unsigned step = 0; step < 128; ++step)
    input = std::rotl(input ^ 0x9e3779b97f4a7c15ULL, 11) + step;

  return input;
}

struct result {
  std::uint64_t value{};
  int cpu{-1};
};

#ifdef SCHED_FLOW_COMPARE_TBB
class executor {
public:
  static constexpr std::string_view name = "onetbb";
  explicit executor(unsigned workers) : arena_{static_cast<int>(workers), 0} {
    arena_.initialize();
  }
  template <typename Body>
  result execute(Body body, cf::clock_type::time_point) {
    std::mutex mutex;
    std::condition_variable done;
    bool ready = false;
    result output{};
    arena_.enqueue([&] {
      const auto value = body();
      std::lock_guard lock(mutex);
      output = value;
      ready = true;
      done.notify_one();
    });
    std::unique_lock lock(mutex);
    done.wait(lock, [&] { return ready; });
    return output;
  }
  void finish() { arena_.terminate(); }
  static void write_library() {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<const void *>(&TBB_runtime_interface_version),
                &info) ||
        !info.dli_fname)
      throw std::runtime_error("cannot determine loaded oneTBB library");
    const std::string_view path{info.dli_fname};
    if (path.find_first_of("\\\"\n\r\t") != std::string_view::npos)
      throw std::runtime_error("unsupported oneTBB library path");
    std::cout << ",\"loaded_library\":\"" << path << '"';
  }

private:
  oneapi::tbb::task_arena arena_;
};
#else
class executor {
public:
  static constexpr std::string_view name = "sched-flow";
  explicit executor(unsigned workers) : pool_{workers, workers} {}
  template <typename Body>
  result execute(Body body, cf::clock_type::time_point deadline) {
    namespace ex = sched_flow::execution;

    for (;;) {
      try {
        auto source = ex::then(ex::schedule(pool_.get_scheduler()), body);

        auto completed = sched_flow::this_thread::sync_wait(std::move(source));
        if (!completed)
          throw std::runtime_error("hosted schedule stopped");

        return std::get<0>(*completed);
      } catch (ex::fixed_pool_error error) {
        if ((error != ex::fixed_pool_error::busy &&
             error != ex::fixed_pool_error::queue_full) ||
            cf::clock_type::now() >= deadline)
          throw;

        std::this_thread::yield();
      }
    }
  }
  void finish() {
    pool_.finish();
    pool_.join();
  }
  static void write_library() {}

private:
  sched_flow::execution::fixed_thread_pool pool_;
};
#endif

struct worker {
  unsigned operations{};
  std::uint64_t witness{};
};

void run(unsigned count, unsigned seed, std::span<const int> placement) {
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  for (auto cpu : placement)
    CPU_SET(cpu, &allowed);
  if (::sched_setaffinity(0, sizeof(allowed), &allowed) != 0)
    throw std::invalid_argument("worker CPU mask unavailable");

  executor scheduler(static_cast<unsigned>(placement.size()));
  std::vector<worker> workers(placement.size());
  const auto elapsed = cf::run_workers(
      static_cast<unsigned>(placement.size()), placement,
      [&](unsigned id, const std::atomic_bool &failed,
          cf::clock_type::time_point deadline) {
        auto &worker = workers[id];

        for (unsigned i = 0; i < count; ++i) {
          if (failed.load(std::memory_order_relaxed) ||
              cf::clock_type::now() >= deadline)
            throw std::runtime_error(
                "scheduler reference exceeded fixture deadline");

          const auto input = static_cast<std::uint64_t>(seed) +
                             static_cast<std::uint64_t>(id) * count + i;

          const auto origin = std::this_thread::get_id();
          const auto output = scheduler.execute(
              [input, origin] {
                auto cpu = std::this_thread::get_id() == origin
                               ? -1
                               : ::sched_getcpu();

                return result{useful_work(input), cpu};
              },
              deadline);

          if (std::ranges::find(placement, output.cpu) == placement.end())
            throw std::runtime_error("task ran inline or escaped CPU mask");

          worker.witness ^= output.value;
          ++worker.operations;
        }
      });
  scheduler.finish();

  if (elapsed.failed)
    throw std::runtime_error("scheduler reference qualification failed");
  std::cout << "{\"schema_version\":1,\"scheduler\":\"" << executor::name
            << "\",\"scheduler_version\":\"" << SCHED_FLOW_REFERENCE_VERSION
            << "\",\"operations_per_worker\":" << count << ",\"seed\":" << seed
            << ",\"wall_ns\":" << elapsed.wall.count();
  executor::write_library();

  cf::write_placement(elapsed);

  std::cout << ",\"workers\":[";

  bool first = true;
  for (auto const &worker : workers) {
    if (!first)
      std::cout << ',';

    first = false;

    std::cout << "{\"operations\":" << worker.operations
              << ",\"witness\":" << worker.witness << '}';
  }

  std::cout << "]}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc != 5)
      throw std::invalid_argument(
          "usage: scheduler-reference OPS SEED WORKERS CPU_LIST");

    run(cf::number(argv[1], 10000), cf::number(argv[2], 1000000000),
        cf::worker_cpus(argv[4], cf::number(argv[3], 8)));
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

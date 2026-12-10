#include "../cpu-workloads/contention_fixture.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

#if defined(SCHED_FLOW_COMPARE_JEMALLOC)
#include <jemalloc/jemalloc.h>
#elif defined(SCHED_FLOW_COMPARE_TCMALLOC)
#include <gperftools/tcmalloc.h>
#else
#include <sched-flow/memory/resource.hpp>
#endif

namespace {
namespace cf = contention_fixture;

constexpr unsigned max_rounds = 2'000'000;
constexpr std::uint64_t latency_sample_interval = 1024;

struct allocator {
#if defined(SCHED_FLOW_COMPARE_JEMALLOC)
  static constexpr std::string_view name = "jemalloc";
  static void *allocate(std::size_t bytes) {
    return mallocx(bytes, MALLOCX_ALIGN(alignof(std::max_align_t)));
  }
  static void release(void *pointer, std::size_t) { dallocx(pointer, 0); }
  static auto symbol() { return &mallocx; }
#elif defined(SCHED_FLOW_COMPARE_TCMALLOC)
  static constexpr std::string_view name = "tcmalloc";
  static void *allocate(std::size_t bytes) { return tc_malloc(bytes); }
  static void release(void *pointer, std::size_t) { tc_free(pointer); }
  static auto symbol() { return &tc_malloc; }
#else
  static constexpr std::string_view name = "sched-flow";
  sched_flow::memory::scheduler_resource resource;
  void *allocate(std::size_t bytes) {
    return resource.try_allocate(bytes, alignof(std::max_align_t));
  }
  void release(void *pointer, std::size_t bytes) {
    resource.deallocate(pointer, bytes, alignof(std::max_align_t));
  }
#endif

  static void write_library() {
#if defined(SCHED_FLOW_COMPARE_JEMALLOC) || defined(SCHED_FLOW_COMPARE_TCMALLOC)
    Dl_info info{};
    if (dladdr(reinterpret_cast<const void *>(symbol()), &info) == 0 ||
        !info.dli_fname)
      throw std::runtime_error("cannot determine loaded allocator library");
    const std::string_view path{info.dli_fname};
    if (path.find_first_of("\\\"\n\r\t") != std::string_view::npos)
      throw std::runtime_error("unsupported allocator library path");
    std::cout << ",\"loaded_library\":\"" << path << '"';
#endif
  }
};

struct worker_result {
  std::uint64_t operations{}, bytes{}, witness{};
  std::vector<std::uint64_t> allocation_latency_ns;
  std::vector<std::uint64_t> deallocation_latency_ns;
  std::array<std::byte *, 32> pointers{};
  std::array<std::size_t, 32> requests{};
};

auto nearest_rank_99(std::vector<std::uint64_t> &samples) -> std::uint64_t {
  if (samples.empty())
    return 0;

  std::sort(samples.begin(), samples.end());
  auto const rank = (samples.size() * 99 + 99) / 100;

  return samples[rank - 1];
}

auto current_resident_kb() noexcept -> std::optional<std::uint64_t> {
  std::ifstream statm{"/proc/self/statm"};

  std::uint64_t total_pages{}, resident_pages{};
  if (!(statm >> total_pages >> resident_pages))
    return {};
  auto const page_size = ::sysconf(_SC_PAGESIZE);
  if (page_size <= 0)
    return {};

  return resident_pages * static_cast<std::uint64_t>(page_size) / 1024;
}

void run(unsigned rounds, unsigned seed, std::span<const int> placement,
         bool ring_frees) {
  constexpr unsigned width = 32;

  constexpr std::array<std::size_t, 9> sizes{16,  32,   64,   128, 256,
                                             512, 1024, 2048, 4096};

  allocator resource;

  std::vector<worker_result> workers(placement.size());
  std::barrier handoff{static_cast<std::ptrdiff_t>(placement.size())};

  std::atomic_bool handoff_failed{};

  auto const operations_per_worker = static_cast<std::uint64_t>(rounds) * width;

  auto const expected_samples =
      (operations_per_worker + latency_sample_interval - 1) /
      latency_sample_interval;
  for (auto &worker : workers) {
    worker.allocation_latency_ns.reserve(expected_samples);
    worker.deallocation_latency_ns.reserve(expected_samples);
  }

  const auto elapsed = cf::run_workers(
      static_cast<unsigned>(placement.size()), placement,
      [&](unsigned id, const std::atomic_bool &failed,
          cf::clock_type::time_point deadline) {
        auto &result = workers[id];

        auto &pointers = result.pointers;
        auto &requests = result.requests;

        for (unsigned round = 0; round < rounds; ++round) {
          auto const deadline_reached = cf::clock_type::now() >= deadline;
          if (ring_frees &&
              (failed.load(std::memory_order_relaxed) || deadline_reached))
            handoff_failed.store(true, std::memory_order_relaxed);
          if (!ring_frees &&
              (failed.load(std::memory_order_relaxed) || deadline_reached))
            throw std::runtime_error(
                "allocator reference exceeded fixture deadline");

          bool valid = true;

          for (unsigned index = 0; index < width; ++index) {
            const auto operation =
                static_cast<std::uint64_t>(round) * width + index;
            const auto size =
                sizes[(operation * 7 + std::uint64_t{id} * 3 + seed) %
                      sizes.size()];
            const auto tag =
                std::byte((operation + std::uint64_t{id} * 17 + seed) % 251);

            requests[index] = size;

            auto const sample_latency =
                operation % latency_sample_interval == 0;
            auto const allocation_start = sample_latency
                                              ? cf::clock_type::now()
                                              : cf::clock_type::time_point{};

            auto *pointer = static_cast<std::byte *>(resource.allocate(size));

            if (sample_latency)
              result.allocation_latency_ns.push_back(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      cf::clock_type::now() - allocation_start)
                      .count());

            pointers[index] = pointer;
            if (!pointer) {
              valid = false;
              continue;
            }

            valid &= reinterpret_cast<std::uintptr_t>(pointer) %
                         alignof(std::max_align_t) ==
                     0;
            auto *volatile_bytes = static_cast<volatile std::byte *>(pointer);
            volatile_bytes[0] = tag;
            volatile_bytes[size - 1] = tag ^ std::byte{0xa5};
          }

          if (ring_frees) {
            if (!valid)
              handoff_failed.store(true, std::memory_order_relaxed);

            handoff.arrive_and_wait();

            auto const owner =
                (id + static_cast<unsigned>(workers.size()) - 1) %
                static_cast<unsigned>(workers.size());
            auto &owner_state = workers[owner];

            bool remote_valid = true;

            for (unsigned offset = 0; offset < width; ++offset) {
              auto const index = (offset * 13 + seed + round) % width;
              auto const operation =
                  static_cast<std::uint64_t>(round) * width + index;

              auto *pointer = owner_state.pointers[index];
              if (!pointer)
                continue;

              auto const size = owner_state.requests[index];

              auto const tag = std::byte(
                  (operation + std::uint64_t{owner} * 17 + seed) % 251);

              auto const *volatile_bytes =
                  static_cast<const volatile std::byte *>(pointer);
              auto const first = volatile_bytes[0];
              auto const last = volatile_bytes[size - 1];
              remote_valid &= first == tag && last == (tag ^ std::byte{0xa5});
              result.operations += 1;
              result.bytes += size;
              result.witness += std::to_integer<unsigned>(first) +
                                std::to_integer<unsigned>(last);

              auto const sample_latency =
                  operation % latency_sample_interval == 0;
              auto const deallocation_start =
                  sample_latency ? cf::clock_type::now()
                                 : cf::clock_type::time_point{};

              resource.release(pointer, size);

              owner_state.pointers[index] = nullptr;

              if (sample_latency)
                result.deallocation_latency_ns.push_back(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        cf::clock_type::now() - deallocation_start)
                        .count());
            }

            if (!remote_valid)
              handoff_failed.store(true, std::memory_order_relaxed);

            handoff.arrive_and_wait();

            if (handoff_failed.load(std::memory_order_relaxed))
              throw std::runtime_error(
                  "ring-free allocation, payload, or deadline failure");

            continue;
          }

          for (unsigned offset = 0; offset < width; ++offset) {
            const auto index = (offset * 13 + seed + round) % width;
            const auto operation =
                static_cast<std::uint64_t>(round) * width + index;

            auto *pointer = pointers[index];
            if (!pointer)
              continue;

            const auto size = requests[index];

            const auto tag =
                std::byte((operation + std::uint64_t{id} * 17 + seed) % 251);

            const auto *volatile_bytes =
                static_cast<const volatile std::byte *>(pointer);
            const auto first = volatile_bytes[0];
            const auto last = volatile_bytes[size - 1];
            valid &= first == tag && last == (tag ^ std::byte{0xa5});
            result.operations += 1;
            result.bytes += size;
            result.witness += std::to_integer<unsigned>(first) +
                              std::to_integer<unsigned>(last);

            auto const sample_latency =
                operation % latency_sample_interval == 0;
            auto const deallocation_start = sample_latency
                                                ? cf::clock_type::now()
                                                : cf::clock_type::time_point{};

            resource.release(pointer, size);

            if (sample_latency)
              result.deallocation_latency_ns.push_back(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(
                      cf::clock_type::now() - deallocation_start)
                      .count());
          }

          if (!valid)
            throw std::runtime_error("allocation failure or payload mismatch");
        }
      });

  if (elapsed.failed)
    throw std::runtime_error("allocator reference qualification failed");

  std::vector<std::uint64_t> allocation_latency_ns;

  std::vector<std::uint64_t> deallocation_latency_ns;

  allocation_latency_ns.reserve(expected_samples * workers.size());

  deallocation_latency_ns.reserve(expected_samples * workers.size());
  for (auto &worker : workers) {
    allocation_latency_ns.insert(allocation_latency_ns.end(),
                                 worker.allocation_latency_ns.begin(),
                                 worker.allocation_latency_ns.end());
    deallocation_latency_ns.insert(deallocation_latency_ns.end(),
                                   worker.deallocation_latency_ns.begin(),
                                   worker.deallocation_latency_ns.end());
  }

  auto const allocation_p99_ns = nearest_rank_99(allocation_latency_ns);

  auto const deallocation_p99_ns = nearest_rank_99(deallocation_latency_ns);

  rusage usage{};
  auto const peak_rss_kb =
      ::getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss >= 0
          ? std::optional{static_cast<std::uint64_t>(usage.ru_maxrss)}
          : std::nullopt;
  auto const resident_kb = current_resident_kb();
  std::cout << "{\"schema_version\":1,\"allocator\":\"" << allocator::name
            << "\",\"allocator_version\":\"" << SCHED_FLOW_REFERENCE_VERSION
            << "\",\"rounds\":" << rounds << ",\"seed\":" << seed
            << ",\"free_mode\":\"" << (ring_frees ? "ring" : "local") << '"'
            << ",\"wall_ns\":" << elapsed.wall.count()
            << ",\"process_cpu_ns\":";
  if (elapsed.cpu)
    std::cout << elapsed.cpu->count();
  else
    std::cout << "null";

  std::cout << ",\"peak_rss_kb\":";
  if (peak_rss_kb)
    std::cout << *peak_rss_kb;
  else
    std::cout << "null";

  std::cout << ",\"resident_kb\":";
  if (resident_kb)
    std::cout << *resident_kb;
  else
    std::cout << "null";

  std::cout << ",\"latency_sample_interval\":" << latency_sample_interval
            << ",\"latency_sample_count\":" << allocation_latency_ns.size()
            << ",\"allocation_p99_ns\":" << allocation_p99_ns
            << ",\"deallocation_p99_ns\":" << deallocation_p99_ns;

  allocator::write_library();

  cf::write_placement(elapsed);

  std::cout << ",\"workers\":[";

  bool first = true;
  for (auto const &worker : workers) {
    if (!first)
      std::cout << ',';

    first = false;

    std::cout << "{\"operations\":" << worker.operations
              << ",\"requested_bytes\":" << worker.bytes
              << ",\"witness\":" << worker.witness << '}';
  }

  std::cout << "]}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc != 5 && argc != 6)
      throw std::invalid_argument(
          "usage: allocator-reference ROUNDS SEED WORKERS CPU_LIST "
          "[local|ring]");

    const auto rounds = cf::number(argv[1], max_rounds);
    const auto seed = cf::number(argv[2], 1000000000);

    const std::string_view mode = argc == 6 ? argv[5] : "local";

    const auto placement = cf::worker_cpus(argv[4], cf::number(argv[3], 8));
    if ((mode != "local" && mode != "ring") ||
        (mode == "ring" && placement.size() < 2))
      throw std::invalid_argument("invalid allocator free mode");

    run(rounds, seed, placement, mode == "ring");
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

#include "../cpu-workloads/contention_fixture.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>
#include <memory>
#include <stdexcept>
#include <string_view>

#if defined(SCHED_FLOW_COMPARE_JEMALLOC)
#include <jemalloc/jemalloc.h>
#elif defined(SCHED_FLOW_COMPARE_TCMALLOC)
#include <gperftools/tcmalloc.h>
#else
#include <sched-flow/memory/resource.hpp>
#endif

namespace {
namespace cf = contention_fixture;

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
};

void run(unsigned rounds, unsigned seed, std::span<const int> placement) {
  constexpr unsigned width = 32;

  constexpr std::array<std::size_t, 9> sizes{16,  32,   64,   128, 256,
                                             512, 1024, 2048, 4096};

  allocator resource;

  std::vector<worker_result> workers(placement.size());
  const auto elapsed = cf::run_workers(
      static_cast<unsigned>(placement.size()), placement,
      [&](unsigned id, const std::atomic_bool &failed,
          cf::clock_type::time_point deadline) {
        auto &result = workers[id];

        std::array<std::byte *, width> pointers{};

        std::array<std::size_t, width> requests{};

        for (unsigned round = 0; round < rounds; ++round) {
          if (failed.load(std::memory_order_relaxed) ||
              cf::clock_type::now() >= deadline)
            throw std::runtime_error(
                "allocator reference exceeded fixture deadline");

          bool valid = true;

          for (unsigned index = 0; index < width; ++index) {
            const auto operation =
                static_cast<std::uint64_t>(round) * width + index;
            const auto size =
                sizes[(operation * 7 + id * 3 + seed) % sizes.size()];
            const auto tag = std::byte((operation + id * 17 + seed) % 251);

            requests[index] = size;

            auto *pointer = static_cast<std::byte *>(resource.allocate(size));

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
          for (unsigned offset = 0; offset < width; ++offset) {
            const auto index = (offset * 13 + seed + round) % width;
            const auto operation =
                static_cast<std::uint64_t>(round) * width + index;

            auto *pointer = pointers[index];
            if (!pointer)
              continue;

            const auto size = requests[index];

            const auto tag = std::byte((operation + id * 17 + seed) % 251);

            const auto *volatile_bytes =
                static_cast<const volatile std::byte *>(pointer);
            const auto first = volatile_bytes[0];
            const auto last = volatile_bytes[size - 1];
            valid &= first == tag && last == (tag ^ std::byte{0xa5});
            result.operations += 1;
            result.bytes += size;
            result.witness += std::to_integer<unsigned>(first) +
                              std::to_integer<unsigned>(last);

            resource.release(pointer, size);
          }

          if (!valid)
            throw std::runtime_error("allocation failure or payload mismatch");
        }
      });

  if (elapsed.failed)
    throw std::runtime_error("allocator reference qualification failed");
  std::cout << "{\"schema_version\":1,\"allocator\":\"" << allocator::name
            << "\",\"allocator_version\":\"" << SCHED_FLOW_REFERENCE_VERSION
            << "\",\"rounds\":" << rounds << ",\"seed\":" << seed
            << ",\"wall_ns\":" << elapsed.wall.count();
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
    if (argc != 5)
      throw std::invalid_argument(
          "usage: allocator-reference ROUNDS SEED WORKERS CPU_LIST");

    const auto rounds = cf::number(argv[1], 10000);
    const auto seed = cf::number(argv[2], 1000000000);
    run(rounds, seed, cf::worker_cpus(argv[4], cf::number(argv[3], 8)));
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

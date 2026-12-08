#include "contention_fixture.hpp"

#include <array>
#include <cstdint>
#include <dlfcn.h>
#include <stdexcept>
#include <string_view>

#ifdef SCHED_FLOW_COMPARE_HIGHWAY
#include <hwy/targets.h>
namespace affine_reference {
std::size_t highway_affine(const float *, float *, std::size_t, float, float);
}
#else
#include <sched-flow/cpu.hpp>
namespace sched_flow::cpu::kernels {
// Private implementation symbol in the exact installed hosted archive.
void affine_avx2(std::span<const std::byte>, std::span<std::byte>,
                 dispatch_options, store_mode) noexcept;
} // namespace sched_flow::cpu::kernels
#endif

namespace {
namespace cf = contention_fixture;
constexpr std::size_t elements = 4096;

struct result {
  std::size_t elements_processed{};
  std::uint64_t witness{};
  std::size_t lanes{};
};

void run(unsigned rounds, unsigned seed, std::span<const int> placement) {
#ifndef SCHED_FLOW_COMPARE_HIGHWAY
  if (!__builtin_cpu_supports("avx2"))
    throw cpu_fixture::unsupported("Sched-Flow AVX2 kernel unavailable");
#endif
  std::vector<std::array<std::array<float, elements>, 2>> values(
      placement.size());
  for (std::size_t id = 0; id < placement.size(); ++id)
    for (std::size_t i = 0; i < elements; ++i)
      values[id][0][i] = static_cast<float>((i + seed + id * 17) % 1024);

  std::vector<result> results(placement.size());
  const auto elapsed = cf::run_workers(
      static_cast<unsigned>(placement.size()), placement,
      [&](unsigned id, const std::atomic_bool &failed,
          cf::clock_type::time_point deadline) {
        auto &buffers = values[id];

        for (unsigned round = 0; round < rounds; ++round) {
          if (failed.load(std::memory_order_relaxed) ||
              cf::clock_type::now() >= deadline)
            throw std::runtime_error(
                "vector reference exceeded fixture deadline");

          const auto &input = buffers[round % 2];
          auto &output = buffers[1 - round % 2];
#ifdef SCHED_FLOW_COMPARE_HIGHWAY
          results[id].lanes = affine_reference::highway_affine(
              input.data(), output.data(), elements, 1.0F, 1.0F);
#else
          sched_flow::cpu::kernels::affine_avx2(
              std::as_bytes(std::span{input}),
              std::as_writable_bytes(std::span{output}),
              {.scale = 1.0F, .bias = 1.0F},
              sched_flow::cpu::store_mode::temporal);

          results[id].lanes = 8;
#endif
          results[id].elements_processed += elements;
        }
      });

  if (elapsed.failed)
    throw std::runtime_error("vector reference qualification failed");

  for (std::size_t id = 0; id < placement.size(); ++id)
    for (std::size_t i = 0; i < elements; ++i) {
      auto value = values[id][rounds % 2][i];
      if (value != static_cast<float>((i + seed + id * 17) % 1024 + rounds))
        throw std::runtime_error("vector reference output mismatch");

      results[id].witness += static_cast<std::uint64_t>(value);
    }
#ifdef SCHED_FLOW_COMPARE_HIGHWAY
  constexpr auto name = "highway";
#else
  constexpr auto name = "sched-flow";
#endif
  std::cout << "{\"schema_version\":1,\"vector\":\"" << name
            << "\",\"vector_version\":\"" << SCHED_FLOW_REFERENCE_VERSION
            << "\",\"rounds\":" << rounds << ",\"seed\":" << seed
            << ",\"wall_ns\":" << elapsed.wall.count();
#ifdef SCHED_FLOW_COMPARE_HIGHWAY
  Dl_info info{};
  if (!dladdr(reinterpret_cast<const void *>(&hwy::SupportedTargets), &info) ||
      !info.dli_fname)
    throw std::runtime_error("cannot determine loaded Highway library");
  const std::string_view path{info.dli_fname};
  if (path.find_first_of("\\\"\n\r\t") != std::string_view::npos)
    throw std::runtime_error("unsupported Highway library path");
  std::cout << ",\"loaded_library\":\"" << path << '"';
#endif
  cf::write_placement(elapsed);

  std::cout << ",\"workers\":[";

  bool first = true;
  for (auto const &worker : results) {
    if (!first)
      std::cout << ',';

    first = false;

    std::cout << "{\"operations\":" << worker.elements_processed
              << ",\"witness\":" << worker.witness
              << ",\"lanes\":" << worker.lanes << '}';
  }

  std::cout << "]}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc != 5)
      throw std::invalid_argument(
          "usage: vector-reference ROUNDS SEED WORKERS CPU_LIST");

    run(cf::number(argv[1], 10000), cf::number(argv[2], 1000000000),
        cf::worker_cpus(argv[4], cf::number(argv[3], 8)));
  } catch (cpu_fixture::unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

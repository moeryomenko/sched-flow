#pragma once

#include <sched-flow/cpu.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace sched_flow::cpu::kernels {

struct capabilities {
  bool avx2;
  bool fma;
  bool avx512f;
};

// CPUID leaf 1 ECX, leaf 7 subleaf 0 EBX, and XCR0. An absent leaf is zero.
[[nodiscard]] auto decode(std::uint32_t basic, std::uint32_t extended,
                          std::uint64_t state) noexcept -> capabilities;
[[nodiscard]] bool supported(capabilities domain, vector_isa isa) noexcept;
[[nodiscard]] auto intersect(capabilities left, capabilities right) noexcept
    -> capabilities;

// Setup-only topology lookup. An empty result means unavailable.
[[nodiscard]] auto distinct_cpus(std::size_t count) -> std::vector<int>;
[[nodiscard]] auto pin_worker(int cpu) noexcept -> std::optional<capabilities>;
[[nodiscard]] auto inspect_pinned_worker(int cpu) noexcept
    -> std::optional<capabilities>;

} // namespace sched_flow::cpu::kernels

#include "platform.hpp"

#if SCHED_FLOW_NATIVE_VECTOR
#include <cpuid.h>
#include <sched.h>

#include <algorithm>
#include <fstream>
#include <string>
#endif

namespace sched_flow::cpu::kernels {
namespace {
constexpr std::uint32_t avx_state = (1U << 26U) | (1U << 27U) | (1U << 28U);
} // namespace

auto decode(std::uint32_t basic, std::uint32_t extended,
            std::uint64_t state) noexcept -> capabilities {
  constexpr std::uint64_t xmm_ymm = 0x06;

  constexpr std::uint64_t opmask_zmm = 0xe0;

  if ((basic & avx_state) != avx_state || (state & xmm_ymm) != xmm_ymm)
    return {};

  return {(extended & (1U << 5U)) != 0, (basic & (1U << 12U)) != 0,
          (extended & (1U << 16U)) != 0 && (state & opmask_zmm) == opmask_zmm};
}

bool supported(capabilities domain, vector_isa isa) noexcept {
  switch (isa) {
  case vector_isa::avx2:
    return domain.avx2;
  case vector_isa::avx2_fma:
    return domain.avx2 && domain.fma;
  case vector_isa::avx512f:
    // Clang's AVX-512F target also enables FMA at the code generation boundary.
    return domain.avx2 && domain.fma && domain.avx512f;
  }

  return false;
}

auto intersect(capabilities left, capabilities right) noexcept -> capabilities {
  return {left.avx2 && right.avx2, left.fma && right.fma,
          left.avx512f && right.avx512f};
}

auto distinct_cpus(std::size_t count) -> std::vector<int> {
#if SCHED_FLOW_NATIVE_VECTOR
  cpu_set_t allowed{};
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    return {};

  std::vector<std::string> siblings;

  std::vector<int> result;
  for (int cpu = 0; cpu < CPU_SETSIZE && result.size() < count; ++cpu) {
    if (!CPU_ISSET(cpu, &allowed))
      continue;
    std::ifstream topology("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                           "/topology/thread_siblings_list");

    std::string group;
    if (!std::getline(topology, group) || group.empty())
      return {};
    if (std::ranges::find(siblings, group) == siblings.end()) {
      siblings.push_back(std::move(group));

      result.push_back(cpu);
    }
  }
  if (result.size() == count)
    return result;
#else
  static_cast<void>(count);
#endif
  return {};
}

auto pin_worker(int cpu) noexcept -> std::optional<capabilities> {
#if SCHED_FLOW_NATIVE_VECTOR
  if (cpu < 0 || cpu >= CPU_SETSIZE)
    return std::nullopt;
  cpu_set_t requested{};
  CPU_SET(cpu, &requested);
  if (sched_setaffinity(0, sizeof(requested), &requested) == 0)
    return inspect_pinned_worker(cpu);
#else
  static_cast<void>(cpu);
#endif
  return std::nullopt;
}

auto inspect_pinned_worker(int cpu) noexcept -> std::optional<capabilities> {
#if SCHED_FLOW_NATIVE_VECTOR
  if (cpu < 0 || cpu >= CPU_SETSIZE)
    return std::nullopt;
  cpu_set_t effective{};
  if (sched_getaffinity(0, sizeof(effective), &effective) != 0 ||
      CPU_COUNT(&effective) != 1 || !CPU_ISSET(cpu, &effective))
    return std::nullopt;
  unsigned int eax{}, ebx{}, ecx{}, edx{};
  if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0)
    return capabilities{};

  auto const basic = ecx;
  if ((basic & avx_state) != avx_state)
    return capabilities{};
  __asm__ volatile("xgetbv" : "=a"(eax), "=d"(edx) : "c"(0));
  auto const state = (std::uint64_t{edx} << 32U) | eax;
  auto const extended =
      __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) != 0 ? ebx : 0U;

  return decode(basic, extended, state);
#else
  static_cast<void>(cpu);
  return std::nullopt;
#endif
}

} // namespace sched_flow::cpu::kernels

#pragma once

#include <sched-flow/cpu.hpp>

namespace sched_flow::cpu::kernels {

inline constexpr unsigned max_probe_rounds = 8;

inline constexpr bool valid_manifest(kernel_manifest manifest) noexcept {
  if (manifest.kind == kernel_kind::probe_u32)
    return manifest.isa == vector_isa::avx2 &&
           manifest.numerical == numerical_mode::split &&
           manifest.stores == store_mode::temporal &&
           manifest.probe_hops != 0 && manifest.probe_hops <= 64 &&
           manifest.probe_rounds_per_segment != 0 &&
           manifest.probe_rounds_per_segment <= manifest.probe_hops &&
           manifest.probe_rounds_per_segment <= max_probe_rounds;
  if (manifest.kind != kernel_kind::affine_f32 ||
      (manifest.stores != store_mode::temporal &&
       manifest.stores != store_mode::streaming) ||
      manifest.probe_hops != 0 || manifest.probe_rounds_per_segment != 0 ||
      manifest.prefetch_next)
    return false;

  switch (manifest.isa) {
  case vector_isa::avx2:
  case vector_isa::avx512f:
    return manifest.numerical == numerical_mode::split;
  case vector_isa::avx2_fma:
    return manifest.numerical == numerical_mode::fused;
  }

  return false;
}

} // namespace sched_flow::cpu::kernels

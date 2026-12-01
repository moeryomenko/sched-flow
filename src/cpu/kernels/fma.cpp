#include "affine.hpp"

namespace sched_flow::cpu::kernels {

void affine_fma(std::span<std::byte const> input, std::span<std::byte> output,
                dispatch_options params, store_mode stores) noexcept {
  affine(
      input, output, params, stores,
      [](float x) noexcept { return _mm256_set1_ps(x); },
      [](__m256 elements, __m256 scale, __m256 bias) noexcept {
        return _mm256_fmadd_ps(elements, scale, bias);
      },
      [](float *dst, __m256 x) noexcept { _mm256_stream_ps(dst, x); });
}

} // namespace sched_flow::cpu::kernels

#include "affine.hpp"

namespace sched_flow::cpu::kernels {

void affine_avx512(std::span<std::byte const> input,
                   std::span<std::byte> output, dispatch_options params,
                   store_mode stores) noexcept {
  affine(
      input, output, params, stores,
      [](float x) noexcept { return _mm512_set1_ps(x); },
      [](__m512 elements, __m512 scale, __m512 bias) noexcept {
        return _mm512_add_ps(_mm512_mul_ps(elements, scale), bias);
      },
      [](float *dst, __m512 x) noexcept { _mm512_stream_ps(dst, x); });
}

} // namespace sched_flow::cpu::kernels

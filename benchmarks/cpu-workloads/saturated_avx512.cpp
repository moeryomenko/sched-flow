#include "saturated_kernels.hpp"

#include <immintrin.h>

void saturated::fma512(vector_data const &input, vector_data &output,
                       unsigned steps) noexcept {
  __m512 accumulators[lanes / 16];
  for (unsigned lane = 0; lane != lanes / 16; ++lane)
    accumulators[lane] = _mm512_loadu_ps(input.data() + lane * 16);

  const auto scale = _mm512_set1_ps(0.999f);

  const auto bias = _mm512_set1_ps(0.002f);

  for (unsigned iteration = 0; iteration != steps; ++iteration)
    for (auto &value : accumulators)
      value = _mm512_fmadd_ps(value, scale, bias);

  for (unsigned lane = 0; lane != lanes / 16; ++lane)
    _mm512_storeu_ps(output.data() + lane * 16, accumulators[lane]);
}

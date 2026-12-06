#include "saturated_kernels.hpp"

#include <immintrin.h>

void saturated::fma256(vector_data const &input, vector_data &output,
                       unsigned steps) noexcept {
  __m256 accumulators[lanes / 8];
  for (unsigned lane = 0; lane != lanes / 8; ++lane)
    accumulators[lane] = _mm256_loadu_ps(input.data() + lane * 8);

  const auto scale = _mm256_set1_ps(0.999f);

  const auto bias = _mm256_set1_ps(0.002f);

  for (unsigned iteration = 0; iteration != steps; ++iteration)
    for (auto &value : accumulators)
      value = _mm256_fmadd_ps(value, scale, bias);

  for (unsigned lane = 0; lane != lanes / 8; ++lane)
    _mm256_storeu_ps(output.data() + lane * 8, accumulators[lane]);
}

auto saturated::stream256(std::uint32_t const *data, unsigned length) noexcept
    -> std::uint64_t {
  // The initialized stream contains only values in [0, 255]. Even at
  // the CLI's maximum length the sum within each vector lane fits uint32_t.
  auto accumulators = _mm256_setzero_si256();

  unsigned index{};
  for (; index + 8 <= length; index += 8)
    accumulators = _mm256_add_epi32(
        accumulators,
        _mm256_loadu_si256(reinterpret_cast<__m256i const *>(data + index)));

  alignas(32) std::uint32_t intermediate[8];

  _mm256_store_si256(reinterpret_cast<__m256i *>(intermediate), accumulators);

  std::uint64_t sum{};
  for (auto value : intermediate)
    sum += value;

  for (; index < length; ++index)
    sum += data[index];

  return sum;
}

#include "affine.hpp"

#include <limits>

namespace sched_flow::cpu::kernels {

void affine_avx2(std::span<std::byte const> input, std::span<std::byte> output,
                 dispatch_options params, store_mode stores) noexcept {
  affine(
      input, output, params, stores,
      [](float x) noexcept { return _mm256_set1_ps(x); },
      [](__m256 elements, __m256 scale, __m256 bias) noexcept {
        return _mm256_add_ps(_mm256_mul_ps(elements, scale), bias);
      },
      [](float *dst, __m256 x) noexcept { _mm256_stream_ps(dst, x); });
}

bool probe_avx2(std::span<std::byte const> input,
                detail::kernel_work::probe_state &state, std::uint8_t rounds,
                bool prefetch) noexcept {
  auto const count = input.size() / sizeof(std::uint32_t);

  constexpr auto terminal = std::numeric_limits<std::uint32_t>::max();

  auto const *table = reinterpret_cast<int const *>(input.data());
  for (std::uint8_t round = 0; round != rounds && state.remaining != 0;
       ++round, --state.remaining) {
    std::array<int, 8> indices{};

    std::array<int, 8> active{};

    for (std::size_t lane = 0; lane != state.chains; ++lane) {
      if (state.next[lane] < count) {
        indices[lane] = static_cast<int>(state.next[lane]);
        active[lane] = -1;
      }
    }

    __m256i offsets;

    __m256i mask;

    std::memcpy(&offsets, indices.data(), sizeof(offsets));

    std::memcpy(&mask, active.data(), sizeof(mask));
    auto const gathered = _mm256_mask_i32gather_epi32(
        _mm256_set1_epi32(-1), table, offsets, mask, sizeof(std::uint32_t));
    std::memcpy(state.next.data(), &gathered, sizeof(gathered));
    for (std::size_t lane = 0; lane != state.chains; ++lane) {
      auto &next = state.next[lane];
      if (next >= count) {
        next = terminal;
      } else if (prefetch && state.remaining > 1) {
        _mm_prefetch(reinterpret_cast<char const *>(
                         input.data() + next * sizeof(std::uint32_t)),
                     _MM_HINT_T0);
      }
    }
  }
  return state.remaining != 0;
}

} // namespace sched_flow::cpu::kernels

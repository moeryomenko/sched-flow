#pragma once

#include "kernels.hpp"

#include <immintrin.h>

#include <atomic>
#include <cstring>

namespace sched_flow::cpu::kernels {

// Only ISA-specific objects include this header.
template <class Splat, class Evaluate, class Stream>
void affine(std::span<std::byte const> input, std::span<std::byte> output,
            dispatch_options params, store_mode stores, Splat splat,
            Evaluate evaluate, Stream stream) noexcept {
  auto const previous = _mm_getcsr();
  // Round to nearest-even, mask all exceptions, preserve subnormal values.
  _mm_setcsr(0x1f80U);

  std::atomic_signal_fence(std::memory_order_seq_cst);
  auto const scale = splat(params.scale);
  auto const bias = splat(params.bias);

  using vector_type = decltype(splat(0.0F));

  constexpr auto width = sizeof(vector_type);
  std::size_t offset{};
  for (; input.size() - offset >= width; offset += width) {
    vector_type elements;

    std::memcpy(&elements, input.data() + offset, width);

    auto const result = evaluate(elements, scale, bias);
    if (stores == store_mode::streaming)
      stream(reinterpret_cast<float *>(output.data() + offset), result);
    else
      std::memcpy(output.data() + offset, &result, width);
  }
  if (offset != input.size()) {
    vector_type elements{};

    auto const tail = input.size() - offset;
    std::memcpy(&elements, input.data() + offset, tail);
    auto const result = evaluate(elements, scale, bias);
    std::memcpy(output.data() + offset, &result, tail);
  }

  if (stores == store_mode::streaming) {
    // Order this issuer's stores before its segment can settle or yield.
    std::atomic_signal_fence(std::memory_order_seq_cst);

    _mm_sfence();

    std::atomic_signal_fence(std::memory_order_seq_cst);
  }
  // Keep the FP instructions inside the controlled environment.
  std::atomic_signal_fence(std::memory_order_seq_cst);

  _mm_setcsr(previous);
}

} // namespace sched_flow::cpu::kernels

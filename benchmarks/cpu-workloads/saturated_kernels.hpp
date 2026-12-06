#pragma once

#include <array>
#include <cstdint>

namespace saturated {
inline constexpr unsigned lanes = 64;
using vector_data = std::array<float, lanes>;

void fma256(vector_data const &input, vector_data &output,
            unsigned steps) noexcept;
auto stream256(std::uint32_t const *data, unsigned length) noexcept
    -> std::uint64_t;
void fma512(vector_data const &input, vector_data &output,
            unsigned steps) noexcept;
} // namespace saturated

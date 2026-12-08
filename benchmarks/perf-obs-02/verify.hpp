#pragma once

#include <cstdint>
#include <span>

// Verify the current and previous buffers, including untouched buffers.
inline auto verify_affine_pair(std::span<float const> first,
                               std::span<float const> second,
                               std::uint32_t turns,
                               std::uint64_t &checksum) noexcept -> bool {
  if (first.empty() || first.size() != second.size())
    return false;

  std::uint64_t sum{};

  for (std::size_t i = 0; i != first.size(); ++i) {
    const auto initial = static_cast<std::uint32_t>(i % 1024);
    const auto expected_first = initial + turns - turns % 2;

    const auto expected_second =
        turns == 0 ? 0U : initial + turns - (1U - turns % 2);
    if (first[i] != static_cast<float>(expected_first) ||
        second[i] != static_cast<float>(expected_second))
      return false;

    if (turns != 0)
      sum += initial + turns;
  }

  checksum = sum;

  return true;
}

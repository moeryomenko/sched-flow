#pragma once

#include <cstdint>
#include <limits>
#include <optional>

namespace producer_clock {
struct bracket {
  std::int64_t lower, upper;
  bool operator==(bracket const &) const = default;
};

struct observation {
  std::int64_t mono_before, mono_after, steady;
};

inline auto add(std::int64_t a, std::int64_t b) -> std::optional<std::int64_t> {
  constexpr auto min = std::numeric_limits<std::int64_t>::min();

  constexpr auto max = std::numeric_limits<std::int64_t>::max();
  if ((b > 0 && a > max - b) || (b < 0 && a < min - b))
    return std::nullopt;

  return a + b;
}

inline auto subtract(std::int64_t a, std::int64_t b)
    -> std::optional<std::int64_t> {
  constexpr auto min = std::numeric_limits<std::int64_t>::min();

  constexpr auto max = std::numeric_limits<std::int64_t>::max();
  if ((b > 0 && a < min + b) || (b < 0 && a > max + b))
    return std::nullopt;

  return a - b;
}

inline auto deadline(observation sample, std::int64_t target)
    -> std::optional<bracket> {
  if (sample.mono_before < 0 || sample.mono_before > sample.mono_after)
    return std::nullopt;

  const auto delta = subtract(target, sample.steady);
  if (!delta)
    return std::nullopt;

  const auto lower = add(sample.mono_before, *delta);

  const auto upper = add(sample.mono_after, *delta);
  if (!lower || !upper)
    return std::nullopt;

  return bracket{*lower, *upper};
}
} // namespace producer_clock

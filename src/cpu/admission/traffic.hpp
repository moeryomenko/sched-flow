#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace sched_flow::cpu::admission {

using quantity = std::uint64_t;
using tick = std::chrono::duration<quantity, std::nano>;
using traffic = std::array<quantity, 4>;
inline constexpr quantity credit_per_unit = 1'000'000'000;

enum class service_class : std::uint8_t {
  critical,
  interactive,
  normal,
  bulk,
  background,
  rescue,
};
inline constexpr std::size_t class_count = 6;

class ledger;

} // namespace sched_flow::cpu::admission

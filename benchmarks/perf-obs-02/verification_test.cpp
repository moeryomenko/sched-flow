#include "verify.hpp"

#include <array>
#include <cstdint>

int main() {
  for (std::uint32_t turns : {0U, 1U, 2U, 3U}) {
    std::array<float, 33> a{}, b{};
    for (std::uint32_t i = 0; i < a.size(); ++i) {
      const auto initial = static_cast<float>(i % 1024);
      a[i] = initial + static_cast<float>(turns - turns % 2);
      b[i] = turns == 0 ? 0.0F
                        : initial + static_cast<float>(turns - (1 - turns % 2));
    }

    std::uint64_t checksum{};
    if (!verify_affine_pair(a, b, turns, checksum))
      return 1;

    a[7] += 1.0F;
    if (verify_affine_pair(a, b, turns, checksum))
      return 2;

    a[7] -= 1.0F;

    b[9] += 1.0F;
    if (verify_affine_pair(a, b, turns, checksum))
      return 3;
  }

  return 0;
}

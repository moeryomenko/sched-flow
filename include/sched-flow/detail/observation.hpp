#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace sched_flow::detail {
// One serialized writer. Readers leave no ownership behind and give up if
// publication overlaps their copy. All cells participate in the SC order.
template <std::size_t N> class observation {
public:
  using words = std::array<std::uint64_t, N>;

  void publish(words const &values) noexcept {
    const auto previous = sequence_.load();
    sequence_.store(previous + 1);
    for (std::size_t i = 0; i != N; ++i)
      cells_[i].store(values[i]);

    sequence_.store(previous + 2);
  }

  [[nodiscard]] auto read() const noexcept -> std::optional<words> {
    const auto before = sequence_.load();
    if (!before || (before & 1U))
      return {};

    words result;
    for (std::size_t i = 0; i != N; ++i)
      result[i] = cells_[i].load();
    if (before != sequence_.load())
      return {};

    return result;
  }

private:
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
  std::atomic<std::uint64_t> sequence_{};
  std::array<std::atomic<std::uint64_t>, N> cells_{};
};
} // namespace sched_flow::detail

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>

// Match the starting alignment across fresh-process comparison arms.
class affine_buffer_resource : public std::pmr::memory_resource {
  void *do_allocate(std::size_t bytes, std::size_t alignment) override {
    return std::pmr::new_delete_resource()->allocate(
        bytes, std::max(alignment, std::size_t{64}));
  }
  void do_deallocate(void *pointer, std::size_t bytes,
                     std::size_t alignment) override {
    std::pmr::new_delete_resource()->deallocate(
        pointer, bytes, std::max(alignment, std::size_t{64}));
  }
  bool
  do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
    return this == &other;
  }
};

inline auto affine_buffer_is_aligned(std::span<float const> buffer) noexcept
    -> bool {
  return reinterpret_cast<std::uintptr_t>(buffer.data()) % 64U == 0;
}

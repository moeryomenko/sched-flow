#include <sched-flow/io.hpp>

#include <utility>

namespace sched_flow::io {

auto slice_buffer(memory::buffer_lease const &buffer, std::uint64_t offset,
                  std::uint64_t bytes, memory::access_mode mode) noexcept
    -> std::expected<memory::buffer_lease, memory::memory_error> {
  if (!std::in_range<std::size_t>(offset) ||
      !std::in_range<std::size_t>(bytes)) {
    return std::unexpected(memory::memory_error::invalid_range);
  }
  return buffer.slice(static_cast<std::size_t>(offset),
                      static_cast<std::size_t>(bytes), mode);
}

auto owned_read_result::make(memory::buffer_lease buffer, std::uint64_t offset,
                             std::uint64_t bytes, end_condition end) noexcept
    -> std::expected<owned_read_result, memory::memory_error> {
  owned_read_result result{std::move(buffer), offset, bytes, end};
  if (auto view = result.view(); !view) {
    return std::unexpected(view.error());
  }
  return result;
}

auto owned_read_result::view() const & noexcept
    -> std::expected<const_buffer, memory::memory_error> {
  auto view =
      slice_buffer(buffer, offset, bytes, memory::access_mode::read_only);
  if (!view) {
    return std::unexpected(view.error());
  }
  return view->bytes();
}

} // namespace sched_flow::io

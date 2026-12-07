#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace sched_flow::memory::linux_vm {

enum class advice : std::uint8_t {
  populate_write,
  discard_lazy,
  discard_immediate,
  huge,
  no_huge
};
enum class advice_result : std::uint8_t { applied, unsupported, failed };

// Owns the complete reservation, including alignment padding. The exposed
// range is initially inaccessible; accessibility and residency are separate.
// Calls can enter the kernel and are not intended for scheduling hot paths.
class reservation {
public:
  reservation() noexcept = default;
  reservation(reservation const &) = delete;
  auto operator=(reservation const &) -> reservation & = delete;
  reservation(reservation &&other) noexcept;
  auto operator=(reservation &&other) noexcept -> reservation &;
  ~reservation();

  static auto reserve(std::size_t bytes, std::size_t alignment) noexcept
      -> std::expected<reservation, int>;
  auto range() const noexcept -> std::span<std::byte> { return {base_, size_}; }
  auto mapped_bytes() const noexcept -> std::size_t { return mapped_size_; }
  auto protect(bool accessible) noexcept -> std::expected<void, int>;
  auto protect(std::size_t offset, std::size_t bytes, bool accessible) noexcept
      -> std::expected<void, int>;
  using advise_call = int (*)(void *, std::size_t, int);
  auto advise(advice operation, advise_call call = nullptr) noexcept
      -> advice_result;
  auto advise(std::size_t offset, std::size_t bytes, advice operation,
              advise_call call = nullptr) noexcept -> advice_result;
  void release() noexcept;

private:
  std::byte *mapping_{};
  std::size_t mapped_size_{};
  std::byte *base_{};
  std::size_t size_{};
  std::size_t page_size_{};
  auto valid(std::size_t offset, std::size_t bytes) const noexcept -> bool;
};

} // namespace sched_flow::memory::linux_vm

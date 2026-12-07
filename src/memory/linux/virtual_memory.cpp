#include "virtual_memory.hpp"

#include <bit>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <limits>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>

namespace sched_flow::memory::linux_vm {
reservation::reservation(reservation &&other) noexcept {
  *this = std::move(other);
}
auto reservation::operator=(reservation &&other) noexcept -> reservation & {
  if (this != &other) {
    release();

    mapping_ = std::exchange(other.mapping_, nullptr);
    mapped_size_ = std::exchange(other.mapped_size_, 0);
    base_ = std::exchange(other.base_, nullptr);
    size_ = std::exchange(other.size_, 0);
    page_size_ = std::exchange(other.page_size_, 0);
  }

  return *this;
}
reservation::~reservation() { release(); }

auto reservation::reserve(std::size_t bytes, std::size_t alignment) noexcept
    -> std::expected<reservation, int> {
  auto const page = sysconf(_SC_PAGESIZE);
  if (page <= 0)
    return std::unexpected(EINVAL);
  auto const page_size = static_cast<std::size_t>(page);
  if (bytes == 0 || bytes % page_size != 0 || alignment < page_size ||
      alignment % page_size != 0 || !std::has_single_bit(alignment) ||
      bytes > std::numeric_limits<std::size_t>::max() - (alignment - page_size))
    return std::unexpected(EINVAL);
  auto const total = bytes + alignment - page_size;
  void *raw =
      mmap(nullptr, total, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (raw == MAP_FAILED)
    return std::unexpected(errno);
  reservation result;

  result.mapping_ = static_cast<std::byte *>(raw);
  result.mapped_size_ = total;

  auto const address = reinterpret_cast<std::uintptr_t>(raw);
  auto const offset = (alignment - address % alignment) % alignment;
  result.base_ = result.mapping_ + offset;
  result.size_ = bytes;
  result.page_size_ = page_size;

  return result;
}
auto reservation::valid(std::size_t offset, std::size_t bytes) const noexcept
    -> bool {
  return base_ && bytes != 0 && offset <= size_ && bytes <= size_ - offset &&
         offset % page_size_ == 0 && bytes % page_size_ == 0;
}
auto reservation::protect(bool accessible) noexcept
    -> std::expected<void, int> {
  return protect(0, size_, accessible);
}
auto reservation::protect(std::size_t offset, std::size_t bytes,
                          bool accessible) noexcept
    -> std::expected<void, int> {
  if (!valid(offset, bytes))
    return std::unexpected(EINVAL);
  if (mprotect(base_ + offset, bytes,
               accessible ? PROT_READ | PROT_WRITE : PROT_NONE) != 0)
    return std::unexpected(errno);
  return {};
}
auto reservation::advise(advice operation, advise_call call) noexcept
    -> advice_result {
  return advise(0, size_, operation, call);
}
auto reservation::advise(std::size_t offset, std::size_t bytes,
                         advice operation, advise_call call) noexcept
    -> advice_result {
  if (!valid(offset, bytes))
    return advice_result::failed;

  int value = 0;
  switch (operation) {
  case advice::populate_write:
#ifdef MADV_POPULATE_WRITE
    value = MADV_POPULATE_WRITE;
    break;
#else
    return advice_result::unsupported;
#endif
  case advice::discard_lazy:
#ifdef MADV_FREE
    value = MADV_FREE;
    break;
#else
    return advice_result::unsupported;
#endif
  case advice::discard_immediate:
    value = MADV_DONTNEED;
    break;
  case advice::huge:
#ifdef MADV_HUGEPAGE
    value = MADV_HUGEPAGE;
    break;
#else
    return advice_result::unsupported;
#endif
  case advice::no_huge:
#ifdef MADV_NOHUGEPAGE
    value = MADV_NOHUGEPAGE;
    break;
#else
    return advice_result::unsupported;
#endif
  }
  if ((call ? call(base_ + offset, bytes, value)
            : madvise(base_ + offset, bytes, value)) == 0)
    return advice_result::applied;
  return errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP
             ? advice_result::unsupported
             : advice_result::failed;
}
void reservation::release() noexcept {
  if (mapping_ && munmap(mapping_, mapped_size_) != 0)
    std::terminate();

  mapping_ = nullptr;
  mapped_size_ = 0;
  base_ = nullptr;
  size_ = 0;
  page_size_ = 0;
}
} // namespace sched_flow::memory::linux_vm

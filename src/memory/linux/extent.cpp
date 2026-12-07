#include "extent.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <unistd.h>
#include <utility>

namespace sched_flow::memory::linux_vm {
extent_manager::~extent_manager() { std::free(pages_); }
auto extent_manager::initialize(std::size_t bytes,
                                std::size_t alignment) noexcept -> bool {
  std::lock_guard lock(mutex_);

  if (pages_)
    return false;
  auto const raw_page = sysconf(_SC_PAGESIZE);
  if (raw_page <= 0)
    return false;

  auto const page_size = static_cast<std::size_t>(raw_page);
  if (!bytes || bytes % page_size ||
      bytes / page_size >
          std::numeric_limits<std::size_t>::max() / sizeof(page))
    return false;

  auto mapping = reservation::reserve(bytes, alignment);
  if (!mapping)
    return false;
  if (hooks_.metadata && hooks_.metadata(hooks_.context, mapping->range()))
    return false;

  auto *pages =
      static_cast<page *>(std::calloc(bytes / page_size, sizeof(page)));
  if (!pages)
    return false;

  mapping_ = std::move(*mapping);
  pages_ = pages;
  count_ = bytes / page_size;
  page_size_ = page_size;

  return true;
}
auto extent_manager::allocate(std::size_t bytes, std::size_t alignment) noexcept
    -> void * {
  std::lock_guard lock(mutex_);

  if (!pages_ || !bytes || !std::has_single_bit(alignment) ||
      bytes > std::numeric_limits<std::size_t>::max() - (page_size_ - 1))
    return nullptr;

  auto const needed = (bytes + page_size_ - 1) / page_size_;
  if (needed > count_)
    return nullptr;

  auto *base = mapping_.range().data();
  for (std::size_t i = 0; i <= count_ - needed; ++i) {
    if (reinterpret_cast<std::uintptr_t>(base + i * page_size_) % alignment)
      continue;

    std::size_t j = 0;
    while (j < needed && pages_[i + j].length == 0)
      ++j;
    if (j != needed) {
      i += j;
      continue;
    }
    if ((hooks_.protect && hooks_.protect(hooks_.context)) ||
        !mapping_.protect(i * page_size_, needed * page_size_, true))
      return nullptr;

    pages_[i] = {needed, bytes};
    for (j = 1; j < needed; ++j)
      pages_[i + j].length = 1;

    live_ += needed * page_size_;
    requested_ += bytes;

    return base + i * page_size_;
  }

  return nullptr;
}
void extent_manager::deallocate(void *pointer) noexcept {
  std::lock_guard lock(mutex_);

  if (!pointer || !pages_)
    return;

  auto const address = reinterpret_cast<std::uintptr_t>(pointer);

  auto const base = reinterpret_cast<std::uintptr_t>(mapping_.range().data());
  if (address < base || address - base >= count_ * page_size_ ||
      (address - base) % page_size_)
    std::abort();

  auto const i = (address - base) / page_size_;

  auto const n = pages_[i].length;
  if (!n || !pages_[i].requested)
    std::abort();

  live_ -= n * page_size_;

  requested_ -= pages_[i].requested;
  for (std::size_t j = 0; j < n; ++j)
    pages_[i + j] = {};
}
auto extent_manager::purge(reservation::advise_call call) noexcept -> bool {
  std::lock_guard lock(mutex_);

  if (!pages_)
    return false;

  bool success = true;

  for (std::size_t i = 0; i < count_;) {
    if (pages_[i].length) {
      ++i;
      continue;
    }

    auto const start = i;
    while (i < count_ && !pages_[i].length)
      ++i;
    if (mapping_.advise(start * page_size_, (i - start) * page_size_,
                        advice::discard_immediate,
                        call) != advice_result::applied)
      success = false;
  }

  return success;
}
auto extent_manager::purge_incremental(std::size_t budget,
                                       reservation::advise_call call) noexcept
    -> purge_progress {
  purge_progress result{};
  if (!budget)
    return result;

  std::unique_lock lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock() || !pages_) {
    result.deferred = true;
    return result;
  }

  auto const limit = std::min(budget, count_);
  while (result.inspected < limit) {
    if (pages_[purge_cursor_].length) {
      purge_cursor_ = (purge_cursor_ + 1) % count_;
      ++result.inspected;

      continue;
    }

    auto const start = purge_cursor_;
    while (purge_cursor_ < count_ && result.inspected < limit &&
           !pages_[purge_cursor_].length) {
      ++purge_cursor_;
      ++result.inspected;
    }

    auto const length = purge_cursor_ - start;
    if (mapping_.advise(start * page_size_, length * page_size_,
                        advice::discard_immediate,
                        call) == advice_result::applied)
      result.advised += length;
    else
      result.failed = true;

    if (purge_cursor_ == count_)
      purge_cursor_ = 0;
  }

  return result;
}
auto extent_manager::release() noexcept -> bool {
  std::lock_guard lock(mutex_);

  if (!pages_ || live_)
    return false;

  mapping_.release();
  std::free(pages_);
  pages_ = nullptr;
  count_ = page_size_ = purge_cursor_ = 0;

  return true;
}
auto extent_manager::statistics() noexcept -> extent_statistics {
  std::lock_guard lock(mutex_);

  if (!pages_)
    return {};

  auto const capacity = count_ * page_size_;

  return {mapping_.mapped_bytes(),
          requested_,
          live_,
          capacity - live_,
          count_ * sizeof(page),
          mapping_.mapped_bytes() - capacity,
          capacity - live_};
}
} // namespace sched_flow::memory::linux_vm

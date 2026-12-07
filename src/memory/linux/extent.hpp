#pragma once

#include "virtual_memory.hpp"

#include <cstddef>
#include <mutex>

namespace sched_flow::memory::linux_vm {

// retained is free reserved address capacity, not resident memory.
struct extent_statistics {
  std::size_t mapped{}, requested_live{}, usable_live{}, free{}, metadata{},
      padding{}, retained{};
};

struct purge_progress {
  std::size_t inspected{}, advised{};
  bool deferred{}, failed{};
};

// A synchronized, fixed-capacity arena. All methods may block and enter the
// kernel; callers must hold no scheduler queue or core-permit lock. The arena
// and its reservations must outlive all allocations and concurrent calls.
// allocate/deallocate linearize while holding mutex_. The pointer returned by
// allocate must be returned exactly once, and must not be used afterwards.
// Deallocation only changes preallocated metadata and cannot allocate.
class extent_manager {
public:
  // Optional fault gates for tests; returning true fails before the real call.
  // The context and callbacks must outlive the manager and be thread-safe.
  struct fault_hooks {
    void *context{};
    bool (*metadata)(void *, std::span<std::byte>) noexcept {};
    bool (*protect)(void *) noexcept {};
  };
  extent_manager() noexcept = default;
  explicit extent_manager(fault_hooks hooks) noexcept : hooks_(hooks) {}
  extent_manager(extent_manager const &) = delete;
  auto operator=(extent_manager const &) -> extent_manager & = delete;
  ~extent_manager();
  // bytes and alignment must be page multiples; alignment is a power of two.
  auto initialize(std::size_t bytes, std::size_t alignment) noexcept -> bool;
  auto allocate(std::size_t bytes, std::size_t alignment) noexcept -> void *;
  void deallocate(void *pointer) noexcept;
  // Purges all free pages. Failed advice leaves accounting and ownership
  // intact.
  auto purge(reservation::advise_call call = nullptr) noexcept -> bool;
  // Inspects at most budget pages once, starting at a round-robin cursor.
  // Free pages are advised in contiguous runs; advised counts only successful
  // advice. Failed runs are retried on a later pass. A busy or uninitialized
  // arena returns deferred without waiting. Zero budget performs no work.
  // This method allocates no memory; advice may enter the kernel. Callers must
  // hold no scheduler queue or core-permit lock.
  auto purge_incremental(std::size_t budget,
                         reservation::advise_call call = nullptr) noexcept
      -> purge_progress;
  // Releases the mapping only when no allocations remain.
  auto release() noexcept -> bool;
  auto statistics() noexcept -> extent_statistics;
  // Only call after successful initialize and before release, with no races.
  auto range() const noexcept -> std::span<std::byte> {
    return mapping_.range();
  }
  auto page_size() const noexcept -> std::size_t { return page_size_; }

private:
  struct page {
    std::size_t length;
    std::size_t requested;
  };
  fault_hooks hooks_{};
  std::mutex mutex_;
  reservation mapping_;
  page *pages_{};
  std::size_t count_{}, page_size_{}, live_{}, requested_{}, purge_cursor_{};
};
} // namespace sched_flow::memory::linux_vm

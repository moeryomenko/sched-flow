#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <utility>

namespace sched_flow::memory {
class scheduler_resource;
}

namespace sched_flow::memory::detail {

inline constexpr std::size_t slab_class_count = 28;

struct slab_class {
  std::size_t index;
  std::size_t size;
  std::size_t slab_size;
};

// Zero and requests outside the small-slab domain use another allocation path.
// Alignment must be a nonzero power of two. This function never allocates.
inline std::optional<slab_class>
slab_class_for(std::size_t bytes, std::size_t alignment) noexcept {
  if (bytes == 0 || bytes > 4096 || !std::has_single_bit(alignment) ||
      alignment > 4096) {
    return std::nullopt;
  }

  const auto aligned = (bytes + alignment - 1) & ~(alignment - 1);
  const auto band = std::bit_width((aligned - 1) / 128);
  const auto quantum = std::size_t{16} << band;
  const auto size = (aligned + quantum - 1) & ~(quantum - 1);

  // The first band has eight classes. Later bands double the quantum
  // and use its fifth through eighth multiples.
  const auto index = 4 * band + size / quantum - 1;

  return slab_class{index, size, std::size_t{16384} << (band / 2)};
}

// A fixed address window indexed by 16 KiB segments. The caller supplies one
// entry per segment, trading fixed window metadata for constant-time lookup.
// Classes are indexed consecutively 0..27: 8 at 16 B granularity, then
// 4 each at 32, 64, 128, 256, and 512 B granularity.
// The owner-local allocation path need not consult this directory.
// The caller owns the
// storage and metadata, and must keep both alive until the directory and all
// lookup guards are destroyed. Addresses are treated as integer identities;
// the directory never dereferences them. Construction requires an aligned
// base, zero-initialized entries, and a window representable in uintptr_t.
// Operations allocate no memory, may block on the shared mutex, and are not
// recursive. One guard protects metadata until its destruction. Callers must
// release guards before erase and keep the directory alive for every guard.
// Erase waits for all guards, then removes all segments atomically. The caller
// may reclaim metadata or reuse the address only after erase returns, and must
// independently ensure no outstanding allocations or remote references exist.
// A producer may hold a lookup guard through slab publication; lock order is
// directory shared lock then slab lock. Reclamation must call erase without
// holding a slab lock, so it cannot block a protected producer. No references
// or live allocations may remain before backing storage is reclaimed.
// A stale raw address cannot distinguish generations after reuse: callers must
// never look up an address after its allocation has been freed.
class slab_directory {
public:
  static constexpr std::size_t segment_size = 16384;
  struct entry {
    void *metadata = nullptr;
    std::size_t first = 0;
    std::size_t count = 0;
  };

  class reference {
  public:
    reference(std::shared_lock<std::shared_mutex> lock, void *metadata) noexcept
        : lock_(std::move(lock)), metadata_(metadata) {}
    reference(reference &&other) noexcept
        : lock_(std::move(other.lock_)),
          metadata_(std::exchange(other.metadata_, nullptr)) {}
    reference &operator=(reference &&other) noexcept {
      if (this != &other) {
        lock_ = std::move(other.lock_);
        metadata_ = std::exchange(other.metadata_, nullptr);
      }

      return *this;
    }
    reference(reference const &) = delete;
    reference &operator=(reference const &) = delete;
    void *get() const noexcept { return metadata_; }

  private:
    std::shared_lock<std::shared_mutex> lock_;
    void *metadata_;
  };

  slab_directory(void *base, std::span<entry> entries) noexcept
      : base_(reinterpret_cast<std::uintptr_t>(base)), entries_(entries) {}

  bool insert(void *base, std::size_t size, void *metadata) noexcept {
    std::size_t first = 0, count = 0;
    if (!metadata || !range(base, size, first, count))
      return false;

    std::unique_lock lock(mutex_);

    for (auto const &slot : entries_) {
      if (slot.metadata == metadata)
        return false;
    }
    for (std::size_t i = first; i < first + count; ++i)
      if (entries_[i].metadata)
        return false;
    for (std::size_t i = first; i < first + count; ++i)
      entries_[i] = {metadata, first, count};

    return true;
  }

  enum class erase_result { erased, invalid, busy };

  bool erase(void *base, std::size_t size, void *metadata) noexcept {
    std::size_t first = 0, count = 0;
    if (!metadata || !range(base, size, first, count))
      return false;

    std::unique_lock lock(mutex_);

    return erase_locked(first, count, metadata);
  }

  // Maintenance may defer removal when a lookup guard is active. A busy
  // result makes no change and does not permit reclamation or address reuse.
  // The mutex may report busy spuriously even without a competing guard.
  erase_result try_erase(void *base, std::size_t size,
                         void *metadata) noexcept {
    std::size_t first = 0, count = 0;
    if (!metadata || !range(base, size, first, count))
      return erase_result::invalid;

    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock())
      return erase_result::busy;

    return erase_locked(first, count, metadata) ? erase_result::erased
                                                : erase_result::invalid;
  }

  reference lookup(void const *address) noexcept {
    std::shared_lock lock(mutex_);

    auto *metadata = lookup_locked(address);

    return reference(std::move(lock), metadata);
  }

private:
  friend class ::sched_flow::memory::scheduler_resource;

  // Hold a directory lock or serialize all access with the owning resource's
  // mutex. An immutable entry for a live allocation in a fixed resource is
  // also stable for this lookup.
  void *lookup_locked(void const *address) const noexcept {
    auto const value = reinterpret_cast<std::uintptr_t>(address);
    if (value < base_)
      return nullptr;

    auto const index = (value - base_) / segment_size;

    return index < entries_.size() ? entries_[index].metadata : nullptr;
  }

  bool erase_locked(std::size_t first, std::size_t count,
                    void *metadata) noexcept {
    for (std::size_t i = first; i < first + count; ++i)
      if (entries_[i].metadata != metadata || entries_[i].first != first ||
          entries_[i].count != count)
        return false;
    for (std::size_t i = first; i < first + count; ++i)
      entries_[i] = {};

    return true;
  }

  bool range(void *base, std::size_t size, std::size_t &first,
             std::size_t &count) const noexcept {
    auto const value = reinterpret_cast<std::uintptr_t>(base);
    if (base_ % segment_size || value < base_ || value % segment_size ||
        size == 0 || size % segment_size)
      return false;

    first = (value - base_) / segment_size;
    count = size / segment_size;

    return first < entries_.size() && count <= entries_.size() - first;
  }
  std::uintptr_t base_;
  std::span<entry> entries_;
  std::shared_mutex mutex_;
};
} // namespace sched_flow::memory::detail

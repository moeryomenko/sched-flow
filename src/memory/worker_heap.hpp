#pragma once

#include "linux/virtual_memory.hpp"
#include "slab_directory.hpp"
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <limits>
#include <mutex>
#include <span>

namespace sched_flow::memory::detail {

// Caller-owned, stable until its directory entry is erased. Remote publication
// takes a directory guard before the slab mutex; erase must not hold that
// mutex. Only the worker may mutate fields other than the protected pending
// list.
struct worker_slab {
  struct free_node {
    free_node *next;
  };
  void *owner{};
  std::byte *base{};
  std::size_t size{};
  std::size_t class_index{};
  std::size_t capacity{};
  std::size_t outstanding{};
  free_node *free{};
  worker_slab *next{};
  std::mutex remote_mutex;
  free_node *remote_pending{};
  free_node *remote_tail{};
};

// Stable caller-owned control. The reservation, directory and slab records
// outlive the control and all producers. Its exclusive owner handle must
// retire before destruction; every allocation must be freed and collected.
// This control exclusively owns the reservation window and its entries.
// Refill can block; nonempty allocation touches only owner-local state.
class worker_heap_control {
public:
  worker_heap_control(linux_vm::reservation &reservation,
              slab_directory &directory, std::span<worker_slab> slabs,
              std::size_t grant = std::numeric_limits<std::size_t>::max()) noexcept
      : reservation_(reservation), directory_(directory),
        slabs_(slabs), grant_(grant) {}
  worker_heap_control(worker_heap_control const &) = delete;
  worker_heap_control &operator=(worker_heap_control const &) = delete;
  ~worker_heap_control() {
    if (owner_)
      std::abort();
    for (auto &slab : slabs_) {
      if (slab.base) {
        if (slab.outstanding != 0)
          std::abort();
        bool const erased = directory_.erase(slab.base, slab.size, &slab);
        if (!erased)
          std::abort();
        slab.base = nullptr;
      }
    }
  }

  // Retired-only. Once reclamation starts, adoption is disabled. Directory
  // guards defer removal; live and pending blocks are counted outstanding.
  bool try_reclaim() noexcept {
    std::lock_guard lock(ownership_mutex_);
    if (owner_)
      return false;
    for (auto const &slab : slabs_)
      if (slab.base && slab.outstanding)
        return false;
    reclaiming_ = true;
    for (auto &slab : slabs_) {
      if (!slab.base)
        continue;
      auto const result = directory_.try_erase(slab.base, slab.size, &slab);
      if (result == slab_directory::erase_result::busy)
        return false;
      if (result != slab_directory::erase_result::erased)
        std::abort();
      slab.base = nullptr;
    }
    return true;
  }

private:
  void *allocate(std::size_t bytes, std::size_t alignment) noexcept {
    auto const cls = slab_class_for(bytes, alignment);
    if (!owner_ || !cls || poisoned_)
      return nullptr;
    auto *slab = available_[cls->index];
    if (!slab)
      slab = refill(*cls);
    if (!slab)
      return nullptr;
    auto *node = slab->free;
    slab->free = node->next;
    ++slab->outstanding;
    if (!slab->free)
      available_[cls->index] = slab->next;
    return node;
  }

  // p is a live allocation, destroyed and freed exactly once. The directory
  // and its entry must remain alive through this call.
  static void deallocate_remote(slab_directory &directory, void *p) noexcept {
    if (!p)
      return;
    auto guard = directory.lookup(p);
    auto *slab = static_cast<worker_slab *>(guard.get());
    assert(slab);
    std::lock_guard lock(slab->remote_mutex);
    auto *node = std::construct_at(static_cast<worker_slab::free_node *>(p),
                                   worker_slab::free_node{nullptr});
    if (slab->remote_tail)
      slab->remote_tail->next = node;
    else
      slab->remote_pending = node;
    slab->remote_tail = node;
  }

  // Owner-only; examines at most max_slabs and collects at most max_blocks.
  // Repeated calls visit all records, including after an idle interval.
  std::size_t collect_remote(std::size_t max_blocks,
                             std::size_t max_slabs) noexcept {
    std::size_t collected = 0;
    for (std::size_t visited = 0;
         visited < max_slabs && visited < slabs_.size() &&
         collected < max_blocks;
         ++visited) {
      auto &slab = slabs_[collect_cursor_];
      collect_cursor_ = (collect_cursor_ + 1) % slabs_.size();
      if (!slab.base)
        continue;
      std::lock_guard lock(slab.remote_mutex);
      while (slab.remote_pending && collected < max_blocks) {
        auto *node = slab.remote_pending;
        slab.remote_pending = node->next;
        if (!slab.remote_pending)
          slab.remote_tail = nullptr;
        bool const was_full = slab.free == nullptr;
        node->next = slab.free;
        slab.free = node;
        assert(slab.outstanding);
        --slab.outstanding;
        ++collected;
        if (was_full) {
          slab.next = available_[slab.class_index];
          available_[slab.class_index] = &slab;
        }
      }
    }
    return collected;
  }

  // p must be a live allocation from this heap, freed exactly once by owner.
  void deallocate(void *p) noexcept {
    if (!p)
      return;
    auto guard = directory_.lookup(p);
    auto *slab = static_cast<worker_slab *>(guard.get());
    assert(slab && slab->owner == owner_ && slab->outstanding);
    bool const was_full = slab->free == nullptr;
    auto *node = std::construct_at(static_cast<worker_slab::free_node *>(p),
                                   worker_slab::free_node{slab->free});
    slab->free = node;
    --slab->outstanding;
    if (was_full) {
      slab->next = available_[slab->class_index];
      available_[slab->class_index] = slab;
    }
  }

private:
  worker_slab *refill(slab_class cls) noexcept {
    if (cls.slab_size > grant_ - charged_)
      return nullptr;
    worker_slab *slab = nullptr;
    for (auto &candidate : slabs_)
      if (!candidate.base) {
        slab = &candidate;
        break;
      }
    if (!slab)
      return nullptr;
    auto window = reservation_.range();
    auto const base = reinterpret_cast<std::uintptr_t>(window.data());
    if (offset_ > window.size())
      return nullptr;
    auto const address = base + offset_;
    auto const padding =
        (cls.slab_size - address % cls.slab_size) % cls.slab_size;
    if (padding > window.size() - offset_ ||
        cls.slab_size > window.size() - offset_ - padding)
      return nullptr;
    auto const start = offset_ + padding;
    auto *data = window.data() + start;
    if (!reservation_.protect(start, cls.slab_size, true))
      return nullptr;
    charged_ += cls.slab_size;
    slab->owner = owner_;
    slab->base = data;
    slab->size = cls.slab_size;
    slab->class_index = cls.index;
    slab->capacity = cls.slab_size / cls.size;
    slab->outstanding = 0;
    slab->free = nullptr;
    slab->next = nullptr;
    slab->remote_pending = nullptr;
    slab->remote_tail = nullptr;
    if (!directory_.insert(data, cls.slab_size, slab)) {
      slab->base = nullptr;
      // If permission restoration fails, the unused range remains reserved
      // and potentially accessible. Do not reuse it or refill again.
      if (!reservation_.protect(start, cls.slab_size, false))
        poisoned_ = true;
      else
        charged_ -= cls.slab_size;
      return nullptr;
    }
    for (std::size_t i = 0; i < slab->capacity; ++i)
      slab->free = std::construct_at(
          reinterpret_cast<worker_slab::free_node *>(data + i * cls.size),
          worker_slab::free_node{slab->free});
    offset_ = start + cls.slab_size;
    slab->next = available_[cls.index];
    available_[cls.index] = slab;
    return slab;
  }
  friend class worker_heap;
  std::mutex ownership_mutex_;
  bool reclaiming_{};
  void *owner_{};
  linux_vm::reservation &reservation_;
  slab_directory &directory_;
  std::span<worker_slab> slabs_;
  const std::size_t grant_;
  std::size_t charged_{};
  std::array<worker_slab *, slab_class_count> available_{};
  std::size_t offset_{};
  std::size_t collect_cursor_{};
  bool poisoned_{};
};
// The control and its reservation, directory and slab records must outlive all
// handles, allocations and directory guards. A handle is worker-exclusive;
// retirement requires its owner operations to have quiesced.
class worker_heap {
public:
  worker_heap(worker_heap_control &control, void *owner) noexcept {
    if (!owner)
      return;
    std::lock_guard lock(control.ownership_mutex_);
    if (control.owner_ || control.reclaiming_)
      return;
    control.owner_ = owner;
    for (auto &slab : control.slabs_)
      if (slab.base)
        slab.owner = owner;
    control_ = &control;
  }
  worker_heap(worker_heap const &) = delete;
  worker_heap &operator=(worker_heap const &) = delete;
  ~worker_heap() { retire(); }
  explicit operator bool() const noexcept { return control_ != nullptr; }
  void retire() noexcept {
    if (!control_)
      return;
    std::lock_guard lock(control_->ownership_mutex_);
    control_->owner_ = nullptr;
    control_ = nullptr;
  }
  void *allocate(std::size_t bytes, std::size_t alignment) noexcept {
    return control_ ? control_->allocate(bytes, alignment) : nullptr;
  }
  void deallocate(void *p) noexcept {
    assert(control_);
    control_->deallocate(p);
  }
  std::size_t collect_remote(std::size_t blocks, std::size_t slabs) noexcept {
    return control_ ? control_->collect_remote(blocks, slabs) : 0;
  }
  static void deallocate_remote(slab_directory &directory, void *p) noexcept {
    worker_heap_control::deallocate_remote(directory, p);
  }
private:
  worker_heap_control *control_{};
};
} // namespace sched_flow::memory::detail

#pragma once

#include "linux/virtual_memory.hpp"
#include "slab_directory.hpp"
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>

namespace sched_flow::memory::detail {

// Caller-owned, stable until its directory entry is erased. Future remote
// publication must take a directory guard before a slab lock; erase must not
// hold that lock. Only the worker may mutate the fields below in this stage.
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
};

// Exclusive worker identity is supplied by the caller and is independent of
// the executing CPU. Calls require exclusive access by that worker; no remote
// frees are supported. The reservation, directory and slab records outlive the
// heap. This heap exclusively owns the reservation window, initially empty
// slab records, and corresponding directory entries for its lifetime; no other
// user may reserve subranges or alter permissions. Each allocation must be
// locally freed before destruction. Allocation
// returns null on invalid input or exhaustion; no operation throws. Refills
// can block in the directory and kernel. A nonempty slab allocation only
// follows owner-local pointers and changes owner-local counters.
class worker_heap {
public:
  worker_heap(void *owner, linux_vm::reservation &reservation,
              slab_directory &directory, std::span<worker_slab> slabs) noexcept
      : owner_(owner), reservation_(reservation), directory_(directory),
        slabs_(slabs) {}
  worker_heap(worker_heap const &) = delete;
  worker_heap &operator=(worker_heap const &) = delete;
  ~worker_heap() {
    for (auto &slab : slabs_) {
      if (slab.base) {
        if (slab.outstanding != 0)
          std::abort();
        bool const erased = directory_.erase(slab.base, slab.size, &slab);
        if (!erased)
          std::abort();
        slab = {};
      }
    }
  }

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
    *slab = {
        owner_, data,    cls.slab_size, cls.index, cls.slab_size / cls.size,
        0,      nullptr, nullptr};
    if (!directory_.insert(data, cls.slab_size, slab)) {
      *slab = {};
      // If permission restoration fails, the unused range remains reserved
      // and potentially accessible. Do not reuse it or refill again.
      if (!reservation_.protect(start, cls.slab_size, false))
        poisoned_ = true;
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
  void *owner_;
  linux_vm::reservation &reservation_;
  slab_directory &directory_;
  std::span<worker_slab> slabs_;
  std::array<worker_slab *, slab_class_count> available_{};
  std::size_t offset_{};
  bool poisoned_{};
};
} // namespace sched_flow::memory::detail

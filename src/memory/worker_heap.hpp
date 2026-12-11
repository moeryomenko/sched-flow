#pragma once

#include "adaptive_resource.hpp"
#include "linux/virtual_memory.hpp"
#include "slab_directory.hpp"
#include <array>
#include <bit>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
namespace sched_flow::memory::detail {

struct remote_backlog {
  using clock = std::chrono::steady_clock;
  std::atomic<std::size_t> bytes{};
  std::atomic<std::size_t> withheld{};
  std::atomic<clock::rep> started{};

  void publish(std::size_t count) noexcept {
    if (bytes.fetch_add(count, std::memory_order_relaxed) == 0)
      started.store(clock::now().time_since_epoch().count(),
                    std::memory_order_release);
  }

  void collect(std::size_t count) noexcept {
    bytes.fetch_sub(count, std::memory_order_relaxed);
  }

  adaptive_remote_snapshot snapshot() const noexcept {
    auto const pending = bytes.load(std::memory_order_relaxed);
    auto const start = started.load(std::memory_order_acquire);
    auto const retained =
        std::min(pending, withheld.load(std::memory_order_relaxed));
    if (!pending || !start)
      return {pending - retained, retained, {}};
    auto const elapsed =
        clock::now().time_since_epoch() - clock::duration{start};
    return {pending - retained, retained, std::max(elapsed, clock::duration{})};
  }
};

struct counter_publication {
  std::atomic<std::uint64_t> sequence{};
  std::atomic<std::uint64_t> attempts{}, misses{}, frees{}, overflows{};

  void publish(adaptive_counters count) noexcept {
    sequence.fetch_add(1);
    attempts.store(count.attempts);
    misses.store(count.misses);
    frees.store(count.frees);
    overflows.store(count.overflows);
    sequence.fetch_add(1);
  }

  std::optional<adaptive_counters> read() const noexcept {
    auto const first = sequence.load();
    if (first % 2)
      return {};
    adaptive_counters const count{attempts.load(), misses.load(), frees.load(),
                                  overflows.load()};
    return first == sequence.load() ? std::optional{count} : std::nullopt;
  }
};

class worker_heap_control;

// Caller-owned, stable until its directory entry is erased. Remote publication
// takes a directory guard before the slab mutex; erase must not hold that
// mutex. Only the worker may mutate fields other than the protected pending
// list.
struct worker_slab {
  struct free_node {
    free_node *next;
    std::size_t requested{};
  };
  void *owner{};
  std::byte *base{};
  std::size_t size{};
  std::size_t class_index{};
  std::size_t block_size{};
  std::size_t capacity{};
  std::size_t outstanding{};
  remote_backlog *backlog{};
  free_node *free{};
  free_node *backing_free{};
  free_node *withheld{};
  std::size_t withheld_blocks{};
  worker_slab *next{};
  std::mutex remote_mutex;
  free_node *remote_pending{};
  free_node *remote_tail{};
  worker_heap_control *pending_owner{};
};

// Stable caller-owned control. The reservation, directory and slab records
// outlive the control and all producers. Its exclusive owner handle must
// retire before destruction; every allocation must be freed and collected.
// This control exclusively owns the reservation window and its entries.
// Refill can block; nonempty allocation touches only owner-local state.
class worker_heap_control {
public:
  worker_heap_control(
      linux_vm::reservation &reservation, slab_directory &directory,
      std::span<worker_slab> slabs,
      std::size_t grant = std::numeric_limits<std::size_t>::max()) noexcept
      : reservation_(reservation), directory_(directory), slabs_(slabs),
        grant_(grant) {}
  void enable_adaptive(
      std::shared_ptr<adaptive_credit_domain> domain, credit_owner_id owner,
      adaptive_statistics statistics = adaptive_statistics::disabled) noexcept {
    assert(!credit_ && offset_ == 0);
    credit_.emplace(std::move(domain), owner);
    statistics_ = statistics;
  }
  bool adaptive() const noexcept { return credit_.has_value(); }
  void service() const noexcept {
    if (credit_)
      credit_->service();
  }
  void observe_core(std::optional<std::uint64_t> core) const noexcept {
    if (credit_)
      credit_->observe_core(core);
  }
  auto counter_sample() const noexcept { return publication_.read(); }
  adaptive_counters owner_counters() const noexcept { return counters_; }
  adaptive_cache_metrics metrics_sample() const noexcept {
    std::lock_guard lock(metrics_mutex_);
    return published_metrics_;
  }
  adaptive_cache_metrics owner_metrics() const noexcept {
    auto result = metrics_;
    if (statistics_ != adaptive_statistics::disabled) {
      result.mapped = reservation_.mapped_bytes();
      result.metadata = slabs_.size_bytes() + reservation_.range().size() /
                                                  slab_directory::segment_size *
                                                  sizeof(slab_directory::entry);
      result.padding = result.mapped - reservation_.range().size();
      result.retained = reservation_.range().size() - charged_;
      result.free = charged_ - std::min(charged_, result.usable_live);
    }
    return result;
  }
  void publish_metrics(bool retired = false) noexcept {
    if (statistics_ == adaptive_statistics::disabled)
      return;
    if (statistics_ == adaptive_statistics::sampled && !retired &&
        ++metric_turn_ % 8 != 0)
      return;
    auto snapshot = owner_metrics();
    if (retired)
      for (auto const &slab : slabs_)
        snapshot.abandoned_slabs += slab.base && slab.outstanding;
    std::lock_guard lock(metrics_mutex_);
    published_metrics_ = snapshot;
  }
  auto maintenance_start() const noexcept {
    using clock = std::chrono::steady_clock;
    return statistics_ == adaptive_statistics::detailed
               ? std::optional{clock::now()}
               : std::nullopt;
  }
  void
  maintenance_end(std::optional<std::chrono::steady_clock::time_point> start,
                  bool retired = false) noexcept {
    if (start)
      metrics_.maintenance +=
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - *start);
    publish_metrics(retired);
  }
  adaptive_remote_snapshot pending() const noexcept {
    return backlog_.snapshot();
  }
  bool can_enable_adaptive() const noexcept {
    return !credit_ && offset_ == 0 &&
           grant_ == std::numeric_limits<std::size_t>::max();
  }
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
    auto const request = credit_ ? std::max(bytes, std::size_t{1}) : bytes;
    auto const cls = slab_class_for(request, alignment);
    if (!owner_ || !cls || poisoned_.load(std::memory_order_relaxed)) {
      if (statistics_ != adaptive_statistics::disabled)
        ++metrics_.failures;
      return nullptr;
    }
    auto *slab = available_[cls->index];
    if (credit_) {
      ++counters_.attempts;
      if (!slab) {
        ++counters_.misses;
        auto *p = allocate_from_backing(*cls);
        if (p)
          account_allocation(bytes, cls->size, false);
        else if (statistics_ != adaptive_statistics::disabled)
          ++metrics_.failures;
        return p;
      }
    }
    if (!slab)
      slab = refill(*cls);
    if (!slab)
      return nullptr;
    if (credit_) {
      credit_->consume(cls->size);
      account_allocation(bytes, cls->size, true);
    }
    return take_cached(*slab);
  }

  // Used by the fixed shared resource under its size-class gate.
  void *allocate_cached(slab_class cls) noexcept {
    auto *slab = available_[cls.index];
    return slab ? take_cached(*slab) : nullptr;
  }

  void *take_cached(worker_slab &slab) noexcept {
    auto *node = slab.free;
    slab.free = node->next;
    ++slab.outstanding;
    if (!slab.free)
      available_[slab.class_index] = slab.next;
    return node;
  }

  // p is a live allocation, destroyed and freed exactly once. The directory
  // and its entry must remain alive through this call.
  static void deallocate_remote(slab_directory &directory, void *p,
                                std::size_t requested) noexcept {
    if (!p)
      return;
    auto guard = directory.lookup(p);
    auto *slab = static_cast<worker_slab *>(guard.get());
    assert(slab);
    std::lock_guard lock(slab->remote_mutex);
    auto *node = std::construct_at(static_cast<worker_slab::free_node *>(p),
                                   worker_slab::free_node{nullptr, requested});
    if (slab->remote_tail) {
      slab->remote_tail->next = node;
    } else {
      slab->remote_pending = node;
      if (auto *owner = slab->pending_owner)
        owner->set_pending(*slab);
    }
    slab->remote_tail = node;
    if (slab->backlog)
      slab->backlog->publish(slab->block_size);
  }

  void set_pending(worker_slab &slab) noexcept {
    const auto index = static_cast<std::size_t>(&slab - slabs_.data());
    pending_[index / pending_word_bits].fetch_or(
        std::uint64_t{1} << (index % pending_word_bits),
        std::memory_order_release);
  }

  void clear_pending(worker_slab &slab) noexcept {
    slab.remote_tail = nullptr;
    if (slab.pending_owner) {
      const auto index = static_cast<std::size_t>(&slab - slabs_.data());
      pending_[index / pending_word_bits].fetch_and(
          ~(std::uint64_t{1} << (index % pending_word_bits)),
          std::memory_order_relaxed);
    }
  }

  auto next_remote(std::size_t first, std::size_t end) const noexcept
      -> std::size_t {
    if (slabs_.size() > pending_.size() * pending_word_bits)
      return first;

    while (first < end) {
      const auto word = first / pending_word_bits;
      const auto mask = ~std::uint64_t{0} << (first % pending_word_bits);
      const auto pending = pending_[word].load(std::memory_order_acquire);
      const auto eligible = pending & mask;
      if (eligible != 0) {
        const auto base = word * pending_word_bits;
        return std::min(end, base + std::countr_zero(eligible));
      }

      first = (word + 1) * pending_word_bits;
    }

    return end;
  }

  // Owner-only; examines at most max_slabs and collects at most max_blocks.
  // The cursor gives pending slabs round-robin service across calls.
  std::size_t collect_remote(std::size_t max_blocks, std::size_t max_slabs,
                             bool allow_admission) noexcept {
    std::size_t collected = 0;
    const auto start = collect_cursor_;
    auto first = start;
    auto end = slabs_.size();
    for (std::size_t visited = 0;
         visited < max_slabs && visited < slabs_.size() &&
         collected < max_blocks;
         ++visited) {
      auto index = next_remote(first, end);
      if (index == end) {
        if (start == 0 || end == start)
          break;
        end = start;
        index = next_remote(0, end);
        if (index == end)
          break;
      }

      auto &slab = slabs_[index];
      first = index + 1;
      collect_cursor_ = first == slabs_.size() ? 0 : first;
      if (!slab.base)
        continue;
      std::unique_lock lock(slab.remote_mutex);
      if (!credit_) {
        while (slab.remote_pending && collected < max_blocks) {
          auto *node = slab.remote_pending;
          slab.remote_pending = node->next;
          assert(slab.outstanding);
          --slab.outstanding;
          ++collected;
          add_cached(slab, node);
        }
        if (!slab.remote_pending)
          clear_pending(slab);
        continue;
      }

      auto *head = slab.remote_pending;
      if (!head)
        continue;
      auto *last = head;
      std::size_t count = 1;
      while (count < max_blocks - collected && last->next) {
        last = last->next;
        ++count;
      }
      slab.remote_pending = std::exchange(last->next, nullptr);
      if (!slab.remote_pending)
        clear_pending(slab);
      lock.unlock();

      // Detachment preserves outstanding ownership and backlog accounting
      // until the exclusive owner moves the batch into its local lists.
      const auto bytes = slab.block_size;
      std::size_t cached = 0;
      if (allow_admission) {
        cached = credit_->recycle(bytes, count);
        if (cached < count)
          cached += credit_->admit(bytes, count - cached);
      }

      auto remaining_credit = cached;
      while (head) {
        auto *node = head;
        head = node->next;
        account_deallocation(node->requested, bytes, true);
        if (remaining_credit != 0) {
          --remaining_credit;
          add_cached(slab, node);
        } else {
          node->next = slab.withheld;
          slab.withheld = node;
        }
      }

      const auto excess = count - cached;
      slab.withheld_blocks += excess;
      counters_.frees += count;
      counters_.overflows += excess;
      if (statistics_ != adaptive_statistics::disabled)
        metrics_.overflows += excess;
      if (excess != 0)
        backlog_.withheld.fetch_add(excess * bytes, std::memory_order_relaxed);
      if (cached != 0)
        backlog_.collect(cached * bytes);
      assert(slab.outstanding >= count);
      slab.outstanding -= count;
      collected += count;
    }
    return collected;
  }

  // p must be a live allocation from this heap, freed exactly once by owner.
  void deallocate(void *p, std::size_t requested) noexcept {
    if (!p)
      return;
    auto guard = directory_.lookup(p);
    deallocate_slab(static_cast<worker_slab *>(guard.get()), p, requested);
  }

  // The caller protects the identified slab through the return.
  void deallocate_slab(worker_slab *slab, void *p,
                       std::size_t requested) noexcept {
    assert(slab && slab->owner == owner_ && slab->outstanding);
    account_deallocation(requested, slab->block_size, false);
    auto *node = std::construct_at(static_cast<worker_slab::free_node *>(p),
                                   worker_slab::free_node{nullptr});
    --slab->outstanding;
    return_block(*slab, node);
  }

  void add_cached(worker_slab &slab, worker_slab::free_node *node) noexcept {
    bool const was_full = slab.free == nullptr;
    node->next = slab.free;
    slab.free = node;
    if (was_full) {
      slab.next = available_[slab.class_index];
      available_[slab.class_index] = &slab;
    }
  }

  void return_block(worker_slab &slab, worker_slab::free_node *node) noexcept {
    if (credit_)
      ++counters_.frees;
    if (!credit_ || credit_->recycle(slab.block_size) ||
        credit_->admit(slab.block_size, 1)) {
      add_cached(slab, node);
    } else {
      ++counters_.overflows;
      if (statistics_ != adaptive_statistics::disabled)
        ++metrics_.overflows;
      node->next = slab.backing_free;
      slab.backing_free = node;
    }
  }

  void *allocate_from_backing(slab_class cls) noexcept {
    worker_slab *slab = nullptr;
    for (auto &candidate : slabs_) {
      if (!candidate.base || candidate.class_index != cls.index)
        continue;
      if (candidate.withheld && credit_->admit(cls.size, 1)) {
        auto *node = candidate.withheld;
        candidate.withheld = node->next;
        --candidate.withheld_blocks;
        backlog_.withheld.fetch_sub(cls.size, std::memory_order_relaxed);
        backlog_.collect(cls.size);
        credit_->consume(cls.size);
        ++candidate.outstanding;
        return node;
      }
      if (candidate.backing_free && !slab)
        slab = &candidate;
    }
    if (!slab)
      slab = refill(cls);
    if (!slab)
      return nullptr;

    // This block goes straight from backing to live. Neither it nor other
    // backing-only blocks are visible to the reusable cache fast path.
    auto *node = slab->backing_free;
    slab->backing_free = node->next;
    ++slab->outstanding;
    auto *end = slab->backing_free;
    std::size_t count = 0;
    for (; end && count < 32; ++count)
      end = end->next;
    auto admitted = credit_->admit(cls.size, count);
    while (admitted--) {
      auto *next = slab->backing_free;
      slab->backing_free = next->next;
      add_cached(*slab, next);
    }
    return node;
  }

  void drain_credit(std::size_t blocks) noexcept {
    if (!credit_)
      return;
    publication_.publish(counters_);
    credit_->reconcile();
    auto const state = credit_->snapshot();
    if (!state || !state->shrink_target)
      return;
    auto remaining =
        state->cached - std::min(state->cached, *state->shrink_target);
    for (auto &head : available_) {
      while (head && blocks && remaining) {
        auto &slab = *head;
        auto *node = slab.free;
        slab.free = node->next;
        if (!slab.free)
          head = slab.next;
        node->next = slab.backing_free;
        slab.backing_free = node;
        credit_->consume(slab.block_size);
        remaining -= std::min(remaining, slab.block_size);
        --blocks;
      }
    }
    credit_->reconcile();
  }

  void account_allocation(std::size_t requested, std::size_t usable,
                          bool hit) noexcept {
    if (statistics_ == adaptive_statistics::disabled)
      return;
    ++metrics_.allocations;
    metrics_.cache_hits += hit;
    metrics_.requested_live += requested;
    metrics_.usable_live += usable;
  }

  void account_deallocation(std::size_t requested, std::size_t usable,
                            bool remote) noexcept {
    if (statistics_ == adaptive_statistics::disabled)
      return;
    ++metrics_.deallocations;
    metrics_.remote_frees += remote;
    metrics_.requested_live -= requested;
    metrics_.usable_live -= usable;
  }

  std::size_t reclaim_backing(std::size_t records) noexcept {
    if (!credit_ || slabs_.empty())
      return 0;
    std::size_t reclaimed = 0;
    for (std::size_t i = 0; i < std::min(records, slabs_.size()); ++i) {
      auto &slab = slabs_[reclaim_cursor_];
      reclaim_cursor_ = (reclaim_cursor_ + 1) % slabs_.size();
      if (!slab.base || slab.outstanding || slab.free)
        continue;
      auto const result = directory_.try_erase(slab.base, slab.size, &slab);
      if (result == slab_directory::erase_result::busy)
        continue;
      if (result != slab_directory::erase_result::erased)
        std::abort();
      auto const start =
          static_cast<std::size_t>(slab.base - reservation_.range().data());
      if (!reservation_.protect(start, slab.size, false))
        poisoned_.store(true, std::memory_order_relaxed);
      charged_ -= slab.size;
      reclaimed += slab.size;
      if (statistics_ != adaptive_statistics::disabled)
        ++metrics_.reclaimed_slabs;
      auto const returned = slab.withheld_blocks * slab.block_size;
      backlog_.withheld.fetch_sub(returned, std::memory_order_relaxed);
      backlog_.collect(returned);
      slab.base = nullptr;
    }
    return reclaimed;
  }

  std::optional<std::size_t> find_range(std::size_t size) const noexcept {
    auto const window = reservation_.range();
    auto const base = reinterpret_cast<std::uintptr_t>(window.data());
    auto next = credit_ ? 0 : offset_;
    while (next <= window.size()) {
      auto const padding = (size - (base + next) % size) % size;
      if (padding > window.size() - next ||
          size > window.size() - next - padding)
        break;
      auto const start = next + padding;
      if (!credit_)
        return start;
      next = start;
      for (auto const &slab : slabs_) {
        if (!slab.base)
          continue;
        auto const occupied =
            static_cast<std::size_t>(slab.base - window.data());
        if (occupied < start + size && start < occupied + slab.size)
          next = std::max(next, occupied + slab.size);
      }
      if (next == start)
        return start;
    }
    return {};
  }

private:
  worker_slab *refill(slab_class cls) noexcept {
    if (!credit_ && cls.slab_size > grant_ - charged_)
      return nullptr;
    worker_slab *slab = nullptr;
    for (auto &candidate : slabs_)
      if (!candidate.base) {
        slab = &candidate;
        break;
      }
    if (!slab)
      return nullptr;
    auto const start = find_range(cls.slab_size);
    if (!start)
      return nullptr;
    auto *data = reservation_.range().data() + *start;
    if (!reservation_.protect(*start, cls.slab_size, true))
      return nullptr;
    charged_ += cls.slab_size;
    slab->owner = owner_;
    slab->base = data;
    slab->size = cls.slab_size;
    slab->class_index = cls.index;
    slab->block_size = cls.size;
    slab->capacity = cls.slab_size / cls.size;
    slab->outstanding = 0;
    slab->backlog = credit_ ? &backlog_ : nullptr;
    slab->free = nullptr;
    slab->backing_free = nullptr;
    slab->withheld = nullptr;
    slab->withheld_blocks = 0;
    slab->next = nullptr;
    slab->remote_pending = nullptr;
    slab->remote_tail = nullptr;
    slab->pending_owner =
        slabs_.size() <= pending_.size() * pending_word_bits ? this : nullptr;
    if (!directory_.insert(data, cls.slab_size, slab)) {
      slab->base = nullptr;
      // If permission restoration fails, the unused range remains reserved
      // and potentially accessible. Do not reuse it or refill again.
      if (!reservation_.protect(*start, cls.slab_size, false))
        poisoned_.store(true, std::memory_order_relaxed);
      else
        charged_ -= cls.slab_size;
      return nullptr;
    }
    auto &list = credit_ ? slab->backing_free : slab->free;
    for (std::size_t i = 0; i < slab->capacity; ++i)
      list = std::construct_at(
          reinterpret_cast<worker_slab::free_node *>(data + i * cls.size),
          worker_slab::free_node{list});
    offset_ = *start + cls.slab_size;
    if (statistics_ != adaptive_statistics::disabled)
      ++metrics_.refills;
    if (!credit_) {
      slab->next = available_[cls.index];
      available_[cls.index] = slab;
    }
    return slab;
  }
  friend class worker_heap;
  friend class ::sched_flow::memory::scheduler_resource;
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
  // Four words cover the worker resource's 256 fixed slab records.
  static constexpr std::size_t pending_word_bits = 64;
  std::array<std::atomic<std::uint64_t>, 4> pending_{};
  std::size_t reclaim_cursor_{};
  std::atomic<bool> poisoned_{};
  remote_backlog backlog_;
  adaptive_counters counters_;
  counter_publication publication_;
  adaptive_statistics statistics_{adaptive_statistics::disabled};
  adaptive_cache_metrics metrics_;
  mutable std::mutex metrics_mutex_;
  adaptive_cache_metrics published_metrics_;
  unsigned metric_turn_{};
  std::optional<adaptive_heap_credit> credit_;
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
  void deallocate(void *p, std::size_t requested = 0) noexcept {
    assert(control_);
    control_->deallocate(p, requested);
  }
  std::size_t collect_remote(std::size_t blocks, std::size_t slabs,
                             bool allow_admission = true) noexcept {
    return control_ ? control_->collect_remote(blocks, slabs, allow_admission)
                    : 0;
  }
  void drain_credit(std::size_t blocks) noexcept {
    if (control_)
      control_->drain_credit(blocks);
  }
  std::size_t reclaim_backing(std::size_t records) noexcept {
    return control_ ? control_->reclaim_backing(records) : 0;
  }
  static void deallocate_remote(slab_directory &directory, void *p,
                                std::size_t requested = 0) noexcept {
    worker_heap_control::deallocate_remote(directory, p, requested);
  }

private:
  worker_heap_control *control_{};
};
} // namespace sched_flow::memory::detail

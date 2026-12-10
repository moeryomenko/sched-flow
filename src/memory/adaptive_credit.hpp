#pragma once

#include "credit_ledger.hpp"
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace sched_flow::memory::detail {

struct adaptive_epoch_hook {
  virtual ~adaptive_epoch_hook() = default;
  virtual void service() noexcept = 0;
  virtual void observe_core(std::size_t owner,
                            std::optional<std::uint64_t>) noexcept = 0;
};

// Externally shared backing for adaptive participants. All control/ledger
// operations take this mutex. No method invokes an allocator or scheduler
// callback while holding it.
class adaptive_credit_domain {
public:
  adaptive_credit_domain(std::size_t slots, std::size_t budget)
      : owners_(slots), shrinking_(std::make_unique<std::atomic_bool[]>(slots)),
        ledger_(owners_, budget) {}

  std::optional<credit_owner_id> attach(std::size_t slot) noexcept {
    std::lock_guard lock(mutex_);

    auto const owner = ledger_.attach(slot);
    if (owner)
      shrinking_[slot].store(false, std::memory_order_release);

    return owner;
  }

  bool grow(credit_owner_id owner, std::size_t target) noexcept {
    std::lock_guard lock(mutex_);
    return ledger_.grow(owner, target);
  }

  void set_budget(std::size_t budget) noexcept {
    std::lock_guard lock(mutex_);

    if (budget < ledger_.committed())
      frozen_.store(true, std::memory_order_release);

    ledger_.set_budget(budget);
    update_freeze();
  }

  std::size_t debt() const noexcept {
    std::lock_guard lock(mutex_);
    return ledger_.debt();
  }

  auto snapshot(credit_owner_id owner) const noexcept {
    std::lock_guard lock(mutex_);
    return ledger_.snapshot(owner);
  }

  bool snapshots(std::span<const credit_owner_id> owners,
                 std::span<credit_snapshot> output) const noexcept {
    if (owners.size() != output.size())
      return false;

    std::lock_guard lock(mutex_);

    for (std::size_t i = 0; i < owners.size(); ++i) {
      auto const state = ledger_.snapshot(owners[i]);
      if (!state)
        return false;

      output[i] = *state;
    }

    return true;
  }

  // Provision before any attached resource can run.
  void set_epoch_hook(std::weak_ptr<adaptive_epoch_hook> hook) noexcept {
    hook_ = std::move(hook);
  }
  void service() const noexcept {
    if (auto hook = hook_.lock())
      hook->service();
  }
  void observe_core(std::size_t owner,
                    std::optional<std::uint64_t> core) const noexcept {
    if (auto hook = hook_.lock())
      hook->observe_core(owner, core);
  }

  auto request_shrink(credit_owner_id owner, std::size_t target) noexcept {
    std::lock_guard lock(mutex_);

    auto const ticket = ledger_.request_shrink(owner, target);
    if (ticket)
      shrinking_[owner.slot].store(true, std::memory_order_release);

    return ticket;
  }

private:
  friend class adaptive_heap_credit;
  void update_freeze() noexcept {
    frozen_.store(ledger_.debt() != 0, std::memory_order_release);
  }
  std::vector<credit_owner_storage> owners_;
  std::unique_ptr<std::atomic_bool[]> shrinking_;
  std::atomic_bool frozen_{};
  mutable std::mutex mutex_;
  credit_ledger ledger_;
  std::weak_ptr<adaptive_epoch_hook> hook_;
};

// Owner-local charge journal. Nonempty cache allocation records consumption
// locally. Slow admission and bounded maintenance reconcile the journal.
// The heap must make all nodes unavailable before destroying this object.
class adaptive_heap_credit {
public:
  adaptive_heap_credit(std::shared_ptr<adaptive_credit_domain> domain,
                       credit_owner_id owner) noexcept
      : domain_(std::move(domain)), owner_(owner) {}
  adaptive_heap_credit(adaptive_heap_credit const &) = delete;
  adaptive_heap_credit &operator=(adaptive_heap_credit const &) = delete;

  void consume(std::size_t bytes) noexcept { consumed_ += bytes; }

  // The bytes are still charged in the ledger. Only the owner can reuse
  // them or acknowledge a shrink, so a racing cut cannot reuse this charge
  // before the owner processes the cut.
  bool recycle(std::size_t bytes) noexcept {
    if (bytes > consumed_ || !can_recycle())
      return false;

    consumed_ -= bytes;

    return true;
  }

  std::size_t recycle(std::size_t block_size, std::size_t count) noexcept {
    count = std::min(count, consumed_ / block_size);
    if (count == 0 || !can_recycle())
      return 0;

    consumed_ -= count * block_size;

    return count;
  }

  // Charge before the owner can publish any list entries. The transaction
  // admits as many complete blocks as current headroom permits.
  std::size_t admit(std::size_t block_size, std::size_t count) noexcept {
    std::lock_guard lock(domain_->mutex_);
    sync();
    auto &ledger = domain_->ledger_;

    auto const state = ledger.snapshot(owner_);
    if (!state || state->shrink_target || ledger.debt())
      return 0;

    count =
        std::min(count, (state->committed - state->cached - state->reserved) /
                            block_size);
    auto const ticket = ledger.reserve(owner_, count * block_size);

    return ticket && ledger.publish(*ticket) ? count : 0;
  }

  void reconcile() noexcept {
    std::lock_guard lock(domain_->mutex_);
    sync();

    if (domain_->ledger_.acknowledge_drained(owner_))
      domain_->shrinking_[owner_.slot].store(false, std::memory_order_release);

    domain_->update_freeze();
  }

  auto snapshot() const noexcept { return domain_->snapshot(owner_); }
  auto owner() const noexcept { return owner_; }
  void service() const noexcept { domain_->service(); }
  void observe_core(std::optional<std::uint64_t> core) const noexcept {
    domain_->observe_core(owner_.slot, core);
  }

  // Called after the heap releases its directory entries. No producer or
  // adopter can use the endpoint at this point.
  ~adaptive_heap_credit() {
    std::lock_guard lock(domain_->mutex_);
    auto &ledger = domain_->ledger_;

    if (auto const state = ledger.snapshot(owner_)) {
      (void)ledger.release_cached(owner_, state->cached);
      (void)ledger.finish_drained_owner(owner_);
      domain_->update_freeze();
    }
  }

private:
  bool can_recycle() const noexcept {
    return !domain_->frozen_.load(std::memory_order_acquire) &&
           !domain_->shrinking_[owner_.slot].load(std::memory_order_acquire);
  }

  void sync() noexcept {
    if (consumed_ && domain_->ledger_.release_cached(owner_, consumed_))
      consumed_ = 0;
  }
  std::shared_ptr<adaptive_credit_domain> domain_;
  credit_owner_id owner_;
  std::size_t consumed_{};
};

} // namespace sched_flow::memory::detail

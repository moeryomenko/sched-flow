#pragma once

#include <cstddef>
#include <memory>
#include <span>

namespace sched_flow::memory {

// Requested capacities in bytes. Both initial and minimum must be <= maximum.
struct cache_budget_slot {
  std::size_t initial{}, minimum{}, maximum{};
};

// Immutable aggregate grants for explicitly participating allocator caches.
// Construction allocates and may throw invalid_argument or allocation errors.
// Concurrent resource construction is safe; destruction must not race calls.
class cache_budget_domain {
  struct state;
  class lease {
  public:
    lease() noexcept = default;
    lease(lease const &) = delete;
    lease &operator=(lease const &) = delete;
    lease(lease &&other) noexcept;
    lease &operator=(lease &&other) noexcept;
    ~lease();
    explicit operator bool() const noexcept { return bool(state_); }
    std::size_t capacity() const noexcept { return capacity_; }

  private:
    friend class cache_budget_domain;
    lease(std::shared_ptr<state> state, std::size_t index) noexcept;
    void reset() noexcept;
    std::shared_ptr<state> state_;
    std::size_t index_{};
    std::size_t capacity_{};
  };

public:
  cache_budget_domain(std::size_t budget,
                      std::span<cache_budget_slot const> slots);
  ~cache_budget_domain();
  cache_budget_domain(cache_budget_domain const &) = delete;
  cache_budget_domain &operator=(cache_budget_domain const &) = delete;

private:
  friend class worker_resource;
  friend class scheduler_resource;
  lease try_acquire(std::size_t index) const noexcept;
  std::shared_ptr<state> state_;
};
} // namespace sched_flow::memory

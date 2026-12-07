#include "capacity_controller.hpp"
#include <mutex>
#include <sched-flow/memory/cache_budget.hpp>
#include <stdexcept>
#include <utility>
#include <vector>

namespace sched_flow::memory {
struct cache_budget_domain::state {
  std::mutex mutex;
  std::vector<std::size_t> grants;
  std::vector<bool> claimed;
};
cache_budget_domain::cache_budget_domain(
    std::size_t budget, std::span<cache_budget_slot const> slots)
    : state_(std::make_shared<state>()) {
  std::vector<detail::capacity_slot> proposal;

  proposal.reserve(slots.size());
  for (auto const &slot : slots) {
    if (slot.minimum > slot.maximum || slot.initial > slot.maximum)
      throw std::invalid_argument("invalid cache budget slot");

    proposal.push_back({slot.initial, slot.minimum, slot.maximum, 0, 0});
  }

  std::vector<detail::capacity_sample> samples(slots.size());

  detail::capacity_policy policy{};

  policy.budget = budget;

  (void)detail::propose_capacities(proposal, samples, policy, false);

  state_->grants.reserve(slots.size());
  for (auto const &slot : proposal)
    state_->grants.push_back(slot.capacity);

  state_->claimed.resize(slots.size());
}
cache_budget_domain::~cache_budget_domain() = default;
cache_budget_domain::lease
cache_budget_domain::try_acquire(std::size_t i) const noexcept {
  std::lock_guard lock(state_->mutex);
  if (i >= state_->grants.size() || state_->claimed[i])
    return {};

  state_->claimed[i] = true;

  return lease(state_, i);
}
cache_budget_domain::lease::lease(std::shared_ptr<state> state,
                                  std::size_t index) noexcept
    : state_(std::move(state)), index_(index),
      capacity_(state_->grants[index]) {}
cache_budget_domain::lease::lease(lease &&other) noexcept
    : state_(std::move(other.state_)), index_(other.index_),
      capacity_(other.capacity_) {}
cache_budget_domain::lease &
cache_budget_domain::lease::operator=(lease &&other) noexcept {
  if (this != &other) {
    reset();

    state_ = std::move(other.state_);
    index_ = other.index_;
    capacity_ = other.capacity_;
  }

  return *this;
}
cache_budget_domain::lease::~lease() { reset(); }
void cache_budget_domain::lease::reset() noexcept {
  if (!state_)
    return;
  {
    std::lock_guard lock(state_->mutex);
    state_->claimed[index_] = false;
  }

  state_.reset();
}
} // namespace sched_flow::memory

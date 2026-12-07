#include "adaptive_epoch.hpp"

#include <algorithm>

namespace sched_flow::memory::detail {
namespace {

std::uint32_t ratio(std::uint64_t value, std::uint64_t total) noexcept {
  if (!total)
    return 0;
  if (value >= total)
    return 1000;

  auto const whole = total / 1000;
  auto const remainder = total % 1000;

  std::uint32_t low = 0;

  std::uint32_t high = 1000;
  while (low < high) {
    auto const middle = low + (high - low + 1) / 2;

    auto const threshold = middle * whole + (middle * remainder + 999) / 1000;
    if (threshold <= value)
      low = middle;
    else
      high = middle - 1;
  }

  return low;
}

bool valid_interval(adaptive_counters current,
                    adaptive_counters before) noexcept {
  if (current.attempts < before.attempts || current.misses < before.misses ||
      current.frees < before.frees || current.overflows < before.overflows)
    return false;

  return current.misses - before.misses <= current.attempts - before.attempts &&
         current.overflows - before.overflows <= current.frees - before.frees;
}

} // namespace

adaptive_epoch_controller::adaptive_epoch_controller(
    std::shared_ptr<adaptive_credit_domain> domain,
    std::span<const adaptive_epoch_owner> owners, capacity_policy policy,
    unsigned recovery_epochs)
    : domain_(std::move(domain)), owners_(owners.size()), slots_(owners.size()),
      proposal_(owners.size()), input_(owners.size()), baseline_(owners.size()),
      credit_(owners.size()), requests_(owners.size()), workers_(owners.size()),
      groups_(owners.size()), floors_(owners.size()), shares_(owners.size()),
      policy_(policy), recovery_epochs_(std::max(1U, recovery_epochs)) {
  policy_.enabled = true;

  for (std::size_t i = 0; i < owners.size(); ++i) {
    auto const &owner = owners[i];
    owners_[i] = owner.credit;
    auto const floor = std::min(owner.minimum, owner.maximum);
    slots_[i] = {0, floor, owner.maximum, floor};
    input_[i].worker = {owner.credit.slot, owner.credit.generation};
    input_[i].weight = owner.weight;
  }
}

adaptive_pressure adaptive_epoch_controller::state() const noexcept {
  std::lock_guard lock(mutex_);
  return state_;
}

bool adaptive_epoch_controller::run(
    std::span<const adaptive_epoch_sample> samples, std::uint64_t topology,
    std::size_t budget, bool pressure) noexcept {
  std::lock_guard lock(mutex_);

  if (samples.size() != slots_.size())
    return false;

  bool const stale_topology = topology_ && topology < *topology_;

  bool const new_topology = !topology_ || topology != *topology_;
  if (new_topology && !stale_topology)
    topology_ = topology;

  if (pressure) {
    state_ = adaptive_pressure::pressure;
    recovery_count_ = 0;
  } else if (state_ == adaptive_pressure::pressure) {
    state_ = adaptive_pressure::recovery;
  }

  policy_.budget = state_ == adaptive_pressure::normal ? budget : 0;

  domain_->set_budget(policy_.budget);
  if (!domain_->snapshots(owners_, credit_))
    return false;

  bool all_valid = !new_topology && !stale_topology;

  for (std::size_t i = 0; i < samples.size(); ++i) {
    auto const &sample = samples[i];
    auto &input = input_[i];

    input.sample_valid = false;

    if (!stale_topology) {
      auto const before = baseline_[i];
      baseline_[i] = sample.counters;
      input.core = sample.core;

      if (!new_topology && before && sample.counters &&
          valid_interval(*sample.counters, *before)) {
        auto const &current = *sample.counters;

        input.sample = {ratio(current.misses - before->misses,
                              current.attempts - before->attempts),
                        ratio(current.overflows - before->overflows,
                              current.frees - before->frees),
                        0, ratio(credit_[i].cached, credit_[i].committed)};
        input.sample_valid = true;
      }
    }

    all_valid = all_valid && input.sample_valid;
  }

  if (state_ == adaptive_pressure::recovery) {
    recovery_count_ = all_valid ? recovery_count_ + 1 : 0;
    if (recovery_count_ == recovery_epochs_) {
      state_ = adaptive_pressure::normal;
      policy_.budget = budget;
      domain_->set_budget(budget);
    }
  }

  return publish(state_ != adaptive_pressure::normal);
}

bool adaptive_epoch_controller::publish(bool pressure) noexcept {
  for (std::size_t i = 0; i < slots_.size(); ++i) {
    slots_[i].capacity = credit_[i].committed;
    proposal_[i] = slots_[i];
  }

  adaptive_capacity_scratch const scratch{requests_, workers_, groups_, floors_,
                                          shares_};
  if (!propose_adaptive_capacities(proposal_, input_, policy_, epoch_++,
                                   pressure, scratch))
    return false;

  bool waiting = false;

  for (std::size_t i = 0; i < slots_.size(); ++i) {
    auto const &proposed = proposal_[i];
    auto &slot = slots_[i];

    slot.demand = proposed.demand;
    slot.requested = proposed.requested;

    if (pressure || proposed.residence >= slot.residence)
      slot.residence = proposed.residence;

    waiting |= credit_[i].shrink_target.has_value();
    if (proposed.capacity < slot.capacity &&
        domain_->request_shrink(owners_[i], proposed.capacity)) {
      slot.residence = proposed.residence;
      waiting = true;
    }
  }
  if (!waiting && !pressure) {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
      auto const &proposed = proposal_[i];
      if (proposed.capacity > slots_[i].capacity &&
          domain_->grow(owners_[i], proposed.capacity))
        slots_[i].residence = proposed.residence;
    }
  }

  return true;
}

} // namespace sched_flow::memory::detail

#include "ledger.hpp"

#include <algorithm>
#include <exception>
#include <limits>
#include <utility>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error The CPU admission ledger must be compiled with exceptions disabled
#endif

namespace sched_flow::cpu::admission {
namespace {

constexpr auto max_quantity = std::numeric_limits<quantity>::max();
constexpr auto max_burst = max_quantity / credit_per_unit;

struct gate_attempt {
  std::atomic_flag &gate;
  bool acquired{!gate.test_and_set(std::memory_order_acquire)};

  ~gate_attempt() {
    if (acquired)
      gate.clear(std::memory_order_release);
  }
};

auto validate(configuration_policy const &policy) noexcept
    -> std::expected<void, error> {
  if (policy.mode != mode::fixed && policy.mode != mode::observe)
    return std::unexpected(error::invalid_configuration);

  for (std::size_t dim = 0; dim < policy.root.burst.size(); ++dim) {
    auto rate_room = policy.root.rate[dim];
    auto burst_room = policy.root.burst[dim];
    if (burst_room > max_burst)
      return std::unexpected(error::overflow);
    for (auto const &cls : policy.classes) {
      if (cls.burst[dim] > max_burst)
        return std::unexpected(error::overflow);
      if (cls.rate[dim] > rate_room || cls.burst[dim] > burst_room)
        return std::unexpected(error::invalid_configuration);
      rate_room -= cls.rate[dim];
      burst_room -= cls.burst[dim];
    }
  }
  return {};
}

void refill(traffic &balance, bucket_policy const &policy,
            quantity elapsed) noexcept {
  for (std::size_t dim = 0; dim < balance.size(); ++dim) {
    auto const cap = policy.burst[dim] * credit_per_unit;
    auto const rate = policy.rate[dim];
    auto const room = cap - balance[dim];
    if (rate != 0)
      balance[dim] += elapsed > room / rate ? room : elapsed * rate;
  }
}

} // namespace

auto round_charge(quantity amount, quantity unit) noexcept
    -> std::expected<quantity, error> {
  if (unit == 0)
    return std::unexpected(error::invalid_request);
  return amount / unit + static_cast<quantity>(amount % unit != 0);
}

auto to_tick(std::chrono::nanoseconds elapsed) noexcept
    -> std::expected<tick, error> {
  if (!std::in_range<quantity>(elapsed.count()))
    return std::unexpected(error::overflow);
  return tick{static_cast<quantity>(elapsed.count())};
}

segment::segment(ledger &owner, control::operation_control::work_ref work,
                 plan chosen) noexcept
    : owner_(owner), work_(std::move(work)), plan_(chosen) {}

segment::~segment() {
  if (phase_ == phase::active)
    std::terminate();
}

ledger::~ledger() {
  if (active_ != 0)
    std::terminate();
}

auto ledger::configure(configuration_policy const &policy, traffic max_segment,
                       std::uint32_t global_limit, std::span<core_state> cores,
                       tick now) noexcept -> std::expected<void, error> {
  if (limit_ != 0 || global_limit == 0 ||
      std::ranges::none_of(
          cores, [](core_state const &core) { return core.limit_ != 0; }))
    return std::unexpected(error::invalid_configuration);
  if (auto result = validate(policy); !result)
    return result;

  policy_ = policy;
  max_segment_ = max_segment;
  limit_ = global_limit;
  cores_ = cores;
  last_ = now;
  if (policy.mode == mode::fixed) {
    for (std::size_t dim = 0; dim < max_segment.size(); ++dim) {
      root_.balance[dim] = policy.root.burst[dim] * credit_per_unit;
      for (std::size_t cls = 0; cls < class_count; ++cls)
        classes_[cls].balance[dim] =
            policy.classes[cls].burst[dim] * credit_per_unit;
    }
  }
  return {};
}

void ledger::advance(tick now) noexcept {
  auto const elapsed = (now - last_).count();
  last_ = now;
  refill(root_.balance, policy_.root, elapsed);
  for (std::size_t cls = 0; cls < class_count; ++cls)
    refill(classes_[cls].balance, policy_.classes[cls], elapsed);
}

auto ledger::try_reconfigure(configuration_policy const &policy,
                             accounting_time time) noexcept
    -> std::expected<void, error> {
  if (auto result = validate(policy); !result)
    return result;

  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return std::unexpected(error::contended);
  if (limit_ == 0)
    return std::unexpected(error::unconfigured);
  auto const entering_fixed =
      policy_.mode == mode::observe && policy.mode == mode::fixed;
  if (entering_fixed && active_ != 0)
    return std::unexpected(error::drain_required);

  auto const now = time.read();
  if (now < last_)
    return std::unexpected(error::stale_time);
  advance(now);
  auto const clamp = [entering_fixed](traffic &balance,
                                      bucket_policy const &bucket) noexcept {
    for (std::size_t dim = 0; dim < balance.size(); ++dim)
      balance[dim] =
          entering_fixed
              ? 0
              : std::min(balance[dim], bucket.burst[dim] * credit_per_unit);
  };
  clamp(root_.balance, policy.root);
  for (std::size_t cls = 0; cls < class_count; ++cls)
    clamp(classes_[cls].balance, policy.classes[cls]);
  policy_ = policy;
  return {};
}

namespace {
struct bucket_balances {
  traffic const &root;
  traffic const &service;
};

auto evaluate_budget(configuration_policy const &policy, std::size_t cls,
                     bucket_balances balance, traffic const &charge,
                     tick now) noexcept -> decision {
  if (policy.mode == mode::observe)
    return {status::committed};

  for (std::size_t dim = 0; dim < charge.size(); ++dim) {
    if (charge[dim] > policy.classes[cls].burst[dim] ||
        charge[dim] > policy.root.burst[dim])
      return {status::oversized};
  }

  tick delay{};
  for (std::size_t dim = 0; dim < charge.size(); ++dim) {
    auto const cost = charge[dim] * credit_per_unit;
    auto const class_balance = balance.service[dim];
    auto const root_balance = balance.root[dim];
    // The paired invariant means a funded class always has root backing.
    // For a deficit, the class takes at least as long to refill as the root
    // (class balance and rate are both no greater than the root's).
    if (cost > std::min(class_balance, root_balance)) {
      auto const rate = policy.classes[cls].rate[dim];
      if (rate == 0)
        return {status::zero_rate};
      auto const deficit = cost - class_balance;
      delay = std::max(delay, tick{(deficit - 1) / rate + 1});
    }
  }
  if (delay > tick::max() - now)
    return {status::clock_range};
  if (delay != tick{})
    return {status::refill, now + delay};
  return {status::committed};
}
} // namespace

auto traffic_projection::assess(plan const &item) const noexcept -> decision {
  auto const cls = static_cast<std::size_t>(item.service);
  if (cls >= class_count)
    return {status::invalid_request};
  return evaluate_budget(policy_, cls,
                         {.root = root_, .service = classes_[cls]}, item.charge,
                         now_);
}

bool traffic_projection::try_spend(plan const &item) noexcept {
  if (assess(item).status != status::committed)
    return false;
  if (policy_.mode == mode::fixed) {
    auto &balance = classes_[static_cast<std::size_t>(item.service)];
    for (std::size_t dim = 0; dim != item.charge.size(); ++dim) {
      auto const cost = item.charge[dim] * credit_per_unit;
      balance[dim] -= cost;
      root_[dim] -= cost;
    }
  }
  return true;
}

auto ledger::check_budget(std::size_t cls, traffic const &charge,
                          tick now) const noexcept -> decision {
  return evaluate_budget(
      policy_, cls, {.root = root_.balance, .service = classes_[cls].balance},
      charge, now);
}

auto ledger::assess(segment const &item, std::size_t core, accounting_time time,
                    eligibility eligible, bool prefer_core) noexcept
    -> decision {
  auto const cls = static_cast<std::size_t>(item.plan_.service);
  if (&item.owner_ != this || core >= cores_.size() || cls >= class_count)
    return {status::invalid_request};
  if (item.phase_ != segment::phase::queued)
    return {status::inactive};
  if (!eligible.dependencies_ready)
    return {status::dependency};
  if (!eligible.lifetime_reserved)
    return {status::lifetime};
  if (!eligible.authorized_placement || cores_[core].limit_ == 0)
    return {status::ineligible};

  auto const &charge = item.plan_.charge;
  for (std::size_t dim = 0; dim < charge.size(); ++dim) {
    if (charge[dim] > max_segment_[dim])
      return {status::oversized};
  }
  auto const now = time.read();
  if (now < last_)
    return {status::stale_time};
  if (item.plan_.deadline && now >= *item.plan_.deadline)
    return {status::expired};
  advance(now);
  auto result = check_budget(cls, charge, now);
  if (result.status == status::committed) {
    if (prefer_core && cores_[core].active_ == cores_[core].limit_)
      return {status::core_permits};
    if (active_ == limit_)
      result = {status::global_permits};
    else if (cores_[core].active_ == cores_[core].limit_)
      result = {status::core_permits};
  }
  return result;
}

auto ledger::try_assess(segment const &item, std::size_t core,
                        accounting_time time, eligibility eligible) noexcept
    -> decision {
  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return {status::contended};
  return assess(item, core, time, eligible, true);
}

auto ledger::try_commit(segment &item, std::size_t core, accounting_time time,
                        eligibility eligible) noexcept -> decision {
  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return {status::contended};
  auto const result = assess(item, core, time, eligible, false);

  if (result.status != status::committed && result.status != status::refill &&
      result.status != status::zero_rate &&
      result.status != status::clock_range &&
      result.status != status::global_permits &&
      result.status != status::core_permits)
    return result;
  if (!item.work_.try_authorize_segment())
    return {status::sealed};
  if (result.status != status::committed)
    return result;

  auto const &charge = item.plan_.charge;
  auto &service = classes_[static_cast<std::size_t>(item.plan_.service)];
  for (std::size_t dim = 0; dim < charge.size(); ++dim) {
    if (policy_.mode == mode::observe) {
      root_.observed[dim] +=
          std::min(charge[dim], max_quantity - root_.observed[dim]);
      service.observed[dim] +=
          std::min(charge[dim], max_quantity - service.observed[dim]);
    } else {
      auto const cost = charge[dim] * credit_per_unit;
      root_.balance[dim] -= cost;
      service.balance[dim] -= cost;
    }
  }
  ++active_;
  ++cores_[core].active_;
  item.core_ = core;
  item.phase_ = segment::phase::active;
  return result;
}

auto ledger::try_settle(segment &item) noexcept -> status {
  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return status::contended;
  if (&item.owner_ != this)
    return status::invalid_request;
  if (item.phase_ != segment::phase::active)
    return status::inactive;
  --active_;
  --cores_[item.core_].active_;
  item.phase_ = segment::phase::settled;
  return status::settled;
}

auto ledger::try_snapshot(accounting_time time, std::size_t core) noexcept
    -> std::expected<snapshot, error> {
  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return std::unexpected(error::contended);
  if (limit_ == 0)
    return std::unexpected(error::unconfigured);
  if (core >= cores_.size())
    return std::unexpected(error::invalid_request);
  auto const now = time.read();
  if (now < last_)
    return std::unexpected(error::stale_time);
  advance(now);
  return snapshot{root_, classes_, active_, cores_[core].active_};
}

auto ledger::try_available(std::size_t core) noexcept
    -> std::expected<availability, error> {
  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return std::unexpected(error::contended);
  if (limit_ == 0)
    return std::unexpected(error::unconfigured);
  if (core >= cores_.size())
    return std::unexpected(error::invalid_request);
  return availability{limit_ - active_,
                      cores_[core].limit_ - cores_[core].active_};
}

auto ledger::try_project_traffic(accounting_time time) noexcept
    -> std::expected<traffic_projection, error> {
  gate_attempt const attempt{gate_};
  if (!attempt.acquired)
    return std::unexpected(error::contended);
  if (limit_ == 0)
    return std::unexpected(error::unconfigured);
  auto const now = time.read();
  if (now < last_)
    return std::unexpected(error::stale_time);
  advance(now);
  traffic_projection result;
  result.policy_ = policy_;
  result.now_ = now;
  result.root_ = root_.balance;
  for (std::size_t cls = 0; cls != class_count; ++cls)
    result.classes_[cls] = classes_[cls].balance;
  return result;
}

} // namespace sched_flow::cpu::admission

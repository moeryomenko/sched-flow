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

struct balance_view {
  traffic const &available;
  traffic const &outstanding;
};

auto refilled(bucket_policy const &policy, balance_view balance,
              std::size_t dim, tick elapsed) noexcept -> quantity {
  auto const cap = policy.burst[dim] * credit_per_unit;
  auto const rate = policy.rate[dim];
  auto const available = balance.available[dim];
  auto const outstanding = balance.outstanding[dim];
  auto const room = cap > outstanding ? cap - outstanding - available : 0;

  auto const time = elapsed.count();

  return available + (rate != 0 && time > room / rate ? room : time * rate);
}

void refill(bucket_snapshot &bucket, bucket_policy const &policy,
            tick elapsed) noexcept {
  for (std::size_t dim = 0; dim < bucket.balance.size(); ++dim)
    bucket.balance[dim] = refilled(
        policy,
        {.available = bucket.balance, .outstanding = bucket.outstanding}, dim,
        elapsed);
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
  if (active_ != 0 || live_grants_ != 0)
    std::terminate();
}

auto ledger::configure(configuration_policy const &policy, traffic max_segment,
                       std::uint32_t global_limit, std::span<core_state> cores,
                       tick now, grants::profile grants) noexcept
    -> std::expected<void, error> {
  if (limit_ != 0 || global_limit == 0 ||
      std::ranges::none_of(
          cores, [](core_state const &core) { return core.limit_ != 0; }))
    return std::unexpected(error::invalid_configuration);

  if (auto result = validate(policy); !result)
    return result;

  if (!grants.holders.empty() &&
      (grants.holders.size() != cores.size() ||
       grants.holders.size() > grants::max_holders ||
       std::ranges::any_of(grants.holders,
                           [](auto const &slot) { return slot.live_; })))
    return std::unexpected(error::invalid_configuration);

  bool enabled = false;

  for (std::size_t dim = 0; dim != max_segment.size(); ++dim) {
    if (grants.reserve[dim] > max_burst ||
        grants.maximum_outstanding[dim] > max_burst)
      return std::unexpected(error::overflow);
    if (grants.maximum_outstanding[dim] != 0 && grants.reserve[dim] == 0)
      return std::unexpected(error::invalid_configuration);

    enabled |= grants.maximum_outstanding[dim] != 0;
  }

  if (enabled == grants.holders.empty())
    return std::unexpected(error::invalid_configuration);

  policy_ = policy;
  grants_ = grants;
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
  auto const elapsed = now - last_;
  last_ = now;

  auto const &policy = effective_policy();

  refill(root_, policy.root, elapsed);
  for (std::size_t cls = 0; cls < class_count; ++cls)
    refill(classes_[cls], policy.classes[cls], elapsed);

  if (pending_)
    clamp_classes();
}

auto ledger::effective_policy() const noexcept -> configuration_policy const & {
  return pending_ ? pending_->envelope : policy_;
}

void ledger::clamp_classes() noexcept {
  auto room = root_.balance;
  for (auto &cls : classes_) {
    for (std::size_t dim = 0; dim != room.size(); ++dim) {
      cls.balance[dim] = std::min(cls.balance[dim], room[dim]);
      room[dim] -= cls.balance[dim];
    }
  }
}

void ledger::clamp_to(configuration_policy const &policy) noexcept {
  auto const entering_fixed =
      policy_.mode == mode::observe && policy.mode == mode::fixed;

  auto const clamp = [entering_fixed](bucket_snapshot &account,
                                      bucket_policy const &bucket) noexcept {
    for (std::size_t dim = 0; dim < account.balance.size(); ++dim) {
      auto const cap = bucket.burst[dim] * credit_per_unit;
      auto const outstanding = account.outstanding[dim];
      account.balance[dim] =
          entering_fixed || cap <= outstanding
              ? 0
              : std::min(account.balance[dim], cap - outstanding);
    }
  };

  clamp(root_, policy.root);
  for (std::size_t cls = 0; cls < class_count; ++cls)
    clamp(classes_[cls], policy.classes[cls]);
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

  if (pending_ && pending_->target != policy)
    return std::unexpected(error::grant_busy);

  auto const entering_fixed =
      policy_.mode == mode::observe && policy.mode == mode::fixed;
  if (entering_fixed && active_ != 0)
    return std::unexpected(error::drain_required);

  auto const now = time.read();
  if (now < last_)
    return std::unexpected(error::stale_time);

  advance(now);

  if (pending_)
    return std::unexpected(error::drain_required);

  if (live_grants_ != 0) {
    auto envelope = policy_;

    bool drain = policy.mode != policy_.mode;

    auto const restrict = [&drain](bucket_policy &current,
                                   bucket_policy const &target) noexcept {
      drain |= current.burst != target.burst;

      for (std::size_t dim = 0; dim != current.burst.size(); ++dim)
        current.burst[dim] = std::min(current.burst[dim], target.burst[dim]);
    };

    restrict(envelope.root, policy.root);
    for (std::size_t cls = 0; cls != class_count; ++cls)
      restrict(envelope.classes[cls], policy.classes[cls]);

    if (drain) {
      pending_.emplace(transition{policy, envelope});
      clamp_to(envelope);
      clamp_classes();
      recall_all();

      return std::unexpected(error::drain_required);
    }
  }

  clamp_to(policy);

  policy_ = policy;

  return {};
}

namespace {
bool fits(traffic const &charge, traffic const &limit) noexcept {
  for (std::size_t dim = 0; dim != charge.size(); ++dim) {
    if (charge[dim] > limit[dim])
      return false;
  }

  return true;
}

bool covers(traffic const &usable, traffic const &charge) noexcept {
  for (std::size_t dim = 0; dim != charge.size(); ++dim) {
    if (charge[dim] > usable[dim] / credit_per_unit)
      return false;
  }

  return true;
}

auto evaluate_budget(configuration_policy const &active,
                     configuration_policy const *pending, std::size_t cls,
                     balance_view root, auto const &class_balance,
                     traffic const &charge, tick now) noexcept -> decision {
  auto const &policy = pending != nullptr ? *pending : active;

  if (policy.mode == mode::observe)
    return {status::committed};

  // Configuration validation ensures every class capacity fits the root.
  if (!fits(charge, policy.classes[cls].burst))
    return {pending != nullptr && fits(charge, active.classes[cls].burst)
                ? status::grant_return
                : status::oversized};

  tick delay{};

  bool settlement_needed = false;

  bool return_can_fund = true;
  auto const assess_account = [&](bucket_policy const &bucket, balance_view b) {
    for (std::size_t dim = 0; dim < charge.size(); ++dim) {
      auto const cost = charge[dim] * credit_per_unit;
      if (cost <= b.available[dim])
        continue;

      auto const deficit = cost - b.available[dim];
      auto const outstanding = b.outstanding[dim];
      return_can_fund &= deficit <= outstanding;

      auto const rate = bucket.rate[dim];
      if (rate == 0 && deficit > outstanding)
        return false;
      if (rate == 0 ||
          outstanding > bucket.burst[dim] * credit_per_unit - cost) {
        settlement_needed = true;
        continue;
      }

      delay = std::max(delay, tick{(deficit - 1) / rate + 1});
    }

    return true;
  };
  if (!assess_account(policy.classes[cls], class_balance(cls)) ||
      !assess_account(policy.root, root))
    return {pending != nullptr ? status::grant_return : status::zero_rate};
  if (settlement_needed)
    return {status::grant_return};

  if (pending != nullptr && delay != tick{}) {
    // At the earliest time all individual buckets can fund the charge, apply
    // the same class order as clamp_classes(). No class is clipped before root
    // saturation: the root accrues at least as fast as all classes combined.
    // Once root is full, room after earlier classes can only decrease until
    // the next consumption or settlement. If any dimension fails here, a
    // later refill alone cannot help. Include dimensions that are funded now.
    for (std::size_t dim = 0; dim != charge.size(); ++dim) {
      if (charge[dim] == 0)
        continue;

      auto room = refilled(policy.root, root, dim, delay);
      for (std::size_t earlier = 0; earlier != cls; ++earlier) {
        auto const claimed = refilled(policy.classes[earlier],
                                      class_balance(earlier), dim, delay);
        room -= std::min(room, claimed);
      }

      if (charge[dim] * credit_per_unit > room)
        return {status::grant_return};
    }
  }
  if (delay > tick::max() - now)
    return {pending != nullptr || return_can_fund ? status::grant_return
                                                  : status::clock_range};
  if (delay != tick{})
    return {status::refill, now + delay};

  return {status::committed};
}
} // namespace

projected_grants::projected_grants(projected_grants const &other) noexcept {
  *this = other;
}

auto projected_grants::operator=(projected_grants const &other) noexcept
    -> projected_grants & {
  if (this == &other)
    return *this;

  owner = other.owner;
  usable_holders = other.usable_holders;
  root_outstanding = other.root_outstanding;
  outstanding = other.outstanding;

  usable_holders.each(
      [&](std::size_t core) { holders[core] = other.holders[core]; });

  return *this;
}

bool projected_balances::grant_funds(
    plan const &item, grants::token grant,
    projected_grants const *allowances) noexcept {
  if (!allowances || grant.owner_ != allowances->owner ||
      !allowances->usable_holders.contains(grant.core()))
    return false;

  auto const &holder = allowances->holders[grant.core()];

  return holder.generation == grant.slot_.generation &&
         holder.service == item.service && covers(holder.usable, item.charge);
}

auto projected_balances::assess(
    plan const &item, std::optional<grants::token> grant,
    projected_grants const *allowances) const noexcept -> decision {
  auto const cls = static_cast<std::size_t>(item.service);
  if (cls >= class_count)
    return {status::invalid_request};

  if (grant && grant_funds(item, *grant, allowances))
    return {status::committed};

  if (policy_.mode == mode::observe && !pending_envelope_)
    return {status::committed};

  constexpr traffic empty{};
  auto const class_balance = [&](std::size_t index) -> balance_view {
    return {.available = classes_[index],
            .outstanding = allowances ? allowances->outstanding[index] : empty};
  };

  return evaluate_budget(
      policy_, pending_envelope_ ? &*pending_envelope_ : nullptr, cls,
      {.available = root_,
       .outstanding = allowances ? allowances->root_outstanding : empty},
      class_balance, item.charge, now_);
}

bool projected_balances::try_spend(plan const &item,
                                   std::optional<grants::token> grant,
                                   projected_grants *allowances) noexcept {
  if (grant && grant_funds(item, *grant, allowances)) {
    auto &usable = allowances->holders[grant->core()].usable;

    for (std::size_t dim = 0; dim != usable.size(); ++dim)
      usable[dim] -= item.charge[dim] * credit_per_unit;

    return true;
  }
  if (assess(item, {}, allowances).status != status::committed)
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
  auto const class_balance = [&](std::size_t index) -> balance_view {
    auto const &account = classes_[index];
    return {.available = account.balance, .outstanding = account.outstanding};
  };

  return evaluate_budget(
      policy_, pending_ ? &pending_->envelope : nullptr, cls,
      {.available = root_.balance, .outstanding = root_.outstanding},
      class_balance, charge, now);
}

auto ledger::validate_assessment(segment const &item, std::size_t core,
                                 eligibility eligible) const noexcept
    -> status {
  auto const cls = static_cast<std::size_t>(item.plan_.service);
  if (&item.owner_ != this || core >= cores_.size() || cls >= class_count)
    return status::invalid_request;

  if (item.phase_ != segment::phase::queued)
    return status::inactive;

  if (!eligible.dependencies_ready)
    return status::dependency;

  if (!eligible.lifetime_reserved)
    return status::lifetime;

  if (!eligible.authorized_placement || cores_[core].limit_ == 0)
    return status::ineligible;

  auto const &charge = item.plan_.charge;

  for (std::size_t dim = 0; dim < charge.size(); ++dim) {
    if (charge[dim] > max_segment_[dim])
      return status::oversized;
  }

  return status::committed;
}

auto ledger::assess(segment const &item, std::size_t core, accounting_time time,
                    eligibility eligible, bool prefer_core,
                    std::optional<grants::token> grant) noexcept -> decision {
  auto const checked = validate_assessment(item, core, eligible);
  if (checked != status::committed)
    return {checked};

  auto const now = time.read();
  if (now < last_)
    return {status::stale_time};

  return assess_at(item, core, now, prefer_core, true, grant);
}

auto ledger::assess_at(segment const &item, std::size_t core, tick now,
                       bool prefer_core, bool prepare,
                       std::optional<grants::token> grant) noexcept
    -> decision {
  if (item.plan_.deadline && now >= *item.plan_.deadline)
    return {status::expired};
  if (prepare)
    advance(now);

  auto const &charge = item.plan_.charge;
  auto const cls = static_cast<std::size_t>(item.plan_.service);

  auto result = decision{status::committed};

  if (grant) {
    auto const *holder = grant_slot(*grant);
    if (holder == nullptr || !holder->live_ || holder->recalled_ ||
        core != grant->core() || holder->service_ != item.plan_.service ||
        !covers(holder->usable_, charge))
      return {status::invalid_request};
  } else {
    result = check_budget(cls, charge, now);
  }

  if (result.status == status::committed) {
    if (prefer_core && cores_[core].active_ >= cores_[core].limit_)
      return {status::core_permits};

    if (active_ >= limit_)
      result = {status::global_permits};
    else if (cores_[core].active_ >= cores_[core].limit_)
      result = {status::core_permits};
  }

  return result;
}

ledger::assessment_session::assessment_session(ledger &owner,
                                               accounting_time time) noexcept
    : owner_(owner), gate_{owner.gate_},
      now_(gate_.acquired ? owner.advance_locked(time)
                          : std::unexpected(error::contended)) {}

auto ledger::assessment_session::available(std::size_t core) const noexcept
    -> std::expected<availability, error> {
  if (!now_)
    return std::unexpected(now_.error());

  return owner_.available_locked(core);
}

auto ledger::assessment_session::project_traffic(
    traffic_projection &result) const noexcept -> std::expected<void, error> {
  if (!now_)
    return std::unexpected(now_.error());

  owner_.project_traffic_locked(result.balances_, *now_);
  if (owner_.live_grants_ == 0)
    result.allowances_.reset();
  else
    owner_.project_grants_locked(result.allowances_.emplace());

  return {};
}

auto ledger::assessment_session::project_traffic(
    traffic_projection_view &result,
    std::optional<projected_grants> *scratch) const noexcept
    -> std::expected<void, error> {
  result.release_grants();

  if (!now_)
    return std::unexpected(now_.error());

  if (!scratch && owner_.live_grants_ != 0)
    return std::unexpected(error::invalid_request);

  owner_.project_traffic_locked(result.balances_, *now_);
  if (scratch) {
    if (owner_.live_grants_ == 0) {
      scratch->reset();
    } else {
      auto &grants = scratch->emplace();

      owner_.project_grants_locked(grants);

      result.allowances_ = &grants;
    }
  }

  return {};
}

auto ledger::assessment_session::assess(segment const &item, std::size_t core,
                                        eligibility eligible) const noexcept
    -> decision {
  if (!now_) {
    if (now_.error() == error::contended)
      return {status::contended};

    return {now_.error() == error::stale_time ? status::stale_time
                                              : status::invalid_request};
  }

  auto const checked = owner_.validate_assessment(item, core, eligible);
  if (checked != status::committed)
    return {checked};

  return owner_.assess_at(item, core, *now_, true, false, {});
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
                        eligibility eligible,
                        std::optional<grants::token> grant,
                        stop_check stop) noexcept -> decision {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return {status::contended};

  auto const result = assess(item, core, time, eligible, false, grant);
  if (result.status != status::committed && result.status != status::refill &&
      result.status != status::zero_rate &&
      result.status != status::clock_range &&
      result.status != status::grant_return &&
      result.status != status::global_permits &&
      result.status != status::core_permits)
    return result;

  if (!item.work_.try_authorize_segment())
    return {status::sealed};

  if (result.status != status::committed)
    return result;

  if (stop.stopping())
    return {status::sealed};

  auto const &charge = item.plan_.charge;
  auto &service = classes_[static_cast<std::size_t>(item.plan_.service)];

  auto *holder = grant ? grant_slot(*grant) : nullptr;

  for (std::size_t dim = 0; dim < charge.size(); ++dim) {
    if (policy_.mode == mode::observe) {
      root_.observed[dim] +=
          std::min(charge[dim], max_quantity - root_.observed[dim]);
      service.observed[dim] +=
          std::min(charge[dim], max_quantity - service.observed[dim]);
    } else {
      auto const cost = charge[dim] * credit_per_unit;
      if (holder != nullptr) {
        holder->usable_[dim] -= cost;
        holder->unreported_[dim] += cost;
      } else {
        root_.balance[dim] -= cost;
        service.balance[dim] -= cost;
      }
    }
  }

  ++active_;
  ++cores_[core].active_;
  item.core_ = core;
  item.phase_ = segment::phase::active;

  return result;
}

auto ledger::try_set_core_limit(std::size_t core, std::uint32_t limit) noexcept
    -> std::expected<void, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  if (limit_ == 0)
    return std::unexpected(error::unconfigured);
  if (core >= cores_.size() || limit == 0 || limit > limit_ ||
      cores_[core].limit_ == 0)
    return std::unexpected(error::invalid_request);

  cores_[core].limit_ = limit;

  return {};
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

  return snapshot{
      root_,   classes_,
      active_, cores_[core].active_,
      policy_, pending_ ? std::optional{pending_->target} : std::nullopt};
}

auto ledger::try_inspect() noexcept -> std::expected<account_usage, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  if (limit_ == 0)
    return std::unexpected(error::unconfigured);

  return account_usage{root_.balance, root_.observed, active_};
}

auto ledger::try_available(std::size_t core) noexcept
    -> std::expected<availability, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  return available_locked(core);
}

auto ledger::available_locked(std::size_t core) const noexcept
    -> std::expected<availability, error> {
  if (limit_ == 0)
    return std::unexpected(error::unconfigured);

  if (core >= cores_.size())
    return std::unexpected(error::invalid_request);

  auto const &state = cores_[core];

  return availability{limit_ - active_, state.limit_ > state.active_
                                            ? state.limit_ - state.active_
                                            : 0U};
}

auto ledger::advance_locked(accounting_time time) noexcept
    -> std::expected<tick, error> {
  if (limit_ == 0)
    return std::unexpected(error::unconfigured);

  auto const now = time.read();
  if (now < last_)
    return std::unexpected(error::stale_time);

  advance(now);

  return now;
}

auto ledger::try_advance(accounting_time time) noexcept
    -> std::expected<tick, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  return advance_locked(time);
}

auto ledger::try_project_traffic(accounting_time time) noexcept
    -> std::expected<traffic_projection, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  auto const now = advance_locked(time);
  if (!now)
    return std::unexpected(now.error());

  std::expected<traffic_projection, error> result{std::in_place};

  project_traffic_locked(result->balances_, *now);
  if (live_grants_ != 0)
    project_grants_locked(result->allowances_.emplace());

  return result;
}

void ledger::project_traffic_locked(projected_balances &result,
                                    tick now) const noexcept {
  if (policy_.mode == mode::observe && !pending_) {
    result.policy_.mode = mode::observe;
    result.pending_envelope_.reset();

    return;
  }

  result.policy_ = policy_;
  result.pending_envelope_ =
      pending_ ? std::optional{pending_->envelope} : std::nullopt;
  result.now_ = now;
  result.root_ = root_.balance;

  for (std::size_t cls = 0; cls != class_count; ++cls)
    result.classes_[cls] = classes_[cls].balance;
}

void ledger::project_grants_locked(projected_grants &view) const noexcept {
  view.owner = this;
  view.usable_holders = usable_holders_;
  view.root_outstanding = root_.outstanding;

  for (std::size_t cls = 0; cls != class_count; ++cls)
    view.outstanding[cls] = classes_[cls].outstanding;

  usable_holders_.each([&](std::size_t core) {
    auto const &holder = grants_.holders[core];
    view.holders[core] = {holder.generation_, holder.service_, holder.usable_};
  });
}

} // namespace sched_flow::cpu::admission

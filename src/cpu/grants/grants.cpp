#include "ledger.hpp"

#include <algorithm>
#include <limits>

namespace sched_flow::cpu::admission {
namespace {

bool nonzero(traffic const &value) noexcept {
  return std::ranges::any_of(value, [](quantity dim) { return dim != 0; });
}

} // namespace

auto ledger::grant_slot(grants::token grant) noexcept -> grants::slot * {
  if (grant.owner_ != this || grant.core() >= grants_.holders.size())
    return nullptr;

  auto &slot = grants_.holders[grant.core()];

  return slot.generation_ == grant.slot_.generation ? &slot : nullptr;
}

auto ledger::try_issue_grant(std::size_t core, service_class service,
                             traffic const &amount,
                             accounting_time time) noexcept
    -> std::expected<grants::token, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  if (limit_ == 0)
    return std::unexpected(error::unconfigured);

  auto const cls = static_cast<std::size_t>(service);
  if (core >= grants_.holders.size() || cores_[core].limit_ == 0 ||
      cls >= class_count || !nonzero(amount))
    return std::unexpected(error::invalid_request);

  auto &holder = grants_.holders[core];

  if (pending_ || policy_.mode != mode::fixed)
    return std::unexpected(error::grant_blocked);

  if (holder.live_)
    return std::unexpected(error::grant_busy);

  if (holder.generation_ == std::numeric_limits<quantity>::max())
    return std::unexpected(error::overflow);

  auto const now = time.read();
  if (now < last_)
    return std::unexpected(error::stale_time);

  advance(now);
  auto &account = classes_[cls];

  traffic issued{};

  for (std::size_t dim = 0; dim != amount.size(); ++dim) {
    if (amount[dim] == 0)
      continue;
    if (amount[dim] > std::numeric_limits<quantity>::max() / credit_per_unit)
      return std::unexpected(error::overflow);

    auto const cap = grants_.maximum_outstanding[dim] * credit_per_unit;
    auto const available = std::min(root_.balance[dim], account.balance[dim]);
    auto const reserve = grants_.reserve[dim] * credit_per_unit;

    issued[dim] = amount[dim] * credit_per_unit;
    if (available < reserve || issued[dim] > available - reserve ||
        root_.outstanding[dim] > cap ||
        issued[dim] > cap - root_.outstanding[dim])
      return std::unexpected(error::grant_blocked);
  }

  for (std::size_t dim = 0; dim != issued.size(); ++dim) {
    root_.balance[dim] -= issued[dim];
    root_.outstanding[dim] += issued[dim];
    account.balance[dim] -= issued[dim];
    account.outstanding[dim] += issued[dim];
  }

  ++holder.generation_;
  holder.acknowledged_ = 0;
  holder.usable_ = issued;
  holder.service_ = service;
  holder.live_ = true;
  holder.recalled_ = false;

  usable_holders_.insert(core);

  ++live_grants_;

  return grants::token{this, {.core = core, .generation = holder.generation_}};
}

void ledger::recall_all() noexcept {
  usable_holders_.each(
      [&](std::size_t core) { grants_.holders[core].recalled_ = true; });
  usable_holders_ = {};
}

auto ledger::try_recall_grants() noexcept -> std::expected<void, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  if (limit_ == 0)
    return std::unexpected(error::unconfigured);

  recall_all();

  return {};
}

auto ledger::try_recall_conflicting(plan const &item) noexcept
    -> std::expected<bool, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  if (limit_ == 0)
    return std::unexpected(error::unconfigured);

  bool changed = false;
  usable_holders_.each([&](std::size_t core) {
    auto &holder = grants_.holders[core];

    if (holder.service_ != item.service)
      return;

    for (std::size_t dim = 0; dim != item.charge.size(); ++dim) {
      if (item.charge[dim] != 0 &&
          (holder.usable_[dim] != 0 || holder.unreported_[dim] != 0)) {
        holder.recalled_ = true;

        usable_holders_.erase(core);

        changed = true;

        break;
      }
    }
  });

  return changed;
}

auto ledger::try_recalled_grant(std::size_t core) noexcept
    -> std::expected<std::optional<grants::token>, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  if (core >= grants_.holders.size())
    return std::unexpected(error::invalid_request);

  auto const &holder = grants_.holders[core];

  if (!holder.live_ || !holder.recalled_)
    return std::optional<grants::token>{};

  return grants::token{this, {.core = core, .generation = holder.generation_}};
}

auto ledger::try_prepare_grant_report(grants::token grant,
                                      bool release) noexcept
    -> std::expected<grants::report, error> {
  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return std::unexpected(error::contended);

  auto *holder = grant_slot(grant);
  if (holder == nullptr || !holder->live_)
    return std::unexpected(error::invalid_request);
  if (holder->pending_) {
    if (holder->pending_->release != release)
      return std::unexpected(error::grant_busy);

    return *holder->pending_;
  }
  if (!release && !nonzero(holder->unreported_))
    return std::unexpected(error::no_report);
  // Every interim sequence consumes at least one indivisible modeled unit
  // from a finite grant of at most four times UINT64_MAX / credit_per_unit.
  // No issuance can generate enough reports to exhaust this sequence space.
  if (release) {
    holder->recalled_ = true;

    usable_holders_.erase(grant.core());
  }

  return holder->pending_.emplace(
      grants::report{grant, holder->acknowledged_ + 1, holder->unreported_,
                     release ? holder->usable_ : traffic{}, release});
}

auto ledger::try_settle_grant(grants::report const &report,
                              accounting_time time) noexcept
    -> grants::settlement {
  using enum grants::settlement;

  gate_attempt const attempt{gate_};

  if (!attempt.acquired)
    return contended;

  auto *holder = grant_slot(report.grant);
  if (holder == nullptr || report.sequence == 0)
    return invalid;
  if (report.sequence <= holder->acknowledged_)
    return duplicate;
  if (holder->pending_ != report)
    return invalid;

  auto const now = time.read();
  if (now < last_)
    return stale_time;

  auto const cls = static_cast<std::size_t>(holder->service_);
  auto &account = classes_[cls];

  for (std::size_t dim = 0; dim != report.spent.size(); ++dim) {
    auto const outstanding =
        std::min(root_.outstanding[dim], account.outstanding[dim]);
    if (report.spent[dim] > holder->unreported_[dim] ||
        report.spent[dim] > outstanding ||
        report.unused[dim] > outstanding - report.spent[dim])
      return invalid;
  }

  // Both balances must refill with the old outstanding allowance still held.
  advance(now);
  auto const &envelope = effective_policy();

  auto const settle = [&](bucket_snapshot &bucket,
                          bucket_policy const &policy) {
    for (std::size_t dim = 0; dim != report.spent.size(); ++dim) {
      bucket.outstanding[dim] -= report.spent[dim];
      bucket.outstanding[dim] -= report.unused[dim];
      auto const cap = policy.burst[dim] * credit_per_unit;
      auto const obligations = bucket.outstanding[dim];
      auto const headroom = cap > obligations ? cap - obligations : 0;
      bucket.balance[dim] +=
          std::min(report.unused[dim], headroom - bucket.balance[dim]);
    }
  };
  // The exact prepared packet guarantees both charges are disjoint parts of
  // this holder's outstanding credit, and both accounts contain that credit.
  settle(root_, envelope.root);
  settle(account, envelope.classes[cls]);

  if (pending_)
    clamp_classes();

  for (std::size_t dim = 0; dim != report.spent.size(); ++dim)
    holder->unreported_[dim] -= report.spent[dim];

  holder->acknowledged_ = report.sequence;

  holder->pending_.reset();
  if (report.release) {
    holder->usable_ = {};
    holder->live_ = false;

    --live_grants_;
    if (pending_ && live_grants_ == 0) {
      auto const target = pending_->target;
      clamp_to(target);
      policy_ = target;

      pending_.reset();
    }
  }

  return applied;
}

} // namespace sched_flow::cpu::admission

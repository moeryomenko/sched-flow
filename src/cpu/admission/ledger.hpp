#pragma once

#include "../grants/grants.hpp"
#include "operation_control.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

namespace sched_flow::cpu::admission {

// Private CPU admission contract. See README.md for storage and ordering.
enum class mode : std::uint8_t { fixed, observe };

struct bucket_policy {
  traffic rate;
  traffic burst;
  bool operator==(bucket_policy const &) const noexcept = default;
};

struct configuration_policy {
  admission::mode mode;
  bucket_policy root;
  std::array<bucket_policy, class_count> classes;
  bool operator==(configuration_policy const &) const noexcept = default;
};

struct plan {
  service_class service;
  traffic charge;
  std::optional<tick> deadline;
};

struct eligibility {
  bool dependencies_ready;
  bool lifetime_reserved;
  bool authorized_placement;
};

struct stop_check {
  // Internal, bounded observation only. The final sample orders external stop
  // against the charge after all other commit checks succeed.
  void const *context{};
  bool (*requested)(void const *) noexcept {};

  [[nodiscard]] bool stopping() const noexcept {
    return requested && requested(context);
  }
};

// Runtime clock readers are trusted, bounded provider primitives. An explicit
// logical timestamp is supported for caller-driven clocks and deterministic
// tests.
struct accounting_time {
  using reader = tick(void const *) noexcept;

  explicit accounting_time(tick logical) noexcept : logical_(logical) {}
  accounting_time(void const *context, reader &read) noexcept
      : context_(context), read_(&read) {}

  [[nodiscard]] auto read() const noexcept -> tick {
    return read_ == nullptr ? logical_ : read_(context_);
  }

private:
  void const *context_{};
  reader *read_{};
  tick logical_{};
};

enum class error : std::uint8_t {
  invalid_configuration,
  overflow,
  invalid_request,
  unconfigured,
  contended,
  stale_time,
  drain_required,
  grant_blocked,
  grant_busy,
  no_report,
};

enum class status : std::uint8_t {
  committed,
  settled,
  contended,
  inactive,
  invalid_request,
  sealed,
  stale_time,
  expired,
  dependency,
  lifetime,
  ineligible,
  oversized,
  global_permits,
  core_permits,
  zero_rate,
  clock_range,
  refill,
  grant_return,
};

struct decision {
  admission::status status;
  tick retry_at{};
  bool operator==(decision const &) const noexcept = default;
};

struct grant_holder_set {
  static constexpr std::size_t word_bits = 64;

  void insert(std::size_t core) noexcept {
    words[core / word_bits] |= std::uint64_t{1} << (core % word_bits);
  }
  void erase(std::size_t core) noexcept {
    words[core / word_bits] &= ~(std::uint64_t{1} << (core % word_bits));
  }
  [[nodiscard]] bool contains(std::size_t core) const noexcept {
    return core < grants::max_holders &&
           (words[core / word_bits] & (std::uint64_t{1} << (core % word_bits)));
  }

  template <typename Visit> void each(Visit visit) const noexcept {
    for (std::size_t index = 0; index != words.size(); ++index)
      for (auto bits = words[index]; bits != 0; bits &= bits - 1)
        visit(index * word_bits + std::countr_zero(bits));
  }

  std::array<std::uint64_t, (grants::max_holders + word_bits - 1) / word_bits>
      words{};
};

struct projected_grants {
  struct grant_view {
    quantity generation;
    service_class service;
    traffic usable;
  };

  // Only entries in usable_holders have initialized storage. Neither a
  // speculative copy nor a lookup can read another entry.
  projected_grants() noexcept {}
  projected_grants(projected_grants const &other) noexcept;
  auto operator=(projected_grants const &other) noexcept -> projected_grants &;

  ledger const *owner{};
  grant_holder_set usable_holders{};
  std::array<grant_view, grants::max_holders> holders;
  traffic root_outstanding{};
  std::array<traffic, class_count> outstanding{};
};

class projected_balances {
public:
  [[nodiscard]] auto assess(plan const &item,
                            std::optional<grants::token> grant,
                            projected_grants const *allowances) const noexcept
      -> decision;
  [[nodiscard]] bool try_spend(plan const &item,
                               std::optional<grants::token> grant,
                               projected_grants *allowances) noexcept;
  [[nodiscard]] static bool
  grant_funds(plan const &item, grants::token grant,
              projected_grants const *allowances) noexcept;

private:
  friend class ledger;

  configuration_policy policy_{};
  std::optional<configuration_policy> pending_envelope_;
  traffic root_{};
  std::array<traffic, class_count> classes_{};
  tick now_{};
};

// An owning copy at one accounting timestamp.
class traffic_projection {
public:
  traffic_projection() noexcept : allowances_(std::nullopt) {}

  [[nodiscard]] auto
  assess(plan const &item,
         std::optional<grants::token> grant = {}) const noexcept -> decision {
    return balances_.assess(item, grant, allowances());
  }
  [[nodiscard]] bool
  try_spend(plan const &item,
            std::optional<grants::token> grant = {}) noexcept {
    return balances_.try_spend(item, grant,
                               allowances_ ? &*allowances_ : nullptr);
  }
  [[nodiscard]] bool grant_funds(plan const &item,
                                 grants::token grant) const noexcept {
    return balances_.grant_funds(item, grant, allowances());
  }

private:
  friend class ledger;
  [[nodiscard]] auto allowances() const noexcept -> projected_grants const * {
    return allowances_ ? &*allowances_ : nullptr;
  }

  projected_balances balances_;
  std::optional<projected_grants> allowances_;
};

// The fabric lends exclusive scratch for grants until routing finishes.
class traffic_projection_view {
public:
  traffic_projection_view() = default;
  traffic_projection_view(traffic_projection_view const &) = delete;
  auto operator=(traffic_projection_view const &)
      -> traffic_projection_view & = delete;

  [[nodiscard]] auto
  assess(plan const &item,
         std::optional<grants::token> grant = {}) const noexcept -> decision {
    return balances_.assess(item, grant, allowances_);
  }
  [[nodiscard]] bool
  try_spend(plan const &item,
            std::optional<grants::token> grant = {}) noexcept {
    return balances_.try_spend(item, grant, allowances_);
  }
  [[nodiscard]] bool grant_funds(plan const &item,
                                 grants::token grant) const noexcept {
    return balances_.grant_funds(item, grant, allowances_);
  }
  void release_grants() noexcept { allowances_ = nullptr; }

private:
  friend class ledger;
  projected_balances balances_;
  projected_grants *allowances_{};
};

struct bucket_snapshot {
  traffic balance;
  traffic observed;
  traffic outstanding{};
  bool operator==(bucket_snapshot const &) const noexcept = default;
};

struct snapshot {
  bucket_snapshot root;
  std::array<bucket_snapshot, class_count> classes;
  std::uint32_t active;
  std::uint32_t core_active;
  configuration_policy policy;
  std::optional<configuration_policy> pending{};
  bool operator==(snapshot const &) const noexcept = default;
};

[[nodiscard]] auto round_charge(quantity amount, quantity unit) noexcept
    -> std::expected<quantity, error>;
[[nodiscard]] auto to_tick(std::chrono::nanoseconds elapsed) noexcept
    -> std::expected<tick, error>;

class core_state {
public:
  core_state() noexcept : core_state(1) {}
  explicit core_state(std::uint32_t limit) noexcept : limit_(limit) {}
  core_state(core_state const &) = delete;
  auto operator=(core_state const &) -> core_state & = delete;
  [[nodiscard]] auto limit() const noexcept -> std::uint32_t { return limit_; }

private:
  friend class ledger;
  std::uint32_t limit_;
  std::uint32_t active_{};
};

class segment {
public:
  segment(ledger &owner, control::operation_control::work_ref work,
          plan chosen) noexcept;
  ~segment();
  segment(segment const &) = delete;
  auto operator=(segment const &) -> segment & = delete;

private:
  friend class ledger;
  enum class phase : std::uint8_t { queued, active, settled };

  ledger const &owner_;
  control::operation_control::work_ref const work_;
  plan const plan_;
  std::size_t core_{};
  phase phase_{phase::queued};
};

class ledger {
  struct gate_attempt {
    std::atomic_flag &gate;
    bool acquired{!gate.test_and_set(std::memory_order_acquire)};
    ~gate_attempt() {
      if (acquired)
        gate.clear(std::memory_order_release);
    }
  };

public:
  struct availability {
    std::uint32_t global;
    std::uint32_t core;
  };

  // Fabric-only inspection. The fabric holds its exclusion gate throughout
  // the session. All returned state is advisory and independent of the gate.
  class assessment_session {
  public:
    assessment_session(ledger &owner, accounting_time time) noexcept;
    assessment_session(assessment_session const &) = delete;
    auto operator=(assessment_session const &) -> assessment_session & = delete;

    [[nodiscard]] auto available(std::size_t core) const noexcept
        -> std::expected<availability, error>;
    [[nodiscard]] auto
    project_traffic(traffic_projection &result) const noexcept
        -> std::expected<void, error>;
    [[nodiscard]] auto
    project_traffic(traffic_projection_view &result,
                    std::optional<projected_grants> *scratch) const noexcept
        -> std::expected<void, error>;
    [[nodiscard]] auto assess(segment const &item, std::size_t core,
                              eligibility eligible) const noexcept -> decision;

  private:
    ledger &owner_;
    gate_attempt gate_;
    std::expected<tick, error> now_;
  };

  ledger() = default;
  ~ledger();
  ledger(ledger const &) = delete;
  auto operator=(ledger const &) -> ledger & = delete;

  [[nodiscard]] auto configure(configuration_policy const &policy,
                               traffic max_segment, std::uint32_t global_limit,
                               std::span<core_state> cores, tick now,
                               grants::profile grants = {}) noexcept
      -> std::expected<void, error>;
  [[nodiscard]] auto try_reconfigure(configuration_policy const &policy,
                                     accounting_time time) noexcept
      -> std::expected<void, error>;
  [[nodiscard]] auto try_commit(segment &item, std::size_t core,
                                accounting_time time, eligibility eligible,
                                std::optional<grants::token> grant = {},
                                stop_check stop = {}) noexcept -> decision;
  [[nodiscard]] auto try_assess(segment const &item, std::size_t core,
                                accounting_time time,
                                eligibility eligible) noexcept -> decision;
  // Existing owners retain their permits when the limit is reduced.
  [[nodiscard]] auto try_set_core_limit(std::size_t core,
                                        std::uint32_t limit) noexcept
      -> std::expected<void, error>;
  [[nodiscard]] auto try_settle(segment &item) noexcept -> status;
  [[nodiscard]] auto try_snapshot(accounting_time time,
                                  std::size_t core) noexcept
      -> std::expected<snapshot, error>;
  struct account_usage {
    traffic root_balance;
    traffic observed;
    std::uint32_t active;
  };
  [[nodiscard]] auto try_inspect() noexcept
      -> std::expected<account_usage, error>;
  [[nodiscard]] auto try_available(std::size_t core) noexcept
      -> std::expected<availability, error>;
  // Refill through this time without materializing a traffic projection.
  [[nodiscard]] auto try_advance(accounting_time time) noexcept
      -> std::expected<tick, error>;
  [[nodiscard]] auto try_project_traffic(accounting_time time) noexcept
      -> std::expected<traffic_projection, error>;

  [[nodiscard]] auto try_issue_grant(std::size_t core, service_class service,
                                     traffic const &amount,
                                     accounting_time time) noexcept
      -> std::expected<grants::token, error>;
  [[nodiscard]] auto try_recall_grants() noexcept -> std::expected<void, error>;
  [[nodiscard]] auto try_recall_conflicting(plan const &item) noexcept
      -> std::expected<bool, error>;
  [[nodiscard]] auto try_recalled_grant(std::size_t core) noexcept
      -> std::expected<std::optional<grants::token>, error>;
  [[nodiscard]] auto try_prepare_grant_report(grants::token grant,
                                              bool release) noexcept
      -> std::expected<grants::report, error>;
  [[nodiscard]] auto try_settle_grant(grants::report const &report,
                                      accounting_time time) noexcept
      -> grants::settlement;

private:
  struct transition {
    configuration_policy target;
    configuration_policy envelope;
  };
  [[nodiscard]] auto effective_policy() const noexcept
      -> configuration_policy const &;
  void clamp_classes() noexcept;
  void clamp_to(configuration_policy const &policy) noexcept;
  void recall_all() noexcept;
  [[nodiscard]] auto grant_slot(grants::token grant) noexcept -> grants::slot *;
  void advance(tick now) noexcept;
  [[nodiscard]] auto advance_locked(accounting_time time) noexcept
      -> std::expected<tick, error>;
  [[nodiscard]] auto available_locked(std::size_t core) const noexcept
      -> std::expected<availability, error>;
  void project_traffic_locked(projected_balances &result,
                              tick now) const noexcept;
  void project_grants_locked(projected_grants &result) const noexcept;
  [[nodiscard]] auto validate_assessment(segment const &item, std::size_t core,
                                         eligibility eligible) const noexcept
      -> status;
  [[nodiscard]] auto assess_at(segment const &item, std::size_t core, tick now,
                               bool prefer_core, bool prepare,
                               std::optional<grants::token> grant) noexcept
      -> decision;
  [[nodiscard]] auto assess(segment const &item, std::size_t core,
                            accounting_time time, eligibility eligible,
                            bool prefer_core,
                            std::optional<grants::token> grant = {}) noexcept
      -> decision;
  [[nodiscard]] auto check_budget(std::size_t cls, traffic const &charge,
                                  tick now) const noexcept -> decision;

  std::atomic_flag gate_{};
  configuration_policy policy_{};
  std::optional<transition> pending_;
  bucket_snapshot root_{};
  std::array<bucket_snapshot, class_count> classes_{};
  std::span<core_state> cores_;
  traffic max_segment_{};
  tick last_{};
  std::uint32_t limit_{};
  std::uint32_t active_{};
  grants::profile grants_{};
  grant_holder_set usable_holders_{};
  std::size_t live_grants_{};
};

} // namespace sched_flow::cpu::admission

#pragma once

#include "operation_control.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

namespace sched_flow::cpu::admission {

// Private CPU admission contract. See README.md for storage and ordering.
using quantity = std::uint64_t;
using tick = std::chrono::duration<quantity, std::nano>;
using traffic = std::array<quantity, 4>;
inline constexpr quantity credit_per_unit = 1'000'000'000;

enum class service_class : std::uint8_t {
  critical,
  interactive,
  normal,
  bulk,
  background,
  rescue,
};
inline constexpr std::size_t class_count = 6;

enum class mode : std::uint8_t { fixed, observe };

struct bucket_policy {
  traffic rate;
  traffic burst;
};

struct configuration_policy {
  admission::mode mode;
  bucket_policy root;
  std::array<bucket_policy, class_count> classes;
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
};

struct decision {
  admission::status status;
  tick retry_at{};
  bool operator==(decision const &) const noexcept = default;
};

// A copy at one accounting timestamp. Spending here never changes the ledger.
class traffic_projection {
public:
  [[nodiscard]] auto assess(plan const &item) const noexcept -> decision;
  [[nodiscard]] bool try_spend(plan const &item) noexcept;

private:
  friend class ledger;
  configuration_policy policy_{};
  traffic root_{};
  std::array<traffic, class_count> classes_{};
  tick now_{};
};

struct bucket_snapshot {
  traffic balance;
  traffic observed;
  bool operator==(bucket_snapshot const &) const noexcept = default;
};

struct snapshot {
  bucket_snapshot root;
  std::array<bucket_snapshot, class_count> classes;
  std::uint32_t active;
  std::uint32_t core_active;
  bool operator==(snapshot const &) const noexcept = default;
};

[[nodiscard]] auto round_charge(quantity amount, quantity unit) noexcept
    -> std::expected<quantity, error>;
[[nodiscard]] auto to_tick(std::chrono::nanoseconds elapsed) noexcept
    -> std::expected<tick, error>;

class ledger;

class core_state {
public:
  core_state() noexcept : core_state(1) {}
  explicit core_state(std::uint32_t limit) noexcept : limit_(limit) {}
  core_state(core_state const &) = delete;
  auto operator=(core_state const &) -> core_state & = delete;
  [[nodiscard]] auto limit() const noexcept -> std::uint32_t { return limit_; }

private:
  friend class ledger;
  std::uint32_t const limit_;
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
public:
  struct availability {
    std::uint32_t global;
    std::uint32_t core;
  };

  ledger() = default;
  ~ledger();
  ledger(ledger const &) = delete;
  auto operator=(ledger const &) -> ledger & = delete;

  [[nodiscard]] auto configure(configuration_policy const &policy,
                               traffic max_segment, std::uint32_t global_limit,
                               std::span<core_state> cores, tick now) noexcept
      -> std::expected<void, error>;
  [[nodiscard]] auto try_reconfigure(configuration_policy const &policy,
                                     accounting_time time) noexcept
      -> std::expected<void, error>;
  [[nodiscard]] auto try_commit(segment &item, std::size_t core,
                                accounting_time time,
                                eligibility eligible) noexcept -> decision;
  [[nodiscard]] auto try_assess(segment const &item, std::size_t core,
                                accounting_time time,
                                eligibility eligible) noexcept -> decision;
  [[nodiscard]] auto try_settle(segment &item) noexcept -> status;
  [[nodiscard]] auto try_snapshot(accounting_time time,
                                  std::size_t core) noexcept
      -> std::expected<snapshot, error>;
  [[nodiscard]] auto try_available(std::size_t core) noexcept
      -> std::expected<availability, error>;
  [[nodiscard]] auto try_project_traffic(accounting_time time) noexcept
      -> std::expected<traffic_projection, error>;

private:
  void advance(tick now) noexcept;
  [[nodiscard]] auto assess(segment const &item, std::size_t core,
                            accounting_time time, eligibility eligible,
                            bool prefer_core) noexcept -> decision;
  [[nodiscard]] auto check_budget(std::size_t cls, traffic const &charge,
                                  tick now) const noexcept -> decision;

  std::atomic_flag gate_{};
  configuration_policy policy_{};
  bucket_snapshot root_{};
  std::array<bucket_snapshot, class_count> classes_{};
  std::span<core_state> cores_;
  traffic max_segment_{};
  tick last_{};
  std::uint32_t limit_{};
  std::uint32_t active_{};
};

} // namespace sched_flow::cpu::admission

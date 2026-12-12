#pragma once

#include "../admission/traffic.hpp"

#include <optional>
#include <span>

namespace sched_flow::cpu::admission {
class projected_balances;
}

namespace sched_flow::cpu::grants {

inline constexpr std::size_t max_holders = 256;

class token {
public:
  [[nodiscard]] auto core() const noexcept -> std::size_t { return slot_.core; }
  bool operator==(token const &) const noexcept = default;

private:
  friend class admission::ledger;
  friend class admission::projected_balances;
  struct identity {
    std::size_t core;
    admission::quantity generation;
    bool operator==(identity const &) const noexcept = default;
  };
  token(admission::ledger const *owner, identity slot) noexcept
      : owner_(owner), slot_(slot) {}

  admission::ledger const *owner_;
  identity slot_;
};

struct report {
  token grant;
  admission::quantity sequence;
  admission::traffic spent;
  admission::traffic unused;
  bool release;
  bool operator==(report const &) const noexcept = default;
};

enum class settlement : std::uint8_t {
  applied,
  duplicate,
  invalid,
  stale_time,
  contended,
};

class slot {
public:
  slot() = default;
  slot(slot const &) = delete;
  auto operator=(slot const &) -> slot & = delete;

private:
  friend class admission::ledger;
  admission::quantity generation_{};
  admission::quantity acknowledged_{};
  admission::traffic usable_{};
  admission::traffic unreported_{};
  std::optional<report> pending_;
  admission::service_class service_{};
  bool live_{};
  bool recalled_{};
};

struct profile {
  std::span<slot> holders{};
  admission::traffic reserve{};
  admission::traffic maximum_outstanding{};
};

} // namespace sched_flow::cpu::grants

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace sched_flow::memory::detail {

struct credit_owner_id {
  std::size_t slot;
  std::uint64_t generation;
};

struct credit_ticket {
  credit_owner_id owner;
  std::uint64_t sequence;
};

struct credit_snapshot {
  std::size_t committed;
  std::size_t cached;
  std::size_t reserved;
  std::optional<std::size_t> shrink_target;
};

class credit_owner_storage {
  friend class credit_ledger;

  std::uint64_t generation_{};
  bool active_{};
  std::size_t committed_{};
  std::size_t cached_{};
  std::size_t reserved_{};
  std::uint64_t reservation_{};
  bool publishable_{};
  std::size_t shrink_target_{};
  std::uint64_t shrink_{};
};

// Synchronized reference protocol. The caller serializes access and provides
// fresh owner slots for the lifetime of the ledger. An exclusive owner can
// consume locally and later return the corresponding charge: until then the
// ledger conservatively counts those bytes as cached. Never return credit
// before the associated cache entries have become unavailable.
class credit_ledger {
public:
  explicit credit_ledger(std::span<credit_owner_storage> owners,
                         std::size_t budget) noexcept;
  credit_ledger(credit_ledger const &) = delete;
  credit_ledger &operator=(credit_ledger const &) = delete;

  std::optional<credit_owner_id> attach(std::size_t slot) noexcept;
  bool detach(credit_owner_id owner) noexcept;
  bool finish_drained_owner(credit_owner_id owner) noexcept;
  bool grow(credit_owner_id owner, std::size_t grant) noexcept;
  void set_budget(std::size_t budget) noexcept;
  std::size_t committed() const noexcept { return committed_; }
  std::size_t debt() const noexcept;
  std::optional<credit_snapshot> snapshot(credit_owner_id owner) const noexcept;

  // An owner can have one reservation in flight. Publication consumes the
  // ticket even when a cut or shrink invalidated it. Cancel also consumes it.
  std::optional<credit_ticket> reserve(credit_owner_id owner,
                                       std::size_t bytes) noexcept;
  bool publish(credit_ticket ticket) noexcept;
  bool cancel(credit_ticket ticket) noexcept;
  bool release_cached(credit_owner_id owner, std::size_t bytes) noexcept;

  // Transfer already-charged cached bytes as a single transaction. Failure
  // preserves source credit so the caller may fall back to uncached return.
  bool transfer_cached(credit_owner_id source, credit_owner_id destination,
                       std::size_t bytes) noexcept;

  // A new shrink supersedes a pending one only when strictly smaller. Old
  // committed credit remains charged until the exact ticket is acknowledged.
  std::optional<credit_ticket> request_shrink(credit_owner_id owner,
                                              std::size_t target) noexcept;
  bool acknowledge(credit_ticket ticket) noexcept;
  bool acknowledge_drained(credit_owner_id owner) noexcept;

private:
  credit_owner_storage const *find(credit_owner_id owner) const noexcept;
  credit_owner_storage *find(credit_owner_id owner) noexcept;
  std::uint64_t next_sequence() noexcept;
  bool admits(credit_owner_storage const &owner,
              std::size_t bytes) const noexcept;

  std::span<credit_owner_storage> owners_;
  std::size_t budget_;
  std::size_t committed_{};
  std::uint64_t sequence_{};
};

} // namespace sched_flow::memory::detail

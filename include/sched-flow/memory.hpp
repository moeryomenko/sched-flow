#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace sched_flow::memory {

enum class memory_error : std::uint8_t {
  invalid_configuration,
  invalid_request,
  overflow,
  short_backing,
  misaligned_backing,
  overlapping_backing,
  capacity_exhausted,
  busy_unit,
  contention,
  invalid_range,
  access_denied,
  unsupported_import,
};

enum class access_mode : std::uint8_t { read_only, read_write };

class root_account;
class unit_slot;

struct unit_identity {
  unit_slot const *owner{};
  std::uint64_t generation{};

  friend bool operator==(unit_identity const &,
                         unit_identity const &) = default;
};

struct retention_usage {
  std::size_t retained{};
  std::size_t reserved{};
  std::size_t cap{};
};

struct capacity_request {
  std::size_t bytes{};
  std::size_t alignment{1};
  std::size_t quantum{1};
};

// Both alignment and quantum must be nonzero powers of two.
[[nodiscard]] auto rounded_capacity(capacity_request request) noexcept
    -> std::expected<std::size_t, memory_error>;

class lease {
public:
  lease() noexcept = default;
  lease(lease const &other) noexcept;
  lease(lease &&other) noexcept;
  auto operator=(lease const &other) noexcept -> lease &;
  auto operator=(lease &&other) noexcept -> lease &;
  ~lease();

  [[nodiscard]] explicit operator bool() const noexcept {
    return unit_ != nullptr;
  }
  [[nodiscard]] auto identity() const noexcept -> unit_identity;
  [[nodiscard]] auto root() const noexcept -> root_account const *;
  [[nodiscard]] auto capacity() const noexcept -> std::size_t;
  [[nodiscard]] auto alignment() const noexcept -> std::size_t;
  [[nodiscard]] auto mode() const noexcept -> access_mode { return mode_; }
  [[nodiscard]] auto bytes() const noexcept -> std::span<std::byte const> {
    return range_;
  }
  [[nodiscard]] auto writable_bytes() const noexcept
      -> std::expected<std::span<std::byte>, memory_error>;
  [[nodiscard]] auto slice(std::size_t offset, std::size_t length,
                           access_mode mode) const noexcept
      -> std::expected<lease, memory_error>;
  void reset() noexcept;

private:
  friend class reservation;
  friend class root_account;

  unit_slot *unit_{};
  std::span<std::byte> range_{};
  access_mode mode_{access_mode::read_only};
};

class reservation {
public:
  reservation() noexcept = default;
  reservation(reservation &&other) noexcept;
  auto operator=(reservation &&other) noexcept -> reservation &;
  ~reservation();

  [[nodiscard]] explicit operator bool() const noexcept {
    return unit_ != nullptr;
  }
  // Empty reservations materialize to empty leases.
  [[nodiscard]] auto materialize() noexcept -> lease;
  void reset() noexcept;

private:
  friend class root_account;
  unit_slot *unit_{};
};

// A caller-owned identity record. Keep it, its root, and the backing bytes
// alive until all promises and access/reuse obligations for the slot end.
class unit_slot {
public:
  explicit unit_slot(root_account &root) noexcept : root_(root) {}
  unit_slot(unit_slot const &) = delete;
  auto operator=(unit_slot const &) -> unit_slot & = delete;

  [[nodiscard]] auto idle() const noexcept -> bool {
    return !busy_.load(std::memory_order_acquire);
  }

private:
  friend class lease;
  friend class reservation;
  friend class root_account;

  root_account &root_;
  std::atomic<bool> busy_{false};
  std::atomic<std::size_t> references_{0};
  std::uint64_t generation_{0};
  std::uint32_t charge_{0};
  std::size_t capacity_{0};
  std::size_t alignment_{0};
  std::span<std::byte> range_{};
  access_mode mode_{access_mode::read_only};
  lease source_;
};

struct reserve_request {
  unit_slot *unit{};
  std::span<std::byte> backing{};
  std::size_t bytes{};
  std::size_t alignment{1};
  access_mode mode{access_mode::read_write};
};

class root_account {
public:
  root_account() noexcept = default;

  // Configure once, before concurrent use. The cap must be a multiple of
  // quantum and fit in UINT32_MAX quanta. For typed storage, sizeof/alignof
  // of the root, slots and output reservations are the storage requirements.
  [[nodiscard]] auto configure(std::size_t cap, std::size_t quantum,
                               std::size_t max_batch) noexcept
      -> std::expected<void, memory_error>;
  [[nodiscard]] auto try_set_cap(std::size_t cap) noexcept
      -> std::expected<void, memory_error>;
  [[nodiscard]] auto try_usage() const noexcept
      -> std::expected<retention_usage, memory_error>;

  // Output has one empty reservation per request. On failure it is untouched.
  [[nodiscard]] auto try_reserve(std::span<reserve_request const> requests,
                                 std::span<reservation> output) noexcept
      -> std::expected<void, memory_error>;

  // Conservatively charge the entire foreign unit and keep its source lease.
  // Imports are one hop; same-root consumers can copy or move the lease itself.
  [[nodiscard]] auto try_import(unit_slot &destination,
                                lease const &source) noexcept
      -> std::expected<lease, memory_error>;

private:
  friend class lease;
  friend class reservation;

  mutable std::atomic_flag admission_{};
  // High 32 bits: promised quanta. Low 32 bits: retained quanta.
  std::atomic<std::uint64_t> charges_{0};
  std::size_t quantum_{0};
  std::size_t max_batch_{0};
  std::uint32_t cap_{0};
};

} // namespace sched_flow::memory

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace sched_flow::runtime_detail {
struct state;
}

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
  unsupported,
  native_failure,
  arena_closed,
  stale_generation,
};

enum class access_mode : std::uint8_t { read_only, read_write };

class root_account;
class unit_slot;
class arena;
class reclamation_domain;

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

using buffer_lease = lease;

class const_buffer_lease {
public:
  const_buffer_lease() noexcept = default;

  [[nodiscard]] static auto slice(buffer_lease const &source,
                                  std::size_t offset,
                                  std::size_t length) noexcept
      -> std::expected<const_buffer_lease, memory_error>;
  [[nodiscard]] auto slice(std::size_t offset,
                           std::size_t length) const noexcept
      -> std::expected<const_buffer_lease, memory_error> {
    return slice(lease_, offset, length);
  }
  [[nodiscard]] explicit operator bool() const noexcept {
    return static_cast<bool>(lease_);
  }
  [[nodiscard]] auto identity() const noexcept -> unit_identity {
    return lease_.identity();
  }
  [[nodiscard]] auto bytes() const noexcept -> std::span<std::byte const> {
    return lease_.bytes();
  }

private:
  lease lease_;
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
  friend class arena;
  friend class reclamation_domain;

  void retire() noexcept;
  root_account &root_;
  arena *arena_{};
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
  friend class arena;

  std::atomic_flag admission_{};
  // High 32 bits: promised quanta. Low 32 bits: retained quanta.
  std::atomic<std::uint64_t> charges_{0};
  std::size_t quantum_{0};
  std::size_t max_batch_{0};
  std::atomic<std::uint32_t> cap_{0};
  std::atomic<std::uint64_t> cap_sequence_{0};
};

enum class arena_state : std::uint8_t {
  reserved,
  preparing,
  ready,
  closing,
  released,
  failed,
};

enum class arena_stage : std::uint8_t {
  none,
  layout,
  mapping,
  huge_pages,
  population,
  locking,
  service,
};

enum class arena_population : std::uint8_t { none, read, write };
enum class arena_huge_pages : std::uint8_t {
  system_default,
  prefer_transparent,
  avoid_transparent,
};
enum class arena_step_status : std::uint8_t {
  not_requested,
  applied,
  unsupported,
  failed,
};

struct arena_descriptor {
  std::size_t bytes{};
  std::size_t alignment{1};
  arena_population population{arena_population::none};
  arena_huge_pages huge_pages{arena_huge_pages::system_default};
  bool lock_pages{};
  bool strict{true};
};

struct arena_layout {
  std::size_t bytes{};
  std::size_t alignment{};
};

struct arena_issue {
  arena_stage stage{};
  memory_error cause{};
  int native_status{};
};

struct arena_step_result {
  arena_step_status status{};
  int native_status{};
};

struct arena_preparation {
  std::uint64_t generation{};
  arena_layout layout{};
  arena_step_result huge_pages{};
  arena_step_result population{};
  arena_step_result locking{};
};

// Setup/maintenance hooks only. A successful map transfers the complete
// mapping to the domain. Release must undo all effects, including partial
// preparation, on that mapping. No hooks run on a lease's release path.
struct arena_backend {
  void *context{};
  std::size_t granularity{};
  std::expected<std::span<std::byte>, int> (*map)(void *,
                                                  std::size_t) noexcept {};
  arena_step_result (*prepare)(void *, std::span<std::byte>, arena_stage,
                               arena_descriptor const &) noexcept {};
  void (*release)(void *, std::span<std::byte>) noexcept {};
};

[[nodiscard]] auto native_arena_backend() noexcept
    -> std::expected<arena_backend, arena_issue>;

// Optional, bounded internal wake hint. Keep the context alive until
// detach_returns() reports true. It must not reenter maintenance or run user
// work inline.
struct arena_return_signal {
  void *context{};
  void (*notify)(void *) noexcept {};
};

// Stable caller-owned record for one independently retained reuse unit.
// The record and root outlive execution and remain live until reclamation.
class arena {
public:
  explicit arena(root_account &root) noexcept;
  arena(arena const &) = delete;
  auto operator=(arena const &) -> arena & = delete;
  ~arena();

  [[nodiscard]] auto
  requirements(arena_descriptor const &descriptor,
               arena_backend const *backend = nullptr) const noexcept
      -> std::expected<arena_layout, memory_error>;
  [[nodiscard]] auto state() const noexcept -> arena_state;
  [[nodiscard]] bool owns(lease const &value) const noexcept {
    return value.identity().owner == &slot_;
  }
  [[nodiscard]] auto
  try_reserve(std::uint64_t generation,
              access_mode mode = access_mode::read_write) noexcept
      -> std::expected<reservation, memory_error>;

  // Seal admission and online returns. Retry on the coordinating thread
  // until true before destroying the execution-side notification target.
  [[nodiscard]] auto detach_returns() noexcept -> bool;

private:
  friend class reclamation_domain;
  friend class unit_slot;

  void retire_unit() noexcept;
  [[nodiscard]] auto reclaimable() const noexcept -> bool;

  static constexpr auto closed = std::uint32_t{1} << 31U;
  static constexpr auto admitting = closed >> 1U;
  static constexpr auto publisher_mask = admitting - 1;
  unit_slot slot_;
  std::atomic<arena_state> state_{arena_state::reserved};
  std::atomic<std::uint32_t> gate_{closed};
  std::uint64_t generation_{};
  arena_descriptor descriptor_{};
  arena_return_signal signal_{};
  std::span<std::byte> backing_{};
  arena_backend backend_{};
  arena *next_{};
};

enum class reclamation_policy : std::uint8_t {
  external_maintenance,
  independent_service,
};

struct reclamation_config {
  std::size_t capacity{};
  std::size_t max_arenas{};
  reclamation_policy policy{reclamation_policy::external_maintenance};
  std::chrono::milliseconds poll_interval{1};
};

// Stable caller storage. All domain calls are setup or maintenance calls,
// never protected work. Finish explicitly before destroying the domain.
class reclamation_domain {
public:
  reclamation_domain() noexcept = default;
  reclamation_domain(reclamation_domain const &) = delete;
  auto operator=(reclamation_domain const &) -> reclamation_domain & = delete;
  ~reclamation_domain();

  [[nodiscard]] static auto service_supported() noexcept -> bool;
  [[nodiscard]] auto start(reclamation_config config) noexcept
      -> std::expected<void, arena_issue>;
  [[nodiscard]] auto prepare(arena &record, arena_descriptor const &descriptor,
                             std::span<std::byte> backing,
                             arena_return_signal signal = {}) noexcept
      -> std::expected<arena_preparation, arena_issue>;
  [[nodiscard]] auto prepare(arena &record, arena_descriptor const &descriptor,
                             arena_backend const &backend,
                             arena_return_signal signal = {}) noexcept
      -> std::expected<arena_preparation, arena_issue>;
  [[nodiscard]] auto used() const noexcept -> std::size_t;
  [[nodiscard]] auto reclaim() noexcept -> std::size_t;
  [[nodiscard]] auto finish() noexcept -> std::expected<void, arena_issue>;

private:
  [[nodiscard]] auto
  prepare_impl(arena &record, arena_descriptor const &descriptor,
               arena_backend const *backend, std::span<std::byte> backing,
               arena_return_signal signal) noexcept
      -> std::expected<arena_preparation, arena_issue>;
  friend struct sched_flow::runtime_detail::state;
  [[nodiscard]] auto
  validate_runtime_binding(root_account const &, arena const *, arena const *,
                           std::span<std::byte const> execution,
                           std::span<std::byte const> control) const noexcept
      -> std::expected<void, memory_error>;
  [[nodiscard]] auto reclaim_closed() noexcept -> std::size_t;
  [[nodiscard]] auto start_native_service() noexcept -> int;
  [[nodiscard]] auto join_native_service() noexcept -> int;
  static auto service_entry(void *domain) noexcept -> void *;

  mutable std::atomic_flag maintenance_{};
  std::atomic<bool> stop_service_{false};
  // Native handle representation is private to the implementation.
  alignas(std::max_align_t) std::byte service_handle_[sizeof(std::uintptr_t)]{};
  bool started_{};
  reclamation_config config_{};
  arena *head_{};
  std::size_t used_{};
  std::size_t count_{};
};

} // namespace sched_flow::memory

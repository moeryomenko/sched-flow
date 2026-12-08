#include <sched-flow/memory.hpp>

#if defined(SCHED_FLOW_PERF_OBS_02)
#include "diagnostic/perf.hpp"
#endif

#include <algorithm>
#include <bit>
#include <functional>
#include <limits>
#include <utility>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error The memory component must be compiled with exceptions disabled
#endif

namespace sched_flow::memory {
namespace {

constexpr auto promised = std::uint64_t{1} << 32U;
constexpr auto max_quanta = std::numeric_limits<std::uint32_t>::max();
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);

struct admission_guard {
  std::atomic_flag &flag;
  bool acquired{!flag.test_and_set(std::memory_order_acquire)};

  ~admission_guard() {
    if (acquired) {
      flag.clear(std::memory_order_release);
    }
  }
};

auto used(std::uint64_t charges) noexcept -> std::uint64_t {
  return charges / promised + (charges % promised);
}

auto overlaps(std::span<std::byte const> lhs,
              std::span<std::byte const> rhs) noexcept -> bool {
  auto const before = std::less<std::byte const *>{};

  return before(lhs.data(), rhs.data() + rhs.size()) &&
         before(rhs.data(), lhs.data() + lhs.size());
}

} // namespace

auto rounded_capacity(capacity_request request) noexcept
    -> std::expected<std::size_t, memory_error> {
  if (!std::has_single_bit(request.alignment) ||
      !std::has_single_bit(request.quantum)) {
    return std::unexpected(memory_error::invalid_request);
  }

  auto const mask = std::max(request.alignment, request.quantum) - 1;
  if (request.bytes > std::numeric_limits<std::size_t>::max() - mask) {
    return std::unexpected(memory_error::overflow);
  }

  return (request.bytes + mask) & ~mask;
}

auto root_account::configure(std::size_t cap, std::size_t quantum,
                             std::size_t max_batch) noexcept
    -> std::expected<void, memory_error> {
  if (quantum_ != 0 || !std::has_single_bit(quantum) || max_batch == 0 ||
      cap % quantum != 0) {
    return std::unexpected(memory_error::invalid_configuration);
  }
  if (cap / quantum > max_quanta) {
    return std::unexpected(memory_error::overflow);
  }

  quantum_ = quantum;
  max_batch_ = max_batch;
  cap_ = static_cast<std::uint32_t>(cap / quantum);

  return {};
}

auto root_account::try_set_cap(std::size_t cap) noexcept
    -> std::expected<void, memory_error> {
  if (quantum_ == 0 || cap % quantum_ != 0) {
    return std::unexpected(memory_error::invalid_configuration);
  }

  auto const units = cap / quantum_;
  if (units > max_quanta) {
    return std::unexpected(memory_error::overflow);
  }

  admission_guard const guard{admission_};

  if (!guard.acquired) {
    return std::unexpected(memory_error::contention);
  }

  if (used(charges_.load(std::memory_order_relaxed)) > units) {
    return std::unexpected(memory_error::capacity_exhausted);
  }

  const auto sequence = cap_sequence_.load();
  cap_sequence_.store(sequence + 1);
  cap_.store(static_cast<std::uint32_t>(units));
  cap_sequence_.store(sequence + 2);

  return {};
}

auto root_account::try_usage() const noexcept
    -> std::expected<retention_usage, memory_error> {
  if (quantum_ == 0) {
    return std::unexpected(memory_error::invalid_configuration);
  }

  const auto sequence = cap_sequence_.load();
  if (sequence & 1U) {
    return std::unexpected(memory_error::contention);
  }

  const auto cap = cap_.load();

  const auto charges = charges_.load();

  if (sequence != cap_sequence_.load())
    return std::unexpected(memory_error::contention);

  return retention_usage{
      static_cast<std::size_t>(charges % promised) * quantum_,
      static_cast<std::size_t>(charges / promised) * quantum_, cap * quantum_};
}

auto root_account::try_reserve(std::span<reserve_request const> requests,
                               std::span<reservation> output) noexcept
    -> std::expected<void, memory_error> {
  if (quantum_ == 0) {
    return std::unexpected(memory_error::invalid_configuration);
  }

  if (requests.empty() || requests.size() > max_batch_ ||
      requests.size() != output.size()) {
    return std::unexpected(memory_error::invalid_request);
  }

  admission_guard const guard{admission_};

  if (!guard.acquired) {
    return std::unexpected(memory_error::contention);
  }

  std::uint64_t requested = 0;

  auto const slots = std::as_bytes(output);

  auto const descriptors = std::as_bytes(requests);

  auto const account = std::as_bytes(std::span{this, 1});

  for (std::size_t index = 0; index < requests.size(); ++index) {
    auto const &request = requests[index];

    auto *unit = request.unit;
    if (unit == nullptr || &unit->root_ != this || output[index] ||
        request.bytes == 0 ||
        (request.mode != access_mode::read_only &&
         request.mode != access_mode::read_write)) {
      return std::unexpected(memory_error::invalid_request);
    }
    if (!unit->idle()) {
      return std::unexpected(memory_error::busy_unit);
    }

    auto const minimum = rounded_capacity({.bytes = request.bytes,
                                           .alignment = request.alignment,
                                           .quantum = quantum_});
    if (!minimum) {
      return std::unexpected(minimum.error());
    }
    if (request.backing.size() < *minimum) {
      return std::unexpected(memory_error::short_backing);
    }

    if (reinterpret_cast<std::uintptr_t>(request.backing.data()) %
            request.alignment !=
        0) {
      return std::unexpected(memory_error::misaligned_backing);
    }

    if (request.backing.size() % quantum_ != 0) {
      return std::unexpected(memory_error::invalid_request);
    }

    if (unit->generation_ == std::numeric_limits<std::uint64_t>::max()) {
      return std::unexpected(memory_error::overflow);
    }

    if (overlaps(request.backing, slots) ||
        overlaps(request.backing, descriptors) ||
        overlaps(request.backing, account)) {
      return std::unexpected(memory_error::overlapping_backing);
    }

    for (auto const &other : requests.first(index)) {
      if (other.unit == unit || overlaps(request.backing, other.backing) ||
          overlaps(request.backing, std::as_bytes(std::span{other.unit, 1})) ||
          overlaps(other.backing, std::as_bytes(std::span{unit, 1}))) {
        return std::unexpected(memory_error::overlapping_backing);
      }
    }

    if (overlaps(request.backing, std::as_bytes(std::span{unit, 1}))) {
      return std::unexpected(memory_error::overlapping_backing);
    }

    auto const units = request.backing.size() / quantum_;
    if (units > max_quanta - requested) {
      return std::unexpected(memory_error::overflow);
    }

    requested += units;
  }

  if (requested + used(charges_.load(std::memory_order_relaxed)) > cap_) {
    return std::unexpected(memory_error::capacity_exhausted);
  }
  // Only another admission can grow the total, and it cannot enter yet.
  charges_.fetch_add(promised * requested);

  for (std::size_t index = 0; index < requests.size(); ++index) {
    auto const &request = requests[index];

    auto &unit = *request.unit;

    unit.busy_.store(true, std::memory_order_relaxed);
    ++unit.generation_;
    unit.capacity_ = request.backing.size();
    unit.charge_ = static_cast<std::uint32_t>(unit.capacity_ / quantum_);
    unit.alignment_ = request.alignment;
    unit.range_ = request.backing.first(request.bytes);
    unit.mode_ = request.mode;
    output[index].unit_ = &unit;
  }

  return {};
}

auto root_account::try_import(unit_slot &destination,
                              lease const &source) noexcept
    -> std::expected<lease, memory_error> {
  if (quantum_ == 0) {
    return std::unexpected(memory_error::invalid_configuration);
  }

  if (&destination.root_ != this) {
    return std::unexpected(memory_error::invalid_request);
  }
  if (!source || source.root() == this || source.unit_->source_) {
    return std::unexpected(memory_error::unsupported_import);
  }

  auto const rounded =
      rounded_capacity({.bytes = source.capacity(), .quantum = quantum_});
  if (!rounded || *rounded / quantum_ > max_quanta) {
    return std::unexpected(memory_error::overflow);
  }

  auto const units = *rounded / quantum_;

  admission_guard const guard{admission_};

  if (!guard.acquired) {
    return std::unexpected(memory_error::contention);
  }

  if (!destination.idle()) {
    return std::unexpected(memory_error::busy_unit);
  }

  if (destination.generation_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(memory_error::overflow);
  }

  if (units + used(charges_.load(std::memory_order_relaxed)) > cap_) {
    return std::unexpected(memory_error::capacity_exhausted);
  }

  charges_.fetch_add(units);

  destination.busy_.store(true, std::memory_order_relaxed);
  ++destination.generation_;
  destination.capacity_ = source.capacity();
  destination.charge_ = static_cast<std::uint32_t>(units);
  destination.alignment_ = source.alignment();
  destination.source_ = source;
  destination.references_.store(1, std::memory_order_relaxed);

  lease result;

  result.unit_ = &destination;
#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::lease_acquisitions);
  perf_obs02::mark_current_first(perf_obs02::phase_point::lease_acquire);
#endif
  result.range_ = source.range_;
  result.mode_ = source.mode_;

  return result;
}

lease::lease(lease const &other) noexcept
    : unit_(other.unit_), range_(other.range_), mode_(other.mode_) {
  if (unit_ != nullptr) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::lease_acquisitions);
    perf_obs02::mark_current_first(perf_obs02::phase_point::lease_acquire);
#endif
    unit_->references_.fetch_add(1, std::memory_order_relaxed);
  }
}

lease::lease(lease &&other) noexcept
    : unit_(std::exchange(other.unit_, nullptr)),
      range_(std::exchange(other.range_, {})),
      mode_(std::exchange(other.mode_, access_mode::read_only)) {}

auto lease::operator=(lease const &other) noexcept -> lease & {
  return *this = lease(other);
}

auto lease::operator=(lease &&other) noexcept -> lease & {
  if (this != &other) {
    reset();

    unit_ = std::exchange(other.unit_, nullptr);
    range_ = std::exchange(other.range_, {});
    mode_ = std::exchange(other.mode_, access_mode::read_only);
  }

  return *this;
}

lease::~lease() { reset(); }

auto lease::identity() const noexcept -> unit_identity {
  return unit_ != nullptr ? unit_identity{unit_, unit_->generation_}
                          : unit_identity{};
}

auto lease::root() const noexcept -> root_account const * {
  return unit_ != nullptr ? &unit_->root_ : nullptr;
}

auto lease::capacity() const noexcept -> std::size_t {
  return unit_ != nullptr ? unit_->capacity_ : 0;
}

auto lease::alignment() const noexcept -> std::size_t {
  return unit_ != nullptr ? unit_->alignment_ : 0;
}

auto lease::writable_bytes() const noexcept
    -> std::expected<std::span<std::byte>, memory_error> {
  if (mode_ != access_mode::read_write) {
    return std::unexpected(memory_error::access_denied);
  }

  return range_;
}

auto lease::slice(std::size_t offset, std::size_t length,
                  access_mode mode) const noexcept
    -> std::expected<lease, memory_error> {
  if (!*this || offset > range_.size() || length > range_.size() - offset) {
    return std::unexpected(memory_error::invalid_range);
  }

  if (mode != access_mode::read_only &&
      (mode != access_mode::read_write || mode_ != mode)) {
    return std::unexpected(memory_error::access_denied);
  }

  auto result = *this;

  result.range_ = range_.subspan(offset, length);
  result.mode_ = mode;

  return result;
}

auto const_buffer_lease::slice(buffer_lease const &source, std::size_t offset,
                               std::size_t length) noexcept
    -> std::expected<const_buffer_lease, memory_error> {
  auto view = source.slice(offset, length, access_mode::read_only);
  if (!view) {
    return std::unexpected(view.error());
  }

  const_buffer_lease result;

  result.lease_ = std::move(*view);

  return result;
}

void lease::reset() noexcept {
  auto *unit = std::exchange(unit_, nullptr);

#if defined(SCHED_FLOW_PERF_OBS_02)
  if (unit != nullptr) {
    perf_obs02::record(perf_obs02::event::lease_releases);
    perf_obs02::mark_current_last(perf_obs02::phase_point::lease_release);
  }
#endif

  range_ = {};
  mode_ = access_mode::read_only;

  if (unit != nullptr &&
      unit->references_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    unit->source_.reset();
    unit->root_.charges_.fetch_sub(unit->charge_);
    unit->retire();
  }
}

reservation::reservation(reservation &&other) noexcept
    : unit_(std::exchange(other.unit_, nullptr)) {}

auto reservation::operator=(reservation &&other) noexcept -> reservation & {
  if (this != &other) {
    reset();

    unit_ = std::exchange(other.unit_, nullptr);
  }

  return *this;
}

reservation::~reservation() { reset(); }

auto reservation::materialize() noexcept -> lease {
  lease result;

  if (auto *unit = std::exchange(unit_, nullptr); unit != nullptr) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::lease_acquisitions);
    perf_obs02::mark_current_first(perf_obs02::phase_point::lease_acquire);
#endif
    // Subtract from the high half (R) and add the same charge to the low
    // half (U). Their sum fits in 32 bits, so U cannot carry into R.
    unit->root_.charges_.fetch_sub((promised - 1) * unit->charge_);
    unit->references_.store(1, std::memory_order_relaxed);
    result.unit_ = unit;
    result.range_ = unit->range_;
    result.mode_ = unit->mode_;
  }

  return result;
}

void reservation::reset() noexcept {
  if (auto *unit = std::exchange(unit_, nullptr); unit != nullptr) {
    unit->root_.charges_.fetch_sub(promised * unit->charge_);
    unit->retire();
  }
}

void unit_slot::retire() noexcept {
  if (arena_ != nullptr) {
    arena_->retire_unit();
  } else {
    busy_.store(false, std::memory_order_release);
  }
}

} // namespace sched_flow::memory

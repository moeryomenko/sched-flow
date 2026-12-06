#include <sched-flow/memory.hpp>

#include <algorithm>
#include <bit>
#include <exception>
#include <functional>
#include <limits>
#include <thread>

namespace sched_flow::memory {
namespace {

static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<arena_state>::is_always_lock_free);

struct maintenance_guard {
  explicit maintenance_guard(std::atomic_flag &gate) noexcept : gate_(gate) {
    while (gate_.test_and_set(std::memory_order_acquire)) {
      gate_.wait(true, std::memory_order_relaxed);
    }
  }

  ~maintenance_guard() {
    gate_.clear(std::memory_order_release);
    gate_.notify_one();
  }

  maintenance_guard(maintenance_guard const &) = delete;
  auto operator=(maintenance_guard const &) -> maintenance_guard & = delete;

private:
  std::atomic_flag &gate_;
};

struct admission_guard {
  std::atomic<std::uint32_t> &gate;
  std::uint32_t admitting;

  ~admission_guard() { gate.fetch_and(~admitting, std::memory_order_release); }
};

auto overlaps(std::span<std::byte const> lhs,
              std::span<std::byte const> rhs) noexcept -> bool {
  auto const before = std::less<std::byte const *>{};

  return before(lhs.data(), rhs.data() + rhs.size()) &&
         before(rhs.data(), lhs.data() + lhs.size());
}

auto layout_issue(memory_error error) noexcept -> std::unexpected<arena_issue> {
  return std::unexpected(arena_issue{arena_stage::layout, error});
}

} // namespace

arena::arena(root_account &root) noexcept : slot_(root) { slot_.arena_ = this; }

arena::~arena() {
  auto const phase = state();
  if (phase != arena_state::reserved && phase != arena_state::released &&
      phase != arena_state::failed) {
    std::terminate();
  }
}

auto arena::requirements(arena_descriptor const &descriptor,
                         arena_backend const *backend) const noexcept
    -> std::expected<arena_layout, memory_error> {
  auto const quantum = slot_.root_.quantum_;
  if (quantum == 0) {
    return std::unexpected(memory_error::invalid_configuration);
  }

  if (descriptor.bytes == 0 || !std::has_single_bit(descriptor.alignment) ||
      descriptor.population > arena_population::write ||
      descriptor.huge_pages > arena_huge_pages::avoid_transparent) {
    return std::unexpected(memory_error::invalid_request);
  }

  if (backend != nullptr &&
      (!std::has_single_bit(backend->granularity) || backend->map == nullptr ||
       backend->release == nullptr)) {
    return std::unexpected(memory_error::invalid_configuration);
  }
  if (backend != nullptr && descriptor.alignment > backend->granularity) {
    return std::unexpected(memory_error::unsupported);
  }

  auto const alignment =
      backend != nullptr ? backend->granularity : descriptor.alignment;

  auto const extent = rounded_capacity({descriptor.bytes, alignment, quantum});
  if (!extent) {
    return std::unexpected(extent.error());
  }
  if (*extent / quantum > std::numeric_limits<std::uint32_t>::max()) {
    return std::unexpected(memory_error::overflow);
  }

  return arena_layout{*extent, alignment};
}

auto arena::state() const noexcept -> arena_state {
  return state_.load(std::memory_order_acquire);
}

auto arena::try_reserve(std::uint64_t generation, access_mode mode) noexcept
    -> std::expected<reservation, memory_error> {
  auto expected = gate_.load(std::memory_order_relaxed);
  if ((expected & (closed | admitting)) != 0 ||
      !gate_.compare_exchange_strong(expected, expected | admitting,
                                     std::memory_order_acquire,
                                     std::memory_order_relaxed)) {
    return std::unexpected((expected & closed) != 0 ? memory_error::arena_closed
                                                    : memory_error::contention);
  }

  admission_guard const guard{gate_, admitting};

  if (generation != generation_) {
    return std::unexpected(memory_error::stale_generation);
  }

  if (!slot_.idle()) {
    return std::unexpected(memory_error::busy_unit);
  }
  // The slot is idle and this call is the only publisher of new work.
  // Ensure that the next return can record its publisher before admission.
  if ((gate_.load(std::memory_order_acquire) & publisher_mask) ==
      publisher_mask) {
    return std::unexpected(memory_error::contention);
  }

  reserve_request const request{&slot_, backing_, descriptor_.bytes,
                                descriptor_.alignment, mode};

  reservation result;

  auto const admitted =
      slot_.root_.try_reserve(std::span{&request, 1}, std::span{&result, 1});
  if (!admitted) {
    return std::unexpected(admitted.error());
  }

  return result;
}

void arena::retire_unit() noexcept {
  auto const previous = gate_.fetch_add(1, std::memory_order_acq_rel);

  slot_.busy_.store(false, std::memory_order_release);

  if ((previous & closed) == 0 && signal_.notify != nullptr) {
    signal_.notify(signal_.context);
  }
  // Maintenance may reclaim as soon as the tail is published.
  gate_.fetch_sub(1, std::memory_order_release);
}

auto arena::detach_returns() noexcept -> bool {
  gate_.fetch_or(closed, std::memory_order_acq_rel);

  auto expected = arena_state::ready;
  state_.compare_exchange_strong(expected, arena_state::closing,
                                 std::memory_order_release,
                                 std::memory_order_relaxed);

  return gate_.load(std::memory_order_acquire) == closed;
}

auto arena::reclaimable() const noexcept -> bool {
  // First exclude any pre-seal admission. Then observing idle orders the
  // final return's publisher increment before the last gate check.
  return state() == arena_state::closing &&
         (gate_.load(std::memory_order_acquire) & admitting) == 0 &&
         slot_.idle() && gate_.load(std::memory_order_acquire) == closed;
}

reclamation_domain::~reclamation_domain() {
  if (started_) {
    std::terminate();
  }
}

auto reclamation_domain::start(reclamation_config config) noexcept
    -> std::expected<void, arena_issue> {
  maintenance_guard const guard{maintenance_};

  if (started_ || config.max_arenas == 0 ||
      config.policy > reclamation_policy::independent_service ||
      (config.policy == reclamation_policy::independent_service &&
       (config.poll_interval < std::chrono::milliseconds{1} ||
        config.poll_interval > std::chrono::seconds{1}))) {
    return std::unexpected(
        arena_issue{arena_stage::service, memory_error::invalid_configuration});
  }
  if (config.policy == reclamation_policy::independent_service &&
      !service_supported()) {
    return std::unexpected(
        arena_issue{arena_stage::service, memory_error::unsupported});
  }

  config_ = config;

  stop_service_.store(false, std::memory_order_relaxed);

  if (config.policy == reclamation_policy::independent_service) {
    if (auto const error = start_native_service(); error != 0) {
      return std::unexpected(arena_issue{arena_stage::service,
                                         memory_error::native_failure, error});
    }
  }

  started_ = true;

  return {};
}

auto reclamation_domain::prepare(arena &record,
                                 arena_descriptor const &descriptor,
                                 std::span<std::byte> backing,
                                 arena_return_signal signal) noexcept
    -> std::expected<arena_preparation, arena_issue> {
  return prepare_impl(record, descriptor, nullptr, backing, signal);
}

auto reclamation_domain::prepare(arena &record,
                                 arena_descriptor const &descriptor,
                                 arena_backend const &backend,
                                 arena_return_signal signal) noexcept
    -> std::expected<arena_preparation, arena_issue> {
  return prepare_impl(record, descriptor, &backend, {}, signal);
}

auto reclamation_domain::validate_runtime_binding(
    root_account const &root, arena const *input, arena const *output,
    std::span<std::byte const> execution,
    std::span<std::byte const> control) const noexcept
    -> std::expected<void, memory_error> {
  const maintenance_guard guard{maintenance_};

  const auto valid = [&root](arena const *record) {
    return !record || (&record->slot_.root_ == &root &&
                       record->state() == arena_state::ready);
  };
  if (!started_ || (input && input == output) || !valid(input) ||
      !valid(output))
    return std::unexpected(memory_error::invalid_configuration);

  bool found_input = !input;

  bool found_output = !output;

  for (auto *attached = head_; attached; attached = attached->next_) {
    found_input = found_input || attached == input;

    found_output = found_output || attached == output;
    if (overlaps(execution, attached->backing_) ||
        overlaps(control, attached->backing_))
      return std::unexpected(memory_error::overlapping_backing);
  }

  if (!found_input || !found_output)
    return std::unexpected(memory_error::invalid_configuration);

  return {};
}

auto reclamation_domain::prepare_impl(arena &record,
                                      arena_descriptor const &descriptor,
                                      arena_backend const *backend,
                                      std::span<std::byte> backing,
                                      arena_return_signal signal) noexcept
    -> std::expected<arena_preparation, arena_issue> {
  maintenance_guard const guard{maintenance_};

  if (!started_ || stop_service_.load(std::memory_order_relaxed)) {
    return layout_issue(memory_error::invalid_configuration);
  }

  auto const phase = record.state();
  if (phase != arena_state::reserved && phase != arena_state::failed &&
      phase != arena_state::released) {
    return layout_issue(memory_error::busy_unit);
  }

  auto const layout = record.requirements(descriptor, backend);
  if (!layout) {
    return layout_issue(layout.error());
  }

  if (record.generation_ == std::numeric_limits<std::uint64_t>::max()) {
    return layout_issue(memory_error::overflow);
  }

  if (count_ == config_.max_arenas ||
      layout->bytes > config_.capacity - used_) {
    return layout_issue(memory_error::capacity_exhausted);
  }
  if (backend == nullptr) {
    if (backing.size() < layout->bytes) {
      return layout_issue(memory_error::short_backing);
    }

    backing = backing.first(layout->bytes);
  }
  if (backend != nullptr) {
    record.state_.store(arena_state::preparing, std::memory_order_release);

    auto mapped = backend->map(backend->context, layout->bytes);
    if (!mapped) {
      record.state_.store(arena_state::failed, std::memory_order_release);

      return std::unexpected(arena_issue{
          arena_stage::mapping, memory_error::native_failure, mapped.error()});
    }

    backing = *mapped;
  }

  auto const fail = [&](arena_issue error) noexcept {
    if (backend != nullptr) {
      backend->release(backend->context, backing);
    }

    if (record.state() == arena_state::preparing) {
      record.state_.store(arena_state::failed, std::memory_order_release);
    }

    return std::unexpected(error);
  };
  if (backing.size() != layout->bytes) {
    return fail({arena_stage::mapping, memory_error::invalid_request});
  }
  if (reinterpret_cast<std::uintptr_t>(backing.data()) % layout->alignment !=
      0) {
    return fail({arena_stage::layout, memory_error::misaligned_backing});
  }

  auto const collides = [&](arena const &other) noexcept {
    return overlaps(backing, std::as_bytes(std::span{&other, 1})) ||
           overlaps(backing, std::as_bytes(std::span{&other.slot_.root_, 1}));
  };
  if (collides(record) ||
      overlaps(backing, std::as_bytes(std::span{this, 1}))) {
    return fail({arena_stage::layout, memory_error::overlapping_backing});
  }
  for (auto *attached = head_; attached != nullptr;
       attached = attached->next_) {
    if (collides(*attached) || overlaps(backing, attached->backing_) ||
        overlaps(attached->backing_, std::as_bytes(std::span{&record, 1})) ||
        overlaps(attached->backing_,
                 std::as_bytes(std::span{&record.slot_.root_, 1}))) {
      return fail({arena_stage::layout, memory_error::overlapping_backing});
    }
  }

  if (backend == nullptr) {
    record.state_.store(arena_state::preparing, std::memory_order_release);
  }

  arena_preparation report{.generation = record.generation_ + 1,
                           .layout = *layout};

  struct requested_step {
    bool requested;
    arena_stage stage;
    arena_step_result &result;
  };

  for (auto const step :
       {requested_step{descriptor.huge_pages !=
                           arena_huge_pages::system_default,
                       arena_stage::huge_pages, report.huge_pages},
        requested_step{descriptor.population != arena_population::none,
                       arena_stage::population, report.population},
        requested_step{descriptor.lock_pages, arena_stage::locking,
                       report.locking}}) {
    if (!step.requested) {
      continue;
    }

    step.result = backend != nullptr && backend->prepare != nullptr
                      ? backend->prepare(backend->context, backing, step.stage,
                                         descriptor)
                      : arena_step_result{arena_step_status::unsupported};
    if (descriptor.strict && step.result.status != arena_step_status::applied) {
      return fail({step.stage,
                   step.result.status == arena_step_status::unsupported
                       ? memory_error::unsupported
                       : memory_error::native_failure,
                   step.result.native_status});
    }
  }

  record.descriptor_ = descriptor;
  record.signal_ = signal;
  record.backing_ = backing;
  record.backend_ = backend != nullptr ? *backend : arena_backend{};
  record.generation_ = report.generation;
  record.next_ = head_;
  head_ = &record;
  used_ += backing.size();
  ++count_;

  record.state_.store(arena_state::ready, std::memory_order_release);
  record.gate_.store(0, std::memory_order_release);

  return report;
}

auto reclamation_domain::used() const noexcept -> std::size_t {
  maintenance_guard const guard{maintenance_};
  return used_;
}

auto reclamation_domain::reclaim() noexcept -> std::size_t {
  maintenance_guard const guard{maintenance_};

  if (!started_ || config_.policy != reclamation_policy::external_maintenance) {
    return 0;
  }

  return reclaim_closed();
}

auto reclamation_domain::service_entry(void *domain) noexcept -> void * {
  auto &self = *static_cast<reclamation_domain *>(domain);

  while (!self.stop_service_.load(std::memory_order_acquire)) {
    {
      maintenance_guard const guard{self.maintenance_};
      static_cast<void>(self.reclaim_closed());
    }

    std::this_thread::sleep_for(self.config_.poll_interval);
  }

  return nullptr;
}

auto reclamation_domain::finish() noexcept -> std::expected<void, arena_issue> {
  {
    maintenance_guard const guard{maintenance_};

    if (head_ != nullptr) {
      return std::unexpected(
          arena_issue{arena_stage::service, memory_error::busy_unit});
    }

    if (!started_ ||
        config_.policy == reclamation_policy::external_maintenance) {
      started_ = false;
      return {};
    }

    stop_service_.store(true, std::memory_order_release);
  }

  if (auto const error = join_native_service(); error != 0) {
    return std::unexpected(
        arena_issue{arena_stage::service, memory_error::native_failure, error});
  }

  maintenance_guard const guard{maintenance_};

  started_ = false;

  return {};
}

auto reclamation_domain::reclaim_closed() noexcept -> std::size_t {
  std::size_t retired = 0;

  auto **link = &head_;
  while (auto *record = *link) {
    if (!record->reclaimable()) {
      link = &record->next_;
      continue;
    }

    auto const backing = record->backing_;
    if (record->backend_.release != nullptr) {
      record->backend_.release(record->backend_.context, backing);
    }

    *link = record->next_;
    used_ -= backing.size();
    --count_;
    ++retired;
    record->next_ = nullptr;
    record->signal_ = {};
    record->backing_ = {};
    record->backend_ = {};
    record->state_.store(arena_state::released, std::memory_order_release);
  }

  return retired;
}

} // namespace sched_flow::memory

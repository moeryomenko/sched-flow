#include "adaptive_epoch.hpp"
#include "adaptive_resource.hpp"

#include <algorithm>
#include <limits>
#include <sched-flow/memory/adaptive.hpp>
#include <stdexcept>

namespace sched_flow::memory {
struct adaptive_cache::state final : detail::adaptive_epoch_hook {
  using clock = std::chrono::steady_clock;

  explicit state(adaptive_cache_options const &options)
      : domain(std::make_shared<detail::adaptive_credit_domain>(
            options.workers + 1, options.budget)),
        shared(std::make_shared<scheduler_resource>(options.shared)),
        samples(options.workers + 1), snapshots(options.workers + 1),
        interval(options.interval), budget(options.budget) {
    std::vector<detail::adaptive_epoch_owner> owners;
    owners.reserve(samples.size());
    ids.reserve(samples.size());
    workers.reserve(options.workers);

    auto add = [&](std::optional<detail::credit_owner_id> id) {
      if (!id)
        throw std::runtime_error("adaptive slab resource unavailable");

      ids.push_back(*id);
      owners.push_back({*id, options.minimum, options.maximum});
    };

    for (std::size_t i = 0; i < options.workers; ++i) {
      auto resource = std::make_shared<worker_resource>();
      add(detail::adaptive_resource_access::enable(*resource, domain, i,
                                                   options.statistics));
      workers.push_back(std::move(resource));
    }

    add(detail::adaptive_resource_access::enable(
        *shared, domain, options.workers, options.statistics));
    epoch = std::make_unique<detail::adaptive_epoch_controller>(
        domain, owners,
        detail::capacity_policy{true, options.budget, options.step,
                                options.minimum_residence},
        2);
    run(clock::now());
  }

  void run(clock::time_point now) noexcept {
    std::size_t i = 0;
    for (auto const &worker : workers)
      samples[i++].counters =
          detail::adaptive_resource_access::counters(*worker);

    samples.back().counters =
        detail::adaptive_resource_access::counters(*shared);
    (void)epoch->run(samples, topology, budget, pressure);

    // The control writer never waits for a bound worker's acknowledgement.
    // Retired/unbound owners may be serviced by bounded successor maintenance.
    for (auto const &worker : workers)
      (void)detail::adaptive_resource_access::maintain(*worker, 64, 4);

    (void)detail::adaptive_resource_access::maintain(*shared, 64, 4);
    if (pressure)
      (void)shared->relieve_pressure(64);

    last = now;
  }

  void service() noexcept override {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (lock) {
      auto const now = clock::now();
      if (now - last >= interval)
        run(now);
    }
  }

  void observe_core(std::size_t owner,
                    std::optional<std::uint64_t> core) noexcept override {
    std::lock_guard lock(mutex);

    auto const identity =
        core ? std::optional{detail::capacity_id{*core, 0}} : std::nullopt;
    if (!explicit_topology && owner < workers.size() &&
        samples[owner].core != identity &&
        topology != std::numeric_limits<std::uint64_t>::max()) {
      samples[owner].core = identity;
      ++topology;
    }
  }

  mutable std::mutex mutex;
  std::shared_ptr<detail::adaptive_credit_domain> domain;
  std::shared_ptr<scheduler_resource> shared;
  std::vector<std::shared_ptr<worker_resource>> workers;
  std::vector<detail::credit_owner_id> ids;
  std::unique_ptr<detail::adaptive_epoch_controller> epoch;
  std::vector<detail::adaptive_epoch_sample> samples;
  std::vector<detail::credit_snapshot> snapshots;
  const std::chrono::milliseconds interval;
  std::size_t budget;
  bool pressure{};
  bool explicit_topology{};
  std::uint64_t topology{};
  clock::time_point last{};
};

adaptive_cache::adaptive_cache(adaptive_cache_options options) {
  if (options.workers == std::numeric_limits<std::size_t>::max() ||
      options.minimum > options.maximum || options.interval.count() <= 0 ||
      options.interval > std::chrono::hours(24))
    throw std::invalid_argument("invalid adaptive cache options");

  state_ = std::make_shared<state>(options);
  state_->domain->set_epoch_hook(state_);
}

adaptive_cache::~adaptive_cache() = default;

std::span<const std::shared_ptr<worker_resource>>
adaptive_cache::workers() const noexcept {
  return state_->workers;
}

std::shared_ptr<scheduler_resource>
adaptive_cache::shared_resource() const noexcept {
  return state_->shared;
}

void adaptive_cache::update(std::size_t budget, bool pressure) noexcept {
  std::lock_guard lock(state_->mutex);
  state_->budget = budget;
  state_->pressure = pressure;
  state_->run(state::clock::now());
}

bool adaptive_cache::set_worker_cores(
    std::span<const std::optional<std::uint64_t>> cores) noexcept {
  if (cores.size() != state_->workers.size())
    return false;

  std::lock_guard lock(state_->mutex);
  if (state_->topology == std::numeric_limits<std::uint64_t>::max())
    return false;

  ++state_->topology;

  state_->explicit_topology = true;
  for (std::size_t i = 0; i < cores.size(); ++i)
    state_->samples[i].core =
        cores[i] ? std::optional{detail::capacity_id{*cores[i], 0}}
                 : std::nullopt;

  return true;
}

adaptive_cache_usage adaptive_cache::usage() const noexcept {
  std::lock_guard lock(state_->mutex);

  adaptive_cache_usage result{};

  if (state_->domain->snapshots(state_->ids, state_->snapshots)) {
    for (auto const &credit : state_->snapshots) {
      result.committed += credit.committed;
      result.cached_or_reserved += credit.cached + credit.reserved;
    }
  }

  auto const limit = state_->epoch->state() == detail::adaptive_pressure::normal
                         ? state_->budget
                         : 0;
  result.debt = result.committed - std::min(result.committed, limit);

  result.metrics = detail::adaptive_resource_access::metrics(*state_->shared);
  for (auto const &worker : state_->workers) {
    auto const returns = detail::adaptive_resource_access::pending(*worker);

    result.remote_pending += returns.pending_bytes;
    result.remote_withheld += returns.withheld_bytes;
    result.backlog_age = std::max(result.backlog_age, returns.backlog_age);

    auto const metrics = detail::adaptive_resource_access::metrics(*worker);

    auto &sum = result.metrics;

    sum.allocations += metrics.allocations;
    sum.deallocations += metrics.deallocations;
    sum.cache_hits += metrics.cache_hits;
    sum.remote_frees += metrics.remote_frees;
    sum.refills += metrics.refills;
    sum.overflows += metrics.overflows;
    sum.reclaimed_slabs += metrics.reclaimed_slabs;
    sum.failures += metrics.failures;
    sum.requested_live += metrics.requested_live;
    sum.usable_live += metrics.usable_live;
    sum.mapped += metrics.mapped;
    sum.free += metrics.free;
    sum.metadata += metrics.metadata;
    sum.padding += metrics.padding;
    sum.retained += metrics.retained;
    sum.abandoned_slabs += metrics.abandoned_slabs;
    sum.purged += metrics.purged;
    sum.maintenance += metrics.maintenance;
  }

  return result;
}
} // namespace sched_flow::memory

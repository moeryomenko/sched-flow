#include "fabric.hpp"

#if defined(SCHED_FLOW_PERF_OBS_02)
#include "../../memory/diagnostic/perf.hpp"
#endif

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace sched_flow::cpu::workers {
namespace {
using admission::status;
using admission::tick;

#if defined(SCHED_FLOW_PERF_OBS_02)
void diagnostic_notify(void *context, work_transition transition,
                       admission::traffic const &, std::size_t,
                       admission::tick) noexcept {
  using point = perf_obs02::phase_point;
  constexpr std::array points{point::eligible, point::dispatched,
                              point::started, point::ended};
  perf_obs02::mark_first(static_cast<perf_obs02::phase_record *>(context),
                         points[static_cast<std::size_t>(transition)]);
}
void diagnostic_settled(void *context) noexcept {
  perf_obs02::mark_first(static_cast<perf_obs02::phase_record *>(context),
                         perf_obs02::phase_point::settled);
}
auto diagnostic_phase(work_observer const &observer) noexcept
    -> perf_obs02::phase_record * {
  return observer.notify == &diagnostic_notify
             ? static_cast<perf_obs02::phase_record *>(observer.context)
             : nullptr;
}
#endif

auto class_index(work const &item) noexcept -> std::size_t {
  return static_cast<std::size_t>(item.plan.service);
}

bool conflicts(admission::traffic const &left,
               admission::traffic const &right) noexcept {
  for (std::size_t dim = 0; dim != left.size(); ++dim) {
    if (left[dim] != 0 && right[dim] != 0)
      return true;
  }

  return false;
}

void earlier(std::optional<tick> &wake, tick candidate) noexcept {
  if (!wake || candidate < *wake)
    wake = candidate;
}
} // namespace

slot::record::record(fabric &fabric_owner, admission::ledger &ledger,
                     work descriptor, admission::tick entered_at,
                     lane fallback_lane, std::uint64_t insertion_order) noexcept
    : owner(fabric_owner), item(descriptor), fallback(fallback_lane),
      entered(entered_at), order(insertion_order),
      control({this, &record::acknowledge}, {this, &record::transfer}, 1) {
  auto publisher = control.try_publish();
  if (publisher.status() != control::admission::accepted)
    std::terminate();

  segment.emplace(ledger, publisher.take_work(), item.plan);
}

void slot::record::acknowledge(void *self, control::progress phase) noexcept {
  if (phase != control::progress::finalizer)
    return;

  auto &entry = *static_cast<record *>(self);

  if (entry.item.retire == nullptr)
    return;

  std::lock_guard lock(entry.owner.mutex_);
  entry.retirement_acknowledged = true;
  entry.owner.signal_change();
}

void slot::record::transfer(void *self) noexcept {
  auto &entry = *static_cast<record *>(self);

  *entry.destination = {entry.item.context, entry.item.complete, entry.result};
}

auto slot::record::admitted_segment() noexcept -> admission::segment & {
  if (!segment)
    std::terminate();

  return *segment;
}

auto slot::occupied() noexcept -> record & {
  if (!entry)
    std::terminate();

  return *entry;
}

fabric::fabric(std::span<slot> slots, std::span<admission::core_state> cores,
               std::span<lane const> lanes,
               admission::configuration_policy const &policy,
               admission::traffic maximum, std::uint32_t permits,
               service_policy service, tick now, grants::profile grants,
               std::size_t reserved_slots)
    : fabric(checked{}, slots, cores, lanes, policy, maximum, permits, service,
             now, grants, reserved_slots) {
  if (!valid())
    throw std::invalid_argument("invalid CPU worker fabric configuration");
}

fabric::fabric(checked, std::span<slot> slots,
               std::span<admission::core_state> cores,
               std::span<lane const> lanes,
               admission::configuration_policy const &policy,
               admission::traffic maximum, std::uint32_t permits,
               service_policy service, tick now, grants::profile grants,
               std::size_t reserved_slots, bool track_usage) noexcept
    : slots_(slots), reserved_slots_(reserved_slots), cores_(cores),
      lanes_(lanes), service_(service), remaining_(service.weight),
      logical_now_(now), track_usage_(track_usage) {
  if (slots.empty() || slots.size() > max_slots ||
      reserved_slots > slots.size() || lanes.empty() ||
      lanes.size() > max_lanes || service.age == tick{} ||
      service.bypass == 0 ||
      std::ranges::find(service.weight, 0U) != service.weight.end() ||
      std::ranges::any_of(
          slots, [](slot const &item) { return item.entry.has_value(); }) ||
      std::ranges::any_of(
          lanes,
          [cores](lane worker) { return worker.core >= cores.size(); }) ||
      !ledger_.configure(policy, maximum, permits, cores, now, grants))
    return;

  for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
    auto const prior = lanes_.first(worker);
    auto const same_core =
        std::ranges::find(prior, lanes_[worker].core, &lane::core);
    core_representative_[worker] =
        same_core == prior.end()
            ? worker
            : static_cast<std::size_t>(same_core - prior.begin());
  }

  valid_ = true;

  publish_usage();
}

fabric::~fabric() {
  if (occupied_ != 0 || delivering_ != 0)
    std::terminate();
}

bool fabric::matches(work const &item, lane where) const noexcept {
  return cores_[where.core].limit() != 0 &&
         (!item.core || *item.core == where.core) &&
         (item.view == placement::task || where.vector_allowed);
}

publication fabric::publish(work const &item, bool realtime) noexcept {
#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::queue_attempts);
#endif
  if (closed_.load(std::memory_order_acquire))
    return publication::closed;

  std::unique_lock lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::queue_busy);
#endif
    return publication::busy;
  }

  if (closed_.load(std::memory_order_relaxed))
    return publication::closed;

  if (application_cancelled_ && !item.reserved)
    return publication::closed;

  if (occupied_ == slots_.size()) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::queue_full);
#endif
    return publication::full;
  }

  if (item.complete == nullptr || item.context == nullptr ||
      class_index(item) >= admission::class_count ||
      (item.execute != nullptr && item.step != nullptr) ||
      (item.grant && item.core != item.grant->core()))
    return publication::invalid;

  auto const fallback = std::ranges::find_if(
      lanes_, [this, &item](lane worker) { return matches(item, worker); });
  if (fallback == lanes_.end())
    return publication::invalid;

  if (realtime)
    logical_now_ = steady_now();

  slot *available{};

  slot *local{};

  auto preferred = lanes_.size();

  for (std::size_t offset = 0; offset != slots_.size(); ++offset) {
    auto &candidate = slots_[offset];
    if (!candidate.entry) {
      if (item.reserved != (offset < reserved_slots_))
        continue;

      if (available == nullptr)
        available = &candidate;

      auto const home = offset % lanes_.size();

      auto const distance =
          (home + lanes_.size() - publication_lane_) % lanes_.size();
      if (distance < preferred && matches(item, lanes_[home])) {
        local = &candidate;
        preferred = distance;
      }
    } else if (candidate.entry->item.context == item.context) {
      return publication::invalid;
    }
  }

  if (local != nullptr)
    available = local;

  if (available == nullptr) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::queue_full);
#endif
    return publication::full;
  }

  publication_lane_ =
      (static_cast<std::size_t>(available - slots_.data()) + 1) % lanes_.size();
#if defined(SCHED_FLOW_PERF_OBS_02)
  auto observed = item;
  if (auto *phase = perf_obs02::current_phase();
      phase && !observed.observer.notify && !observed.observer.on_settled) {
    observed.observer = {phase, &diagnostic_notify, &diagnostic_settled};
    perf_obs02::mark_first(phase, perf_obs02::phase_point::queue);
  }
  available->entry.emplace(*this, ledger_, observed, logical_now_, *fallback,
                           publication_order_++);
#else
  available->entry.emplace(*this, ledger_, item, logical_now_, *fallback,
                           publication_order_++);
#endif

  ++occupied_;

#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::queue_accepted);
#endif

  wake_batch wakes;
  signal_change({}, &wakes);

  if (wakes.count != 0) {
    lock.unlock();

    for (auto *waiting : std::span(wakes.targets).first(wakes.count))
      notify_waiter(*waiting, nullptr);
  }

  return publication::accepted;
}

auto fabric::try_usage() const noexcept -> std::optional<usage> {
  const auto sample = usage_.read();
  if (!sample)
    return {};

  const auto &[occupied, delivering, active, read, write, irregular, prefetch,
               observed_read, observed_write, observed_irregular,
               observed_prefetch] = *sample;

  return usage{
      occupied,
      delivering,
      {{read, write, irregular, prefetch},
       {observed_read, observed_write, observed_irregular, observed_prefetch},
       static_cast<std::uint32_t>(active)}};
}

void fabric::publish_usage() noexcept {
  if (!track_usage_)
    return;

  const auto accounts = ledger_.try_inspect();
  if (!accounts)
    std::terminate();

  const auto &[balance, observed, active] = *accounts;
  usage_.publish({occupied_, delivering_, active, balance[0], balance[1],
                  balance[2], balance[3], observed[0], observed[1], observed[2],
                  observed[3]});
}

bool fabric::ready(void const *identity) noexcept {
  std::lock_guard lock(mutex_);

  for (auto &candidate : slots_) {
    if (candidate.entry && candidate.entry->item.context == identity &&
        !candidate.entry->active && !candidate.entry->retiring) {
      candidate.entry->item.ready = true;

      signal_change();

      return true;
    }
  }

  return false;
}

bool fabric::stop(void const *identity) noexcept {
  std::lock_guard lock(mutex_);

  for (auto &candidate : slots_) {
    if (candidate.entry && candidate.entry->item.context == identity &&
        !candidate.entry->retiring) {
      candidate.entry->stopped = true;
      candidate.entry->control.seal();

      signal_change();

      return true;
    }
  }

  return false;
}

void fabric::finish() noexcept {
  std::lock_guard lock(mutex_);
  closed_.store(true, std::memory_order_release);

  if (live_grants_ != 0 && !ledger_.try_recall_grants())
    std::terminate();

  signal_change();
}

void fabric::cancel_application() noexcept {
  const std::lock_guard lock(mutex_);

  if (application_cancelled_)
    return;

  application_cancelled_ = true;

  for (auto &candidate : slots_) {
    if (candidate.entry && !candidate.entry->item.reserved &&
        !candidate.entry->retiring) {
      candidate.entry->stopped = true;
      candidate.entry->control.seal();
    }
  }

  signal_change();
}

auto fabric::control_time(std::optional<tick> now) noexcept
    -> admission::accounting_time {
  auto const sample = now ? *now : steady_now();
  logical_now_ = std::max(logical_now_, sample);

  return admission::accounting_time{sample};
}

auto fabric::issue_grant(std::size_t core, admission::service_class service,
                         admission::traffic const &amount,
                         std::optional<tick> now) noexcept
    -> std::expected<grants::token, admission::error> {
  std::lock_guard lock(mutex_);

  if (closed_.load(std::memory_order_relaxed))
    return std::unexpected(admission::error::grant_blocked);

  auto const cls = static_cast<std::size_t>(service);
  if (cls < accumulation_.size() && accumulation_[cls] != nullptr &&
      conflicts(accumulation_[cls]->item.plan.charge, amount))
    return std::unexpected(admission::error::grant_blocked);

  auto result =
      ledger_.try_issue_grant(core, service, amount, control_time(now));
  if (result) {
    ++live_grants_;

    signal_change();
  }

  return result;
}

void fabric::recall_grants() noexcept {
  std::lock_guard lock(mutex_);

  if (!ledger_.try_recall_grants())
    std::terminate();

  signal_change();
}

auto fabric::recalled_grant(std::size_t core) noexcept
    -> std::expected<std::optional<grants::token>, admission::error> {
  std::lock_guard lock(mutex_);
  return ledger_.try_recalled_grant(core);
}

auto fabric::prepare_grant_report(grants::token grant, bool release) noexcept
    -> std::expected<grants::report, admission::error> {
  std::lock_guard lock(mutex_);

  auto result = ledger_.try_prepare_grant_report(grant, release);
  if (result && release)
    signal_change();

  return result;
}

auto fabric::settle_grant(grants::report const &report,
                          std::optional<tick> now) noexcept
    -> grants::settlement {
  std::lock_guard lock(mutex_);

  auto const result = ledger_.try_settle_grant(report, control_time(now));
  if (result == grants::settlement::applied) {
    if (report.release)
      --live_grants_;

    signal_change();
  }

  return result;
}

auto fabric::reconfigure(admission::configuration_policy const &policy,
                         std::optional<tick> now) noexcept
    -> std::expected<void, admission::error> {
  std::lock_guard lock(mutex_);

  auto const result = ledger_.try_reconfigure(policy, control_time(now));
  if (result || result.error() == admission::error::drain_required)
    signal_change();

  return result;
}

auto fabric::set_core_limit(std::size_t core, std::uint32_t limit,
                            void *context, limit_callback applied) noexcept
    -> std::expected<void, admission::error> {
  std::lock_guard lock(mutex_);

  if (closed_.load(std::memory_order_relaxed))
    return std::unexpected(admission::error::invalid_request);

  auto result = ledger_.try_set_core_limit(core, limit);
  if (result) {
    if (applied)
      applied(context, limit);

    signal_change();
  }

  return result;
}

bool fabric::aged(record const &entry) const noexcept {
  return entry.bypassed >= service_.bypass ||
         logical_now_ - entry.entered >= service_.age;
}

bool fabric::ranks_before(record const &left,
                          record const &right) const noexcept {
  auto const left_aged = aged(left);

  auto const right_aged = aged(right);
  if (left_aged != right_aged)
    return left_aged;
  if (left_aged)
    return publication_order_ - left.order > publication_order_ - right.order;

  auto const left_deadline = left.item.plan.deadline.value_or(tick::max());

  auto const right_deadline = right.item.plan.deadline.value_or(tick::max());
  if (left_deadline != right_deadline)
    return left_deadline < right_deadline;

  return left.item.priority > right.item.priority;
}

void fabric::inspect(readiness &state,
                     std::optional<pending_dispatch> committing,
                     bool allow_recall) noexcept {
  state = {};

  auto const traffic =
      ledger_.try_project_traffic(admission::accounting_time{logical_now_});
  if (!traffic)
    std::terminate();

  state.traffic.emplace(*traffic);
  auto &projected_traffic = *state.traffic;

  for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
    auto const representative = core_representative_[worker];
    if (representative != worker) {
      state.core[worker] = state.core[representative];
      continue;
    }

    auto const capacity = ledger_.try_available(lanes_[worker].core);
    if (!capacity)
      std::terminate();

    state.global = capacity->global;
    state.core[worker] = capacity->core;
  }

  if (committing) {
    if (!projected_traffic.try_spend(committing->plan, committing->grant))
      std::terminate();

    spend_permit(state, committing->core);
  }

  std::array<record *, admission::class_count> new_turns{};

  for (auto &candidate : slots_) {
    if (!candidate.entry || candidate.entry->active ||
        candidate.entry->retiring)
      continue;

    auto &entry = *candidate.entry;

    const auto deadline = entry.item.plan.deadline;

    const bool stopped = entry.stopped || (entry.item.bounded_stop &&
                                           entry.item.stop.stopping());
    if (stopped || (deadline && *deadline <= logical_now_)) {
      entry.result = stopped ? outcome::stopped : outcome::expired;
      entry.assessed = {status::sealed};

      continue;
    }
    if (deadline)
      earlier(state.wake, *deadline);
    // The fallback is statically legal. Core or global saturation says
    // nothing about placement on another lane or about the traffic budget.
    entry.assessed =
        ledger_.try_assess(entry.admitted_segment(), entry.fallback.core,
                           admission::accounting_time{logical_now_},
                           {entry.item.ready, true, true});

    auto const reason = entry.assessed.status;
    if ((committing || entry.item.grant) &&
        (reason == status::refill || reason == status::grant_return ||
         reason == status::core_permits || reason == status::global_permits ||
         reason == status::committed || reason == status::zero_rate ||
         reason == status::clock_range))
      entry.assessed =
          projected_traffic.assess(entry.item.plan, entry.item.grant);

    switch (entry.assessed.status) {
    case status::dependency:
      continue;
    case status::refill:
    case status::grant_return:
    case status::core_permits:
    case status::global_permits:
    case status::committed: {
      auto const cls = class_index(entry.item);
      auto *&turn = new_turns[cls];

      if (live_grants_ != 0 && !aged(entry) &&
          (entry.assessed.status == status::grant_return ||
           entry.assessed.status == status::refill) &&
          service_.age <= tick::max() - entry.entered)
        earlier(state.wake, entry.entered + service_.age);
      if (accumulation_[cls] == nullptr && aged(entry) &&
          std::ranges::any_of(entry.item.plan.charge,
                              [](auto charge) { return charge != 0; }) &&
          (turn == nullptr || ranks_before(entry, *turn)))
        turn = &entry;

      break;
    }
    default:
      // The ledger is exclusive to this fabric and every access holds mutex_.
      if (entry.assessed.status == status::contended)
        std::terminate();
      // A prospective commit can still miss its deadline. Its provisional
      // budget result may route a wake but cannot set another item's outcome.
      if (!committing)
        entry.result = outcome::rejected;

      break;
    }
  }

  for (std::size_t cls = 0; cls != new_turns.size(); ++cls) {
    if (new_turns[cls] != nullptr)
      accumulation_[cls] = new_turns[cls];
  }

  if (allow_recall && !committing && live_grants_ != 0) {
    bool recalled = false;

    for (auto *turn : accumulation_) {
      if (turn == nullptr || turn->active || turn->retiring ||
          (turn->assessed.status != status::grant_return &&
           turn->assessed.status != status::refill))
        continue;

      auto const result = ledger_.try_recall_conflicting(turn->item.plan);
      if (!result)
        std::terminate();

      recalled |= *result;
    }

    if (recalled) {
      inspect(state, {}, false);
      return;
    }
  }
  // Keep work already routed to a parked lane covered across subsequent
  // scans. A stopped/expired or otherwise displaced item releases the route
  // and its worker can reuse the already-issued wake.
  for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
    auto *payload = waiters_[worker].payload;
    if (payload == nullptr)
      continue;

    auto const &entry = payload->occupied();

    if (funded(entry) && state.global != 0 && state.core[worker] != 0 &&
        projected_traffic.try_spend(entry.item.plan, entry.item.grant)) {
      spend_permit(state, lanes_[worker].core);
    } else {
      release_wake(worker);
    }
  }

  for (auto &candidate : slots_) {
    if (!candidate.entry || candidate.entry->active ||
        candidate.entry->retiring)
      continue;

    auto &entry = *candidate.entry;

    if (entry.assessed.status == status::refill && accumulation_allows(entry))
      earlier(state.wake, entry.assessed.retry_at);
    if (entry.wake_worker || !funded(entry) || !aged(entry) ||
        projected_traffic.assess(entry.item.plan, entry.item.grant).status !=
            status::committed ||
        (state.turn != nullptr && !ranks_before(entry, state.turn->occupied())))
      continue;
    // Prefer a free compatible core serviced by a worker that is already
    // parked. If none are parked, preserve one place for the next eligible
    // driver. A saturated core does not claim unrelated global capacity.
    for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
      if (state.core[worker] == 0 || !matches(entry.item, lanes_[worker]))
        continue;

      state.turn = &candidate;

      state.turn_core = lanes_[worker].core;
      if (waiters_[worker].parked)
        break;
    }
  }
}

bool fabric::accumulation_allows(record const &entry) const noexcept {
  auto const *turn = accumulation_[class_index(entry.item)];

  return turn == nullptr || &entry == turn ||
         !conflicts(entry.item.plan.charge, turn->item.plan.charge);
}

bool fabric::funded(record const &entry) const noexcept {
  auto const reason = entry.assessed.status;

  return !entry.active && !entry.retiring &&
         (reason == status::committed || reason == status::core_permits ||
          reason == status::global_permits) &&
         accumulation_allows(entry);
}

bool fabric::control_ready(record const &entry, lane where) const noexcept {
  if (entry.active)
    return false;

  if (entry.retiring)
    return entry.retirement_submitted && entry.retirement_acknowledged &&
           (entry.result != outcome::value || matches(entry.item, where));

  auto const reason = entry.assessed.status;

  return reason != status::committed && reason != status::global_permits &&
         reason != status::core_permits && reason != status::refill &&
         reason != status::grant_return && reason != status::dependency;
}

bool fabric::runnable(record const &entry, std::size_t worker,
                      readiness const &current) const noexcept {
  if (current.global == 0 || current.core[worker] == 0 || entry.wake_worker ||
      !matches(entry.item, lanes_[worker]) || !funded(entry) ||
      current.traffic->assess(entry.item.plan, entry.item.grant).status !=
          status::committed)
    return false;

  if (current.turn == nullptr || &current.turn->occupied() == &entry)
    return true;

  return current.global > 1 &&
         (lanes_[worker].core != current.turn_core || current.core[worker] > 1);
}

auto fabric::select(std::size_t worker, readiness const &current) noexcept
    -> selection {
  auto const choose = [&current](slot *chosen) {
    auto const &item = chosen->occupied().item;

    auto const use_grant =
        item.grant && current.traffic->grant_funds(item.plan, *item.grant);

    return selection{chosen, true, use_grant ? item.grant : std::nullopt};
  };

  slot *control_work{};

  std::array<slot *, admission::class_count> fitting{};

  auto index = next_;
  for (std::size_t scanned = 0; scanned != slots_.size();
       ++scanned, index = (index + 1) % slots_.size()) {
    auto &candidate = slots_[index];

    if (!candidate.entry)
      continue;

    auto &entry = *candidate.entry;

    if (control_work == nullptr && control_ready(entry, lanes_[worker]))
      control_work = &candidate;
    if (!runnable(entry, worker, current))
      continue;

    auto const cls = class_index(entry.item);

    auto *best = fitting[cls];
    if (best == nullptr || ranks_before(entry, best->occupied()) ||
        (!aged(entry) && !ranks_before(best->occupied(), entry) &&
         index % lanes_.size() == worker &&
         static_cast<std::size_t>(best - slots_.data()) % lanes_.size() !=
             worker))
      fitting[cls] = &candidate;
  }

  if (control_work != nullptr && prefer_control_)
    return {control_work, false};

  if (current.turn != nullptr &&
      runnable(current.turn->occupied(), worker, current))
    return choose(current.turn);

  if (std::ranges::all_of(fitting,
                          [](slot *entry) { return entry == nullptr; }))
    return {control_work, false};
  for (unsigned round = 0; round != 2; ++round) {
    for (std::size_t offset = 0; offset != fitting.size(); ++offset) {
      auto const cls = (service_class_ + offset) % fitting.size();
      if (fitting[cls] != nullptr && remaining_[cls] != 0) {
        --remaining_[cls];
        service_class_ =
            remaining_[cls] != 0 ? cls : (cls + 1) % fitting.size();

        return choose(fitting[cls]);
      }
    }

    remaining_ = service_.weight;
  }

  std::terminate();
}

bool fabric::dispatch(selection selected, std::size_t worker,
                      std::unique_lock<std::mutex> &lock,
                      bool realtime) noexcept {
  auto &chosen = *selected.chosen;

  auto &entry = chosen.occupied();

  const auto where = lanes_[worker];

  if (selected.execute && entry.item.stop.requested &&
      !entry.item.bounded_stop) {
    // Keep this record claimed while polling outside both gates, then check
    // that admission still fits before attempting to commit.
    entry.active = true;

    lock.unlock();

    const bool stopped = entry.item.stop.stopping();

    lock.lock();

    entry.active = false;

    if (stopped || entry.stopped) {
      entry.result = outcome::stopped;
      selected.execute = false;
    } else {
      if (realtime)
        logical_now_ = steady_now();

      readiness current;

      inspect(current);
      if (!runnable(entry, worker, current)) {
        signal_change();
        return false;
      }

      selected.grant =
          entry.item.grant && current.traffic->grant_funds(entry.item.plan,
                                                           *entry.item.grant)
              ? entry.item.grant
              : std::nullopt;
    }
  }

  prefer_control_ = selected.execute;
  next_ =
      (static_cast<std::size_t>(&chosen - slots_.data()) + 1) % slots_.size();
  auto *&turn = accumulation_[class_index(entry.item)];

  if (turn == &entry)
    turn = nullptr;

  const auto queued = occupied_;

  const auto &observer = entry.item.observer;

  const auto observe = [&](work_transition transition,
                           admission::tick delay = {}) {
    if (observer.notify)
      observer.notify(observer.context, transition, entry.item.plan.charge,
                      queued, delay);
  };

  if (selected.execute) {
    for (auto &candidate : slots_) {
      if (candidate.entry && !candidate.entry->active &&
          candidate.entry->item.ready &&
          candidate.entry->bypassed < service_.bypass)
        ++candidate.entry->bypassed;
    }

    if (realtime)
      logical_now_ = steady_now();

    observe(work_transition::eligible, logical_now_ - entry.entered);
    // Hide the chosen item and account for its whole budget in wake routing
    // before commit. No scheduler scan runs after the ledger commits.
    entry.active = true;

    signal_change(
        pending_dispatch{where.core, entry.item.plan, selected.grant});
    if (realtime)
      logical_now_ = steady_now();

    auto const decision = ledger_.try_commit(
        entry.admitted_segment(), where.core,
        admission::accounting_time{logical_now_}, {true, true, true},
        selected.grant,
        entry.item.bounded_stop ? entry.item.stop : admission::stop_check{});

    if (decision.status == status::expired) {
      entry.result = outcome::expired;
      selected.execute = false;
    } else if (decision.status == status::sealed) {
      entry.result = outcome::stopped;
      selected.execute = false;
    } else if (decision.status != status::committed) {
      std::terminate();
    }
#if defined(SCHED_FLOW_PERF_OBS_02)
    if (decision.status == status::committed)
      perf_obs02::record(perf_obs02::event::segment_admissions);
#endif
  }
  if (selected.execute) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::dispatches);
#endif
    observe(work_transition::dispatched);

    publish_usage();

#if defined(SCHED_FLOW_PERF_OBS_02)
    auto *previous_phase =
        perf_obs02::set_phase(diagnostic_phase(entry.item.observer));
#endif
    lock.unlock();

    bool more{};

    bool stopped = entry.item.stop.stopping();
    if (!stopped) {
      observe(work_transition::started);

      if (entry.item.execute != nullptr)
        entry.item.execute(entry.item.context);
      else if (entry.item.step != nullptr) {
#if defined(SCHED_FLOW_PERF_OBS_02)
        perf_obs02::record(perf_obs02::event::segments);
#endif
        more = entry.item.step(entry.item.context);
      }

      observe(work_transition::ended);

      if (!entry.item.bounded_stop)
        stopped = entry.item.stop.stopping();
    }

#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::set_phase(previous_phase);
#endif

    lock.lock();

    if (realtime)
      logical_now_ = steady_now();

    if (stopped || entry.stopped ||
        (entry.item.bounded_stop && entry.item.stop.stopping()))
      entry.result = outcome::stopped;
    else if (entry.item.plan.deadline &&
             *entry.item.plan.deadline <= logical_now_)
      entry.result = outcome::expired;

    if (ledger_.try_settle(entry.admitted_segment()) != status::settled)
      std::terminate();

#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::segment_settlements);
#endif

    if (observer.on_settled)
      observer.on_settled(observer.context);

    if (more && entry.result == outcome::value) {
      entry.segment.reset();

      auto publisher = entry.control.try_publish();
      if (publisher.status() != control::admission::accepted)
        std::terminate();

      entry.segment.emplace(ledger_, publisher.take_work(), entry.item.plan);
      std::move(publisher).retire();

      entry.active = false;
      entry.entered = logical_now_;
      entry.order = publication_order_++;
      entry.bypassed = 0;

      signal_change();

      return true;
    }
  }

  if (!entry.retiring) {
    entry.active = false;
    entry.control.seal();

    auto drain = entry.control.try_take_drain();
    if (!drain)
      std::terminate();

    entry.segment.reset();

    if (entry.item.retire != nullptr) {
      entry.retiring = true;

      signal_change(); // The permit may have been released.
      lock.unlock();

      entry.item.retire(entry.item.context, std::move(*drain));

      lock.lock();

      entry.retirement_submitted = true;

      signal_change();

      return true;
    }

    std::move(*drain).complete();
  }

  auto finalizer = entry.control.try_take_finalizer();
  if (!finalizer)
    std::terminate();

  delivery completion{};
  entry.destination = &completion;

  std::move(*finalizer).deliver();

#if defined(SCHED_FLOW_PERF_OBS_02)
  auto *completion_phase = diagnostic_phase(entry.item.observer);
#endif
  chosen.entry.reset();

  --occupied_;
  ++delivering_;

  signal_change();

  lock.unlock();

#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::completions);
  if (completion.result == outcome::expired ||
      completion.result == outcome::rejected)
    perf_obs02::record(perf_obs02::event::errors);
#endif
#if defined(SCHED_FLOW_PERF_OBS_02)
  auto *previous_phase = perf_obs02::set_phase(completion_phase);
#endif
  completion.complete(completion.context, completion.result);
#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::set_phase(previous_phase);
#endif

  lock.lock();

  --delivering_;

  if (retired())
    signal_change();
  else
    publish_usage();

  return true;
}

void fabric::spend_permit(readiness &current, std::size_t core) const noexcept {
  --current.global;

  for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
    if (lanes_[worker].core == core)
      --current.core[worker];
  }
}

void fabric::release_wake(std::size_t worker) noexcept {
  auto *payload = std::exchange(waiters_[worker].payload, nullptr);
  if (payload != nullptr)
    payload->occupied().wake_worker.reset();
}

void fabric::signal_change(std::optional<pending_dispatch> committing,
                           wake_batch *wakes) noexcept {
  publish_usage();

  if (parked_ == 0)
    return;

  if (retired()) {
    for (auto &waiter : std::span(waiters_).first(lanes_.size())) {
      if (waiter.parked)
        notify_waiter(waiter, wakes);
    }

    return;
  }

  logical_now_ = steady_now(); // Only steady-clock run() registers waiters.
  if (occupied_ == 0) {
    if (!ledger_.try_advance(admission::accounting_time{logical_now_}))
      std::terminate();

    update_timer({}, wakes);

    return;
  }

  readiness spare;
  inspect(spare, committing);

  std::array<bool, max_lanes> assigned{};

  std::array<std::size_t, max_lanes> reusable;

  std::array<std::size_t, max_lanes> fresh;

  std::size_t reusable_count = 0;

  std::size_t fresh_count = 0;

  auto const start = wake_cursor_;
  for (std::size_t step = 0; step != lanes_.size(); ++step) {
    auto const worker = (start + step) % lanes_.size();
    auto const &waiting = waiters_[worker];

    if (!waiting.parked || waiting.payload != nullptr)
      continue;

    if (waiting.signaled)
      reusable[reusable_count++] = worker;
    else
      fresh[fresh_count++] = worker;
  }

  auto remaining = reusable_count + fresh_count;

  auto const assign = [&](bool control_only) {
    for (std::size_t offset = 0; offset != slots_.size() && remaining != 0;
         ++offset) {
      auto &candidate = slots_[(next_ + offset) % slots_.size()];

      if (!candidate.entry)
        continue;

      auto &entry = *candidate.entry;
      // Reuse a wake already in flight before issuing another. One wake is
      // assigned once per scan, with one available permit per useful entry.
      bool matched = false;

      for (bool signaled : {true, false}) {
        auto const &workers = signaled ? reusable : fresh;

        auto const count = signaled ? reusable_count : fresh_count;
        for (std::size_t step = 0; step != count; ++step) {
          auto const worker = workers[step];

          auto &waiting = waiters_[worker];
          if (assigned[worker])
            continue;

          auto const where = lanes_[worker];
          if (control_only ? !control_ready(entry, where)
                           : !runnable(entry, worker, spare))
            continue;

          assigned[worker] = true;
          --remaining;

          if (!waiting.signaled) {
            waiting.signaled = true;
            ++waiting.work_wakes;

            notify_waiter(waiting, wakes);

            wake_cursor_ = (worker + 1) % lanes_.size();
          }

          if (!control_only) {
            if (!spare.traffic->try_spend(entry.item.plan, entry.item.grant))
              std::terminate();

            spend_permit(spare, where.core);

            waiting.payload = &candidate;
            entry.wake_worker = worker;

            if (spare.turn == &candidate)
              spare.turn = nullptr;

            if (spare.global == 0)
              return;
          }

          matched = true;

          break;
        }

        if (matched)
          break;
      }
    }
  };
  if (remaining != 0)
    assign(true);
  if (remaining != 0 && spare.global != 0)
    assign(false);

  update_timer(spare.wake, wakes);
}

void fabric::notify_waiter(waiter &waiting, wake_batch *wakes) noexcept {
  if (wakes) {
    wakes->targets[wakes->count++] = &waiting;
    return;
  }
#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::fabric_notify_one_calls);
#endif
  waiting.changed.notify_one();
}

void fabric::update_timer(std::optional<tick> due, wake_batch *wakes) noexcept {
  auto const previous = timer_owner_;

  auto const old_due = timer_due_;

  timer_due_ = due;
  if (!due || (timer_owner_ && (!waiters_[*timer_owner_].parked ||
                                waiters_[*timer_owner_].signaled)))
    timer_owner_.reset();
  if (due && !timer_owner_) {
    for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
      if (waiters_[worker].parked && !waiters_[worker].signaled) {
        timer_owner_ = worker;
        break;
      }
    }
  }
  if (previous && previous != timer_owner_)
    notify_waiter(waiters_[*previous], wakes);
  if (timer_owner_ && (previous != timer_owner_ || due != old_due))
    notify_waiter(waiters_[*timer_owner_], wakes);
}

auto fabric::timer_for(std::size_t worker) const noexcept
    -> std::optional<tick> {
  return timer_owner_ == worker ? timer_due_ : std::nullopt;
}

void fabric::park(std::size_t worker, std::unique_lock<std::mutex> &lock,
                  bool maintenance) noexcept {
  auto &waiting = waiters_[worker];

  waiting.parked = true;
  ++parked_;

  signal_change();
  while (!waiting.signaled && !retired()) {
    auto const due = timer_for(worker);

    auto const changed = [&] {
      return waiting.signaled || retired() || timer_for(worker) != due;
    };
    if (due) {
      const auto horizon = std::chrono::duration_cast<std::chrono::nanoseconds>(
          clock::time_point::max() - epoch_);
      const auto delay = std::min(*due, *admission::to_tick(horizon));

      auto deadline = epoch_ + std::chrono::ceil<clock::duration>(
                                   std::chrono::nanoseconds(delay.count()));
      if (maintenance)
        deadline =
            std::min(deadline, clock::now() + std::chrono::milliseconds(10));

      if (!waiting.changed.wait_until(lock, deadline, changed))
        break;
    } else if (maintenance) {
      if (!waiting.changed.wait_for(lock, std::chrono::milliseconds(10),
                                    changed))
        break;
    } else {
      waiting.changed.wait(lock, changed);
    }
  }

#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::park_returns);
#endif
  waiting.parked = false;
  waiting.signaled = false;

  release_wake(worker);

  --parked_;
}

auto fabric::inspect_parking(std::size_t worker) noexcept -> parking {
  std::lock_guard lock(mutex_);

  if (worker >= lanes_.size())
    std::terminate();

  auto const &waiting = waiters_[worker];

  return {waiting.parked, waiting.work_wakes, timer_for(worker)};
}

bool fabric::retired() const noexcept {
  return closed_.load(std::memory_order_relaxed) && occupied_ == 0 &&
         delivering_ == 0 && live_grants_ == 0;
}

auto fabric::drive(std::size_t worker, tick now) noexcept -> drive_result {
  std::unique_lock lock(mutex_);
  return drive_locked(worker, now, lock, false);
}

auto fabric::drive_steady(std::size_t worker) noexcept -> drive_result {
  std::unique_lock lock(mutex_);
  return drive_locked(worker, steady_now(), lock, true);
}

auto fabric::drive_locked(std::size_t worker, tick now,
                          std::unique_lock<std::mutex> &lock,
                          bool realtime) noexcept -> drive_result {
  if (now < logical_now_ || worker >= lanes_.size())
    std::terminate();

  logical_now_ = now;

  readiness current;

  inspect(current);

  auto const action = select(worker, current);
  if (action.chosen != nullptr) {
    const bool progressed = dispatch(action, worker, lock, realtime);
    return {progressed, retired(), {}};
  }

  return {false, retired(), current.wake};
}

auto fabric::steady_now() const noexcept -> tick {
  return *admission::to_tick(
      std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() -
                                                           epoch_));
}

auto fabric::select_steady(std::size_t worker) noexcept -> selection {
  logical_now_ = steady_now();
  if (occupied_ == 0) {
    if (!ledger_.try_advance(admission::accounting_time{logical_now_}))
      std::terminate();

    return {};
  }

  readiness current;
  inspect(current);

  return select(worker, current);
}

void fabric::run(std::size_t worker) noexcept {
  std::unique_lock lock(mutex_);

  if (worker >= lanes_.size())
    std::terminate();
  while (!retired()) {
    auto const action = select_steady(worker);
    if (action.chosen != nullptr) {
      dispatch(action, worker, lock, true);
    } else {
      park(worker, lock);
    }
  }
}

void fabric::run(std::size_t worker, maintenance_hook hook) noexcept {
  if (!hook.run) {
    run(worker);
    return;
  }

  std::unique_lock lock(mutex_);

  if (worker >= lanes_.size())
    std::terminate();

  unsigned batch = 0;

  while (!retired()) {
    auto const action = select_steady(worker);
    if (action.chosen != nullptr) {
      dispatch(action, worker, lock, true);

      if (++batch < 16)
        continue;
    } else {
      park(worker, lock, true);
    }

    batch = 0;

    auto const available = ledger_.try_available(lanes_[worker].core);
    auto const free = available ? available->core : 0U;

    lock.unlock();

    hook.run(hook.context, worker, free);

    lock.lock();
  }

  lock.unlock();

  hook.run(hook.context, worker, 0);
}

} // namespace sched_flow::cpu::workers

#include "fabric.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace sched_flow::cpu::workers {
namespace {
using admission::status;
using admission::tick;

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
               service_policy service, tick now)
    : slots_(slots), lanes_(lanes), service_(service),
      remaining_(service.weight), logical_now_(now) {
  if (slots.empty() || slots.size() > max_slots || lanes.empty() ||
      lanes.size() > max_lanes || service.age == tick{} ||
      service.bypass == 0 ||
      std::ranges::find(service.weight, 0U) != service.weight.end() ||
      std::ranges::any_of(
          slots, [](slot const &item) { return item.entry.has_value(); }) ||
      std::ranges::any_of(
          lanes,
          [cores](lane worker) { return worker.core >= cores.size(); }) ||
      !ledger_.configure(policy, maximum, permits, cores, now))
    throw std::invalid_argument("invalid CPU worker fabric configuration");
}

fabric::~fabric() {
  if (occupied_ != 0 || delivering_ != 0)
    std::terminate();
}

bool fabric::matches(work const &item, lane where) noexcept {
  return (!item.core || *item.core == where.core) &&
         (item.view == placement::task || where.vector_allowed);
}

publication fabric::publish(work const &item, bool realtime) noexcept {
  if (closed_.load(std::memory_order_acquire))
    return publication::closed;
  std::unique_lock lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock())
    return publication::busy;
  if (closed_.load(std::memory_order_relaxed))
    return publication::closed;
  if (occupied_ == slots_.size())
    return publication::full;
  if (item.complete == nullptr || item.context == nullptr ||
      class_index(item) >= admission::class_count)
    return publication::invalid;
  auto const fallback = std::ranges::find_if(
      lanes_, [&item](lane worker) { return matches(item, worker); });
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
  publication_lane_ =
      (static_cast<std::size_t>(available - slots_.data()) + 1) % lanes_.size();
  available->entry.emplace(*this, ledger_, item, logical_now_, *fallback,
                           publication_order_++);
  ++occupied_;
  signal_change();
  return publication::accepted;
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
  signal_change();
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

auto fabric::select(std::size_t worker) noexcept -> selection {
  auto const where = lanes_[worker];
  selection result;
  slot *control_work{};
  std::array<slot *, admission::class_count> fitting{};
  std::array<record *, admission::class_count> new_turns{};
  std::size_t index = next_;
  for (std::size_t scanned = 0; scanned != slots_.size();
       ++scanned, index = (index + 1) % slots_.size()) {
    auto &candidate = slots_[index];
    if (!candidate.entry || candidate.entry->active)
      continue;
    auto &entry = *candidate.entry;
    if (entry.retiring) {
      if (entry.retirement_submitted && entry.retirement_acknowledged &&
          (entry.result != outcome::value || matches(entry.item, where)) &&
          control_work == nullptr)
        control_work = &candidate;
      continue;
    }
    const auto deadline = entry.item.plan.deadline;
    if (entry.stopped || (deadline && *deadline <= logical_now_)) {
      entry.result = entry.stopped ? outcome::stopped : outcome::expired;
      entry.assessed = {status::sealed};
      if (control_work == nullptr)
        control_work = &candidate;
      continue;
    }
    if (deadline)
      earlier(result.wake, *deadline);
    auto const compatible = matches(entry.item, where);
    auto const location = compatible ? where : entry.fallback;
    entry.assessed =
        ledger_.try_assess(entry.admitted_segment(), location.core,
                           admission::accounting_time{logical_now_},
                           {entry.item.ready, true, true});
    switch (entry.assessed.status) {
    case status::dependency:
    case status::core_permits:
      break;
    case status::refill: {
      earlier(result.wake, entry.assessed.retry_at);
      auto const cls = class_index(entry.item);
      auto *&turn = new_turns[cls];
      if (accumulation_[cls] == nullptr && aged(entry) &&
          (turn == nullptr || ranks_before(entry, *turn)))
        turn = &entry;
      break;
    }
    case status::global_permits:
    case status::committed:
      break;
    default:
      // The ledger is exclusive to this fabric and every access holds mutex_.
      if (entry.assessed.status == status::contended)
        std::terminate();
      entry.result = outcome::rejected;
      if (control_work == nullptr)
        control_work = &candidate;
      break;
    }
  }

  for (std::size_t cls = 0; cls != new_turns.size(); ++cls) {
    if (new_turns[cls] != nullptr)
      accumulation_[cls] = new_turns[cls];
  }
  if (control_work != nullptr && prefer_control_)
    return {control_work, false, {}};
  result.chosen = control_work;

  slot *permit_turn{};
  index = next_;
  for (std::size_t scanned = 0; scanned != slots_.size();
       ++scanned, index = (index + 1) % slots_.size()) {
    auto &candidate = slots_[index];
    if (!candidate.entry || candidate.entry->active ||
        candidate.entry->retiring)
      continue;
    auto &entry = *candidate.entry;
    if (entry.assessed.status != status::committed &&
        entry.assessed.status != status::global_permits)
      continue;
    auto const cls = class_index(entry.item);
    auto const *turn = accumulation_[cls];
    if (turn != nullptr && &entry != turn &&
        conflicts(entry.item.plan.charge, turn->item.plan.charge))
      continue;
    if (aged(entry) && (permit_turn == nullptr ||
                        ranks_before(entry, permit_turn->occupied())))
      permit_turn = &candidate;
    if (entry.assessed.status != status::committed ||
        !matches(entry.item, where))
      continue;
    auto *current = fitting[cls];
    if (current == nullptr || ranks_before(entry, current->occupied()) ||
        (!aged(entry) && !ranks_before(current->occupied(), entry) &&
         index % lanes_.size() == worker &&
         static_cast<std::size_t>(current - slots_.data()) % lanes_.size() !=
             worker))
      fitting[cls] = &candidate;
  }
  if (permit_turn != nullptr) {
    auto const &entry = permit_turn->occupied();
    if (entry.assessed.status == status::committed &&
        matches(entry.item, where))
      return {permit_turn, true, {}};
    return result;
  }
  if (std::ranges::all_of(fitting,
                          [](slot *entry) { return entry == nullptr; }))
    return result;

  for (unsigned round = 0; round != 2; ++round) {
    for (std::size_t offset = 0; offset != fitting.size(); ++offset) {
      auto const cls = (service_class_ + offset) % fitting.size();
      if (fitting[cls] != nullptr && remaining_[cls] != 0) {
        --remaining_[cls];
        service_class_ =
            remaining_[cls] != 0 ? cls : (cls + 1) % fitting.size();
        return {fitting[cls], true, {}};
      }
    }
    remaining_ = service_.weight;
  }
  std::terminate();
}

void fabric::dispatch(selection selected, lane where,
                      std::unique_lock<std::mutex> &lock,
                      bool realtime) noexcept {
  auto &chosen = *selected.chosen;
  auto &entry = chosen.occupied();
  prefer_control_ = selected.execute;
  next_ =
      (static_cast<std::size_t>(&chosen - slots_.data()) + 1) % slots_.size();
  auto *&turn = accumulation_[class_index(entry.item)];
  if (turn == &entry)
    turn = nullptr;

  if (selected.execute) {
    for (auto &candidate : slots_) {
      if (candidate.entry && !candidate.entry->active &&
          candidate.entry->item.ready &&
          candidate.entry->bypassed < service_.bypass)
        ++candidate.entry->bypassed;
    }
    if (realtime)
      logical_now_ = steady_now();
    auto const decision = ledger_.try_commit(
        entry.admitted_segment(), where.core,
        admission::accounting_time{logical_now_}, {true, true, true});
    if (decision.status == status::expired) {
      entry.result = outcome::expired;
      selected.execute = false;
    } else if (decision.status != status::committed) {
      std::terminate();
    }
  }
  if (selected.execute) {
    entry.active = true;
    lock.unlock();
    if (entry.item.execute != nullptr)
      entry.item.execute(entry.item.context);
    lock.lock();
    if (realtime)
      logical_now_ = steady_now();
    if (entry.stopped)
      entry.result = outcome::stopped;
    else if (entry.item.plan.deadline &&
             *entry.item.plan.deadline <= logical_now_)
      entry.result = outcome::expired;
    if (ledger_.try_settle(entry.admitted_segment()) != status::settled)
      std::terminate();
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
      return;
    }
    std::move(*drain).complete();
  }
  auto finalizer = entry.control.try_take_finalizer();
  if (!finalizer)
    std::terminate();
  delivery completion{};
  entry.destination = &completion;
  std::move(*finalizer).deliver();
  chosen.entry.reset();
  --occupied_;
  ++delivering_;
  signal_change();
  lock.unlock();
  completion.complete(completion.context, completion.result);
  lock.lock();
  --delivering_;
  if (retired())
    signal_change();
}

void fabric::signal_change() noexcept {
  ++generation_;
  changed_.notify_all();
}

bool fabric::retired() const noexcept {
  return closed_.load(std::memory_order_relaxed) && occupied_ == 0 &&
         delivering_ == 0;
}

auto fabric::drive(std::size_t worker, tick now) noexcept -> drive_result {
  std::unique_lock lock(mutex_);
  if (now < logical_now_ || worker >= lanes_.size())
    std::terminate();
  logical_now_ = now;
  auto const action = select(worker);
  if (action.chosen != nullptr) {
    dispatch(action, lanes_[worker], lock, false);
    return {true, retired(), {}};
  }
  return {false, retired(), action.wake};
}

auto fabric::steady_now() const noexcept -> tick {
  return *admission::to_tick(
      std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() -
                                                           epoch_));
}

void fabric::run(std::size_t worker) noexcept {
  std::unique_lock lock(mutex_);
  if (worker >= lanes_.size())
    std::terminate();
  while (!retired()) {
    logical_now_ = steady_now();
    auto const action = select(worker);
    auto const changed = [this, observed = generation_] {
      return generation_ != observed;
    };
    if (action.chosen != nullptr) {
      dispatch(action, lanes_[worker], lock, true);
    } else if (action.wake) {
      const auto horizon = std::chrono::duration_cast<std::chrono::nanoseconds>(
          clock::time_point::max() - epoch_);
      const auto delay = std::min(*action.wake, *admission::to_tick(horizon));
      changed_.wait_until(lock,
                          epoch_ + std::chrono::ceil<clock::duration>(
                                       std::chrono::nanoseconds(delay.count())),
                          changed);
    } else {
      changed_.wait(lock, changed);
    }
  }
}

} // namespace sched_flow::cpu::workers

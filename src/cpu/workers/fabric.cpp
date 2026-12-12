#include "fabric.hpp"

#if defined(SCHED_FLOW_PERF_OBS_02)
#include "../../memory/diagnostic/perf.hpp"
#endif

#include <algorithm>
#include <bit>
#include <exception>
#include <functional>
#include <new>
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

bool terminal_assessment(status reason) noexcept {
  switch (reason) {
  case status::committed:
  case status::global_permits:
  case status::core_permits:
  case status::refill:
  case status::grant_return:
  case status::dependency:
    return false;
  default:
    return true;
  }
}
} // namespace

slot::record::record(fabric &fabric_owner, slot &storage,
                     admission::ledger &ledger, work descriptor,
                     admission::tick entered_at, index fallback_lane,
                     std::uint64_t insertion_order) noexcept
    : owner(fabric_owner), storage(storage), item(descriptor),
      fallback(fallback_lane), entered(entered_at), order(insertion_order),
      static_assessment{!item.plan.deadline && !item.grant &&
                        (!item.bounded_stop || !item.stop.requested) &&
                        item.plan.charge == admission::traffic{}},
      control({this, &record::acknowledge}, {this, &record::transfer}, 1) {
  if (static_assessment)
    assessed = {item.ready ? status::committed : status::dependency};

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
  entry.owner.queue_retirement(entry.storage);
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
  identity_table_.front() = absent;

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

  if (!grants.holders.empty()) {
    try {
      grant_storage_ = std::make_unique<std::array<grant_scratch, 2>>();
    } catch (std::bad_alloc const &) {
      return;
    }
  }

  for (std::size_t worker = 0; worker != lanes_.size(); ++worker) {
    auto const prior = lanes_.first(worker);
    auto const same_core =
        std::ranges::find(prior, lanes_[worker].core, &lane::core);
    core_representative_[worker] =
        same_core == prior.end()
            ? worker
            : static_cast<std::size_t>(same_core - prior.begin());
    const auto representative = core_representative_[worker];
    core_groups_.insert(representative);

    core_lanes_[representative].insert(worker);
    if (cores_[lanes_[worker].core].limit() != 0) {
      useful_lanes_.insert(worker);
      if (lanes_[worker].vector_allowed)
        vector_lanes_.insert(worker);
    }
  }

  for (std::size_t i = 0; i != slots_.size(); ++i) {
    slots_[i].heads.fill(absent);
    slots_[i].first_free.fill(absent);
  }
  for (std::size_t i = 0; i != slots_.size(); ++i)
    return_free(static_cast<index>(i), i < reserved_slots_);

  identity_mask_ = std::bit_ceil(2 * slots_.size()) - 1;
  std::fill_n(identity_table_.begin(), identity_mask_ + 1, absent);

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

void fabric::match_lanes(lane_set &workers,
                         record const &entry) const noexcept {
  workers.retain(entry.item.view == placement::vector ? vector_lanes_
                                                      : useful_lanes_);

  if (entry.item.core)
    workers.retain(core_lanes_[core_representative_[entry.fallback]]);
}

template <std::size_t Capacity>
void fabric::bitmap<Capacity>::insert(std::size_t item) noexcept {
  const auto word = item / word_bits;
  const auto bit = std::uint64_t{1} << (item % word_bits);

  const auto flag = std::uint64_t{1} << word;
  if ((used_words & flag) == 0) {
    words[word] = bit;
    used_words |= flag;
  } else {
    words[word] |= bit;
  }
}

template <std::size_t Capacity>
void fabric::bitmap<Capacity>::erase(std::size_t item) noexcept {
  const auto word = item / word_bits;
  auto &bits = words[word];

  bits &= ~(std::uint64_t{1} << (item % word_bits));

  if (bits == 0)
    used_words &= ~(std::uint64_t{1} << word);
}

template <std::size_t Capacity>
bool fabric::bitmap<Capacity>::contains(std::size_t item) const noexcept {
  const auto word = item / word_bits;

  return ((used_words >> word) & 1U) != 0 &&
         ((words[word] >> (item % word_bits)) & 1U) != 0;
}

template <std::size_t Capacity>
auto fabric::bitmap<Capacity>::word(std::size_t index) const noexcept
    -> std::uint64_t {
  return ((used_words >> index) & 1U) != 0 ? words[index] : 0;
}

template <std::size_t Capacity>
bool fabric::bitmap<Capacity>::intersects(bitmap const &other) const noexcept {
  for (auto mask = used_words & other.used_words; mask != 0; mask &= mask - 1) {
    const auto word = std::countr_zero(mask);
    if ((words[word] & other.words[word]) != 0)
      return true;
  }

  return false;
}

template <std::size_t Capacity>
auto fabric::bitmap<Capacity>::next(std::size_t first) const noexcept -> index {
  if (first >= Capacity)
    return absent;

  const auto word = first / word_bits;

  auto used = used_words >> word;
  if ((used & 1U) != 0) {
    const auto bits = words[word] & (~std::uint64_t{0} << (first % word_bits));
    if (bits != 0)
      return static_cast<index>(word * word_bits + std::countr_zero(bits));
  }

  used &= ~std::uint64_t{1};
  if (used == 0)
    return absent;

  const auto next_word = word + std::countr_zero(used);

  return static_cast<index>(next_word * word_bits +
                            std::countr_zero(words[next_word]));
}

template <std::size_t Capacity>
void fabric::bitmap<Capacity>::retain(bitmap const &other) noexcept {
  used_words &= other.used_words;
  for (auto mask = used_words; mask != 0; mask &= mask - 1) {
    const auto word = std::countr_zero(mask);

    words[word] &= other.words[word];
    if (words[word] == 0)
      used_words &= ~(std::uint64_t{1} << word);
  }
}

template <std::size_t Capacity>
void fabric::bitmap<Capacity>::exclude(bitmap const &other) noexcept {
  for (auto mask = used_words & other.used_words; mask != 0; mask &= mask - 1) {
    const auto word = std::countr_zero(mask);

    words[word] &= ~other.words[word];
    if (words[word] == 0)
      used_words &= ~(std::uint64_t{1} << word);
  }
}

auto fabric::index_of(slot const &item) const noexcept -> index {
  return static_cast<index>(&item - slots_.data());
}

auto fabric::owner_of(index item) const noexcept -> std::size_t {
  return item % lanes_.size();
}

auto fabric::find_identity(void const *identity) noexcept -> record * {
  const auto i = identity_table_[identity_probe(identity)];
  return i == absent ? nullptr : &slots_[i].occupied();
}

std::size_t fabric::identity_bucket(void const *identity) const noexcept {
  std::uint64_t hash = std::hash<void const *>{}(identity);
  // Mix high address bits into the bucket bits for aligned contexts.
  hash ^= hash >> 33U;
  hash *= 0xff51afd7ed558ccdULL;

  return (hash ^ (hash >> 33U)) & identity_mask_;
}

std::size_t fabric::identity_probe(void const *identity) noexcept {
  auto bucket = identity_bucket(identity);
  for (std::size_t checked = 0; checked <= identity_mask_; ++checked) {
    const auto index = identity_table_[bucket];
    if (index == absent || slots_[index].occupied().item.context == identity)
      return bucket;

    bucket = (bucket + 1) & identity_mask_;
  }

  std::terminate(); // The table is at most half occupied.
}

void fabric::erase_identity(void const *identity) noexcept {
  auto gap = identity_probe(identity);

  auto bucket = (gap + 1) & identity_mask_;
  for (std::size_t checked = 0; checked <= identity_mask_; ++checked) {
    const auto index = identity_table_[bucket];
    if (index == absent) {
      identity_table_[gap] = absent;
      return;
    }

    const auto home = identity_bucket(slots_[index].occupied().item.context);
    if (((gap - home) & identity_mask_) < ((bucket - home) & identity_mask_)) {
      identity_table_[gap] = index;
      gap = bucket;
    }

    bucket = (bucket + 1) & identity_mask_;
  }

  std::terminate();
}

auto fabric::choose_free(work const &item) const noexcept -> index {
  const auto fallback = free_[item.reserved].next();
  if (fallback == absent)
    return absent;

  const auto owners = std::min(slots_.size(), lanes_.size());

  auto home = publication_lane_ < owners ? publication_lane_ : 0;
  for (std::size_t i = 0; i != owners; ++i) {
    const auto available = slots_[home].first_free[item.reserved];
    if (available != absent && matches(item, lanes_[home]))
      return available;
    if (++home == owners)
      home = 0;
  }

  return fallback;
}

void fabric::take_free(index item, bool reserved) noexcept {
  auto &available = free_[reserved];

  available.erase(item);

  auto &first = slots_[owner_of(item)].first_free[reserved];
  if (first != item)
    return;

  first = absent;

  const auto end = reserved ? reserved_slots_ : slots_.size();
  for (auto i = item + lanes_.size(); i < end; i += lanes_.size()) {
    if (available.contains(static_cast<index>(i))) {
      first = static_cast<index>(i);
      break;
    }
  }
}

void fabric::return_free(index item, bool reserved) noexcept {
  free_[reserved].insert(item);
  auto &first = slots_[owner_of(item)].first_free[reserved];
  first = std::min(first, item);
}

auto fabric::pending_queue(record const &entry) noexcept -> queue {
  if (!entry.item.ready)
    return entry.item.plan.deadline ||
                   (entry.item.bounded_stop && entry.item.stop.requested)
               ? queue::dependency_check
               : queue::dependency;

  return entry.item.view == placement::task ? queue::task : queue::vector;
}

auto fabric::queued(queue kind) const noexcept -> index_set const & {
  return scheduled_[static_cast<std::size_t>(kind)];
}

auto fabric::next_pending(std::size_t first, bool vector) const noexcept
    -> index {
  const auto task = queued(queue::task).next(first);
  return vector ? std::min(task, queued(queue::vector).next(first)) : task;
}

void fabric::index_placement(index item, record const &entry,
                             bool insert) noexcept {
  if (!entry.item.core || core_groups_.next(1) == absent)
    return;

  const auto group = core_representative_[entry.fallback];

  const auto update = [item, insert](index_set &set) {
    if (insert)
      set.insert(item);
    else
      set.erase(item);
  };

  update(core_bound_);
  for (auto bits = group; bits != 0; bits &= bits - 1)
    update(placement_bits_[std::countr_zero(bits)]);
}

void fabric::compatible_pending(index_set &result,
                                std::size_t worker) const noexcept {
  const auto &tasks = queued(queue::task);
  const auto &vectors = queued(queue::vector);

  const bool vector_allowed = lanes_[worker].vector_allowed;
  const auto group = core_representative_[worker];

  const auto used =
      tasks.used_words | (vector_allowed ? vectors.used_words : 0);
  for (auto words = used; words != 0; words &= words - 1) {
    const auto index = static_cast<unsigned>(std::countr_zero(words));
    const auto pending =
        tasks.word(index) | (vector_allowed ? vectors.word(index) : 0);
    const auto bound = pending & core_bound_.word(index);

    auto compatible = bound;
    for (std::size_t bit = 0; bit != placement_bits_.size() && compatible;
         ++bit) {
      const auto set = placement_bits_[bit].word(index);
      compatible &= (group & (std::size_t{1} << bit)) ? set : ~set;
    }

    const auto selected = (pending & ~bound) | compatible;
    if (selected) {
      result.words[index] = selected;
      result.used_words |= std::uint64_t{1} << index;
    }
  }
}

void fabric::set_queue(slot &item, queue destination) noexcept {
  auto &entry = item.occupied();

  const auto previous = entry.membership;
  if (previous == destination)
    return;

  const auto i = index_of(item);

  auto &owner = slots_[owner_of(i)];
  if (previous == queue::none || destination == queue::none)
    index_placement(i, entry, previous == queue::none);

  const bool was_assessable = previous < queue::dependency;

  const bool is_assessable = destination < queue::dependency;
  if (was_assessable != is_assessable) {
    if (is_assessable) {
      assessable_.insert(i);
      if (!entry.static_assessment && !entry.retiring)
        assessment_required_.insert(i);

      if (entry.item.ready && !entry.retiring)
        resume_bypass(entry);
    } else {
      assessable_.erase(i);
      if (!entry.static_assessment && !entry.retiring)
        assessment_required_.erase(i);

      if (entry.item.ready && !entry.retiring)
        pause_bypass(entry);
    }
  }

  if (previous < queue::claimed) {
    const auto kind = static_cast<std::size_t>(previous);
    if (item.previous == absent)
      owner.heads[kind] = item.next;
    else
      slots_[item.previous].next = item.next;
    if (item.next != absent)
      slots_[item.next].previous = item.previous;

    scheduled_[kind].erase(i);

    item.previous = item.next = absent;
  }

  if (entry.wake_worker)
    release_wake(*entry.wake_worker);

  entry.membership = destination;
  if (destination < queue::claimed) {
    const auto kind = static_cast<std::size_t>(destination);

    item.next = std::exchange(owner.heads[kind], i);
    if (item.next != absent)
      slots_[item.next].previous = i;

    scheduled_[kind].insert(i);
  }
}

void fabric::queue_retirement(slot &item) noexcept {
  const auto &entry = item.occupied();

  if (entry.retirement_submitted && entry.retirement_acknowledged)
    set_queue(item, queue::control);
}

void fabric::mark_stopped(record &entry) noexcept {
  entry.stopped = true;
  entry.control.seal();

  if (entry.membership != queue::claimed) {
    entry.result = outcome::stopped;
    entry.assessed = {status::sealed};
    set_queue(entry.storage, queue::control);
  }
}

publication fabric::publish(work const &item, bool realtime) noexcept {
#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::queue_attempts);
#endif
  if (closed_.load(std::memory_order_acquire))
    return publication::closed;

  std::unique_lock lock(mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    if (realtime) {
      auto const result = try_ingress(item);
      if (result != publication::busy)
        return result;
    }
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::queue_busy);
#endif
    return publication::busy;
  }

  auto const result = reserve_publication(item, realtime, false);
  if (result == publication::accepted)
    signal_change_and_unlock(lock);

  return result;
}

publication fabric::try_ingress(work const &item) noexcept {
  if (ingress_window_.load(std::memory_order_relaxed) == ingress_window::shut)
    return publication::busy;

  std::unique_lock lock(ingress_mutex_, std::try_to_lock);
  if (!lock.owns_lock())
    return publication::busy;

  auto expected = ingress_window::open;
  if (!ingress_window_.compare_exchange_strong(
          expected, ingress_window::pending, std::memory_order_acq_rel) &&
      expected != ingress_window::pending)
    return publication::busy;

  return reserve_publication(item, true, true);
}

publication fabric::reserve_publication(work const &item, bool realtime,
                                        bool staged) noexcept {
  if (closed_.load(std::memory_order_relaxed))
    return publication::closed;

  if (application_cancelled_ && !item.reserved)
    return publication::closed;

  if (occupied_ + ingress_count_ == slots_.size()) {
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

  const auto fallback_index = static_cast<index>(fallback - lanes_.begin());

  const auto entered = realtime ? steady_now() : logical_now_;
  if (!staged)
    logical_now_ = entered;

  const auto identity_slot = identity_probe(item.context);
  if (identity_table_[identity_slot] != absent)
    return publication::invalid;

  const auto available = choose_free(item);
  if (available == absent) {
#if defined(SCHED_FLOW_PERF_OBS_02)
    perf_obs02::record(perf_obs02::event::queue_full);
#endif
    return publication::full;
  }

  publication_lane_ = (owner_of(available) + 1) % lanes_.size();
  auto &storage = slots_[available];
  take_free(available, item.reserved);
  const auto order = publication_order_ + ingress_count_;
#if defined(SCHED_FLOW_PERF_OBS_02)
  auto observed = item;
  if (auto *phase = perf_obs02::current_phase();
      phase && !observed.observer.notify && !observed.observer.on_settled) {
    observed.observer = {phase, &diagnostic_notify, &diagnostic_settled};
    perf_obs02::mark_first(phase, perf_obs02::phase_point::queue);
  }
  storage.entry.emplace(*this, storage, ledger_, observed, entered,
                        fallback_index, order);
#else
  storage.entry.emplace(*this, storage, ledger_, item, entered, fallback_index,
                        order);
#endif

  identities_.insert(available);
  identity_table_[identity_slot] = available;

  if (staged) {
    if (ingress_tail_ == absent)
      ingress_head_ = available;
    else
      slots_[ingress_tail_].next = available;

    ingress_tail_ = available;
    ++ingress_count_;
  } else {
    set_queue(storage, pending_queue(storage.occupied()));

    ++publication_order_;
    ++occupied_;
  }

#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::queue_accepted);
#endif

  return publication::accepted;
}

bool fabric::adopt_ingress(index_set &adopted) noexcept {
  if (ingress_window_.exchange(ingress_window::shut,
                               std::memory_order_acq_rel) !=
      ingress_window::pending)
    return false;

  // A producer that observed pending holds this gate through publication.
  // Closing first prevents new reservations while the scheduled queues adopt
  // the existing ingress FIFO.
  std::lock_guard lock(ingress_mutex_);

  const auto count = std::exchange(ingress_count_, 0);

  ingress_tail_ = absent;
  for (auto i = std::exchange(ingress_head_, absent); i != absent;) {
    auto &storage = slots_[i];
    i = std::exchange(storage.next, absent);
    set_queue(storage, pending_queue(storage.occupied()));
    adopted.insert(index_of(storage));
  }

  occupied_ += count;
  publication_order_ += count;

  return count != 0;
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
  std::unique_lock lock(mutex_);

  auto *entry = find_identity(identity);
  if (entry == nullptr || entry->membership == queue::claimed ||
      entry->retiring)
    return false;
  if (!entry->item.ready && entry->membership < queue::dependency)
    resume_bypass(*entry);

  entry->item.ready = true;
  if (entry->static_assessment && !entry->stopped)
    entry->assessed = {status::committed};
  if (entry->membership == queue::dependency ||
      entry->membership == queue::dependency_check)
    set_queue(entry->storage, pending_queue(*entry));

  signal_change_and_unlock(lock);

  return true;
}

bool fabric::stop(void const *identity) noexcept {
  std::unique_lock lock(mutex_);

  auto *entry = find_identity(identity);
  if (entry == nullptr || entry->retiring)
    return false;

  mark_stopped(*entry);
  signal_change_and_unlock(lock);

  return true;
}

void fabric::finish() noexcept {
  std::unique_lock lock(mutex_);
  closed_.store(true, std::memory_order_release);

  if (live_grants_ != 0 && !ledger_.try_recall_grants())
    std::terminate();

  signal_change_and_unlock(lock);
}

void fabric::cancel_application() noexcept {
  std::unique_lock lock(mutex_);

  if (application_cancelled_)
    return;

  application_cancelled_ = true;

  for (auto i = identities_.next(); i != absent; i = identities_.next(i + 1)) {
    auto &entry = slots_[i].occupied();

    if (!entry.item.reserved && !entry.retiring)
      mark_stopped(entry);
  }

  signal_change_and_unlock(lock);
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
  return entry.bypass <= bypass_epoch_ ||
         (logical_now_ >= entry.entered &&
          logical_now_ - entry.entered >= service_.age);
}

unsigned fabric::bypass_count(record const &entry) const noexcept {
  if (entry.bypass >= slot::paused_bypass)
    return static_cast<unsigned>(entry.bypass - slot::paused_bypass);

  if (entry.bypass <= bypass_epoch_)
    return service_.bypass;

  return service_.bypass - static_cast<unsigned>(entry.bypass - bypass_epoch_);
}

void fabric::resume_bypass(record &entry) const noexcept {
  if (entry.bypass != 0)
    entry.bypass =
        bypass_epoch_ + service_.bypass - (entry.bypass - slot::paused_bypass);
}

void fabric::pause_bypass(record &entry) const noexcept {
  entry.bypass = entry.bypass <= bypass_epoch_
                     ? 0
                     : slot::paused_bypass + bypass_count(entry);
}

void fabric::rebase_bypass() noexcept {
  // Subtract the same origin from every running threshold. Paused counts
  // are independent of the epoch, including records in staged ingress.
  for (auto i = assessable_.next(); i != absent; i = assessable_.next(i + 1)) {
    auto &bypass = slots_[i].occupied().bypass;

    if (bypass < slot::paused_bypass)
      bypass = bypass > bypass_epoch_ ? bypass - bypass_epoch_ : 0;
  }

  bypass_epoch_ = 0;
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

void fabric::prepare_readiness(readiness &state,
                               std::optional<pending_dispatch> committing,
                               bool full) noexcept {
  if (live_grants_ != 0 && !state.scratch) {
    auto scratch =
        std::ranges::find(*grant_storage_, false, &grant_scratch::borrowed);
    if (scratch == grant_storage_->end())
      std::terminate();

    scratch->borrowed = true;
    state.scratch.reset(&*scratch);
  }

  admission::ledger::assessment_session session{
      ledger_, admission::accounting_time{logical_now_}};

  auto &projected_traffic = state.traffic;

  if (!session.project_traffic(projected_traffic,
                               state.scratch ? &state.scratch->data : nullptr))
    std::terminate();

  state.projected = true;

  for (auto worker = core_groups_.next(); worker != absent;
       worker = core_groups_.next(worker + 1)) {
    auto const capacity = session.available(lanes_[worker].core);
    if (!capacity)
      std::terminate();

    state.global = capacity->global;
    state.core[worker] = capacity->core;
  }

  if (committing) {
    if (!projected_traffic.try_spend(committing->plan, committing->grant))
      std::terminate();

    spend_permit(state, committing->worker);
  }

  std::array<record *, admission::class_count> new_turns{};

  const auto &required = full ? assessable_ : assessment_required_;

  for (auto i = required.next(); i != absent; i = required.next(i + 1)) {
    auto &candidate = slots_[i];

    auto &entry = candidate.occupied();

    if (entry.retiring)
      continue;

    const auto deadline = entry.item.plan.deadline;

    const bool stopped = entry.stopped || (entry.item.bounded_stop &&
                                           entry.item.stop.stopping());
    if (stopped || (deadline && *deadline <= logical_now_)) {
      entry.result = stopped ? outcome::stopped : outcome::expired;
      entry.assessed = {status::sealed};

      set_queue(candidate, queue::control);

      continue;
    }
    if (deadline)
      earlier(state.wake, *deadline);

    if (!entry.item.ready) {
      entry.assessed = {status::dependency};
      continue;
    }

    // The fallback is statically legal. Core or global saturation says
    // nothing about placement on another lane or about the traffic budget.
    entry.assessed =
        session.assess(entry.admitted_segment(), lanes_[entry.fallback].core,
                       {true, true, true});

    auto const reason = entry.assessed.status;
    if ((committing || entry.item.grant) &&
        (reason == status::refill || reason == status::grant_return ||
         reason == status::core_permits || reason == status::global_permits ||
         reason == status::committed || reason == status::zero_rate ||
         reason == status::clock_range))
      entry.assessed =
          projected_traffic.assess(entry.item.plan, entry.item.grant);

    const bool terminal = terminal_assessment(entry.assessed.status);
    if (!committing) {
      set_queue(candidate, terminal ? queue::control : pending_queue(entry));
    } else if (terminal && entry.membership != queue::control) {
      state.extra_control.insert(i);
    } else if (!terminal && entry.membership == queue::control) {
      state.extra_payload.insert(i);
    }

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
}

bool fabric::prepare_incremental_readiness(readiness &state,
                                           index_set const &adopted) noexcept {
  if (!state.projected)
    std::terminate();

  auto const &projected_traffic = state.traffic;

  std::array<record *, admission::class_count> new_turns{};

  if (adopted.intersects(assessment_required_)) {
    // Recall acquires the ledger gate after the adopted records are classified.
    admission::ledger::assessment_session session{
        ledger_, admission::accounting_time{logical_now_}};

    for (auto i = adopted.next(); i != absent; i = adopted.next(i + 1)) {
      if (!assessment_required_.contains(i))
        continue;

      auto &candidate = slots_[i];

      auto &entry = candidate.occupied();

      const auto deadline = entry.item.plan.deadline;

      const bool stopped = entry.stopped || (entry.item.bounded_stop &&
                                             entry.item.stop.stopping());
      if (stopped || (deadline && *deadline <= logical_now_)) {
        entry.result = stopped ? outcome::stopped : outcome::expired;
        entry.assessed = {status::sealed};

        set_queue(candidate, queue::control);

        continue;
      }
      if (deadline)
        earlier(state.wake, *deadline);

      if (!entry.item.ready) {
        entry.assessed = {status::dependency};
        continue;
      }

      entry.assessed =
          session.assess(entry.admitted_segment(), lanes_[entry.fallback].core,
                         {true, true, true});

      auto const reason = entry.assessed.status;
      if (entry.item.grant &&
          (reason == status::refill || reason == status::grant_return ||
           reason == status::core_permits || reason == status::global_permits ||
           reason == status::committed || reason == status::zero_rate ||
           reason == status::clock_range))
        entry.assessed =
            projected_traffic.assess(entry.item.plan, entry.item.grant);

      const bool terminal = terminal_assessment(entry.assessed.status);
      set_queue(candidate, terminal ? queue::control : pending_queue(entry));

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
        if (entry.assessed.status == status::contended)
          std::terminate();

        entry.result = outcome::rejected;

        break;
      }
    }
  }

  for (std::size_t cls = 0; cls != new_turns.size(); ++cls) {
    if (new_turns[cls] != nullptr)
      accumulation_[cls] = new_turns[cls];
  }

  if (live_grants_ != 0) {
    bool recalled{};

    for (auto *turn : new_turns) {
      if (turn == nullptr || (turn->assessed.status != status::grant_return &&
                              turn->assessed.status != status::refill))
        continue;

      auto const result = ledger_.try_recall_conflicting(turn->item.plan);
      if (!result)
        std::terminate();

      recalled |= *result;
    }

    if (recalled)
      return true;
  }

  for (auto i = adopted.next(); i != absent; i = adopted.next(i + 1)) {
    auto &candidate = slots_[i];

    auto &entry = candidate.occupied();

    if (entry.assessed.status == status::refill && accumulation_allows(entry))
      earlier(state.wake, entry.assessed.retry_at);
    if (entry.wake_worker || !aged(entry) || !funded(entry) ||
        !traffic_fits(entry, state) ||
        (state.turn != nullptr && !ranks_before(entry, state.turn->occupied())))
      continue;

    auto matching = useful_lanes_;

    match_lanes(matching, entry);
    for (auto worker = matching.next(); worker != absent;
         worker = matching.next(worker + 1)) {
      if (core_permits(state, worker) == 0)
        continue;

      state.turn = &candidate;

      state.turn_core = lanes_[worker].core;
      if (parked_lanes_.contains(worker))
        break;
    }
  }

  return false;
}

void fabric::inspect(readiness &state,
                     std::optional<pending_dispatch> committing,
                     bool allow_recall) noexcept {
  state.wake.reset();
  state.turn = nullptr;
  state.extra_control.clear();
  state.extra_payload.clear();

  prepare_readiness(state, committing);
  if (allow_recall && !committing && live_grants_ != 0) {
    bool recalled = false;

    for (auto *turn : accumulation_) {
      if (turn == nullptr || turn->membership == queue::claimed ||
          turn->retiring ||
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
  auto &projected_traffic = state.traffic;

  for (auto worker = reserved_lanes_.next(); worker != absent;
       worker = reserved_lanes_.next(worker + 1)) {
    auto *payload = waiters_[worker].payload;
    auto const &entry = payload->occupied();

    if (funded(entry) && state.global != 0 &&
        core_permits(state, worker) != 0 &&
        (entry.static_assessment ||
         projected_traffic.try_spend(entry.item.plan, entry.item.grant))) {
      spend_permit(state, worker);
    } else {
      release_wake(worker);
    }
  }

  const auto pending = [&](std::size_t first) {
    return std::min(next_pending(first), state.extra_payload.next(first));
  };
  for (auto i = pending(0); i != absent; i = pending(i + 1)) {
    auto &candidate = slots_[i];

    auto &entry = candidate.occupied();

    if (entry.assessed.status == status::refill && accumulation_allows(entry))
      earlier(state.wake, entry.assessed.retry_at);
    if (entry.wake_worker || !aged(entry) || !funded(entry) ||
        !traffic_fits(entry, state) ||
        (state.turn != nullptr && !ranks_before(entry, state.turn->occupied())))
      continue;
    // Prefer a free compatible core serviced by a worker that is already
    // parked. If none are parked, preserve one place for the next eligible
    // driver. A saturated core does not claim unrelated global capacity.
    auto matching = useful_lanes_;

    match_lanes(matching, entry);
    for (auto worker = matching.next(); worker != absent;
         worker = matching.next(worker + 1)) {
      if (core_permits(state, worker) == 0)
        continue;

      state.turn = &candidate;

      state.turn_core = lanes_[worker].core;
      if (parked_lanes_.contains(worker))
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

  return entry.membership != queue::claimed && !entry.retiring &&
         (reason == status::committed || reason == status::core_permits ||
          reason == status::global_permits) &&
         (entry.static_assessment || accumulation_allows(entry));
}

bool fabric::traffic_fits(record const &entry,
                          readiness const &current) noexcept {
  return entry.static_assessment ||
         current.traffic.assess(entry.item.plan, entry.item.grant).status ==
             status::committed;
}

bool fabric::control_ready(record const &entry, lane where) const noexcept {
  if (entry.membership == queue::claimed)
    return false;

  if (entry.retiring)
    return entry.retirement_submitted && entry.retirement_acknowledged &&
           (entry.result != outcome::value || matches(entry.item, where));

  return terminal_assessment(entry.assessed.status);
}

bool fabric::payload_ready(record const &entry,
                           readiness const &current) const noexcept {
  return !entry.wake_worker && funded(entry) && traffic_fits(entry, current);
}

bool fabric::permit_available(record const &entry, std::size_t worker,
                              readiness const &current) const noexcept {
  if (current.global == 0 || core_permits(current, worker) == 0)
    return false;

  if (current.turn == nullptr || &current.turn->occupied() == &entry)
    return true;

  return current.global > 1 && (lanes_[worker].core != current.turn_core ||
                                core_permits(current, worker) > 1);
}

bool fabric::runnable(record const &entry, std::size_t worker,
                      readiness const &current) const noexcept {
  return permit_available(entry, worker, current) &&
         matches(entry.item, lanes_[worker]) && payload_ready(entry, current);
}

auto fabric::select(std::size_t worker, readiness const &current) noexcept
    -> selection {
  auto const choose = [&current](slot *chosen) {
    auto const &item = chosen->occupied().item;

    auto const use_grant =
        item.grant && current.traffic.grant_funds(item.plan, *item.grant);

    return selection{.chosen = chosen,
                     .execute = true,
                     .grant = use_grant ? item.grant : std::nullopt};
  };

  slot *control_work{};

  for (bool wrapped : {false, true}) {
    const auto end = wrapped ? next_ : slots_.size();

    const auto &control = queued(queue::control);
    for (auto i = control.next(wrapped ? 0 : next_); i < end;
         i = control.next(i + 1)) {
      if (control_ready(slots_[i].occupied(), lanes_[worker])) {
        control_work = &slots_[i];
        break;
      }
    }

    if (control_work != nullptr)
      break;
  }

  if (control_work != nullptr && prefer_control_)
    return {control_work, false};
  if (current.global == 0 || core_permits(current, worker) == 0)
    return {control_work, false};
  if (current.turn != nullptr &&
      runnable(current.turn->occupied(), worker, current))
    return choose(current.turn);

  std::array<slot *, admission::class_count> fitting{};

  const bool vector = lanes_[worker].vector_allowed;

  index_set compatible;

  const bool filter_placement = !core_bound_.empty();
  if (filter_placement)
    compatible_pending(compatible, worker);

  const auto next_candidate = [&](std::size_t start) {
    return filter_placement ? compatible.next(start)
                            : next_pending(start, vector);
  };

  for (bool wrapped : {false, true}) {
    const auto end = wrapped ? next_ : slots_.size();
    for (auto i = next_candidate(wrapped ? 0 : next_); i < end;
         i = next_candidate(i + 1)) {
      auto &candidate = slots_[i];

      auto &entry = candidate.occupied();

      if (!permit_available(entry, worker, current) ||
          !payload_ready(entry, current))
        continue;

      auto *&best = fitting[class_index(entry.item)];

      if (best == nullptr || ranks_before(entry, best->occupied()) ||
          (!aged(entry) && !ranks_before(best->occupied(), entry) &&
           owner_of(i) == worker && owner_of(index_of(*best)) != worker))
        best = &candidate;
    }
  }

  if (std::ranges::all_of(fitting,
                          [](slot *entry) { return entry == nullptr; }))
    return {control_work, false};
  for (unsigned round = 0; round != 2; ++round) {
    for (std::size_t offset = 0; offset != fitting.size(); ++offset) {
      auto const cls = (service_class_ + offset) % fitting.size();
      if (fitting[cls] != nullptr && remaining_[cls] != 0) {
        charge_service_turn(cls);
        return choose(fitting[cls]);
      }
    }

    remaining_ = service_.weight;
  }

  std::terminate();
}

void fabric::charge_service_turn(std::size_t cls) noexcept {
  if (remaining_[cls] == 0)
    remaining_ = service_.weight;

  --remaining_[cls];
  service_class_ =
      remaining_[cls] != 0 ? cls : (cls + 1) % admission::class_count;
}

bool fabric::try_continue_segment(record &entry, std::size_t worker) noexcept {
  // The slot stays claimed between segments. With no other occupied slot
  // there can be no pending control, accumulation turn, or payload wake.
  if (entry.item.view != placement::vector || occupied_ != 1 ||
      delivering_ != 0 || live_grants_ != 0 || entry.item.grant ||
      closed_.load(std::memory_order_relaxed) ||
      (entry.item.stop.requested && !entry.item.bounded_stop))
    return false;

  logical_now_ = steady_now();
  if (aged(entry))
    return false;

  const auto where = lanes_[worker];
  const auto decision =
      ledger_.try_commit(entry.admitted_segment(), where.core,
                         admission::accounting_time{logical_now_},
                         {entry.item.ready, true, matches(entry.item, where)},
                         {}, entry.item.stop);

  if (decision.status != status::committed)
    return false;

  charge_service_turn(class_index(entry.item));
#if defined(SCHED_FLOW_PERF_OBS_02)
  perf_obs02::record(perf_obs02::event::segment_admissions);
#endif
  return true;
}

unsigned fabric::dispatch(selection selected, std::size_t worker,
                          std::unique_lock<std::mutex> &lock, bool realtime,
                          unsigned turn_budget) noexcept {
  auto &chosen = *selected.chosen;

  auto &entry = chosen.occupied();

  const auto where = lanes_[worker];

  unsigned turns = 1;

  if (selected.execute && entry.item.stop.requested &&
      !entry.item.bounded_stop) {
    // Keep this record claimed while polling outside both gates, then check
    // that admission still fits before attempting to commit.
    set_queue(chosen, queue::claimed);
    // Adoption transferred wake responsibility from the staged publishers.
    if (selected.adopted_ingress)
      signal_change();

    lock.unlock();

    const bool stopped = entry.item.stop.stopping();

    lock.lock();

    if (stopped || entry.stopped) {
      entry.result = outcome::stopped;
      selected.execute = false;
    } else {
      set_queue(chosen, pending_queue(entry));
      if (realtime)
        logical_now_ = steady_now();

      readiness current;

      inspect(current);
      if (!runnable(entry, worker, current)) {
        signal_change();
        return 0;
      }

      selected.grant =
          entry.item.grant && current.traffic.grant_funds(entry.item.plan,
                                                          *entry.item.grant)
              ? entry.item.grant
              : std::nullopt;
    }
  }

  prefer_control_ = selected.execute;

  const auto chosen_index = index_of(chosen);
  next_ = (chosen_index + 1) % slots_.size();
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
    // Include the selected record until it is claimed. This is an attempt,
    // even if the authoritative commit below expires or stops the work.
    if (bypass_epoch_ == last_bypass_epoch) [[unlikely]]
      rebase_bypass();

    ++bypass_epoch_;

    if (realtime)
      logical_now_ = steady_now();

    observe(work_transition::eligible, logical_now_ >= entry.entered
                                           ? logical_now_ - entry.entered
                                           : tick{});
    // Hide the chosen item and account for its whole budget in wake routing
    // before commit. No scheduler scan runs after the ledger commits.
    set_queue(chosen, queue::claimed);

    signal_change(pending_dispatch{worker, entry.item.plan, selected.grant});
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
  while (selected.execute) {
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

      entry.entered = logical_now_;
      entry.order = publication_order_++;
      entry.bypass = slot::paused_bypass;

      if (turns < turn_budget && try_continue_segment(entry, worker)) {
        ++turns;

        observe(work_transition::eligible, logical_now_ - entry.entered);

        continue;
      }

      set_queue(chosen, pending_queue(entry));
      signal_change();

      return turns;
    }

    break;
  }

  if (!entry.retiring) {
    set_queue(chosen, queue::claimed);

    entry.control.seal();

    auto drain = entry.control.try_take_drain();
    if (!drain)
      std::terminate();

    entry.segment.reset();

    if (entry.item.retire != nullptr) {
      entry.retiring = true;

      set_queue(chosen, queue::retirement);
      signal_change(); // The permit may have been released.
      lock.unlock();

      entry.item.retire(entry.item.context, std::move(*drain));

      lock.lock();

      entry.retirement_submitted = true;

      queue_retirement(chosen);
      signal_change();

      return turns;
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
  const bool reserved = entry.item.reserved;

  set_queue(chosen, queue::none);
  identities_.erase(chosen_index);
  erase_identity(entry.item.context);

  chosen.entry.reset();

  return_free(chosen_index, reserved);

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

  return turns;
}

auto fabric::core_permits(readiness const &current,
                          std::size_t worker) const noexcept -> std::uint32_t {
  return current.core[core_representative_[worker]];
}

void fabric::spend_permit(readiness &current,
                          std::size_t worker) const noexcept {
  --current.global;
  --current.core[core_representative_[worker]];
}

void fabric::release_wake(std::size_t worker) noexcept {
  auto *payload = std::exchange(waiters_[worker].payload, nullptr);
  if (payload != nullptr) {
    reserved_lanes_.erase(worker);

    payload->occupied().wake_worker.reset();
  }
}

void fabric::signal_change(std::optional<pending_dispatch> committing,
                           wake_batch *wakes, readiness *prepared) noexcept {
  publish_usage();

  if (parked_lanes_.empty())
    return;
  if (retired()) {
    for (auto worker = parked_lanes_.next(); worker != absent;
         worker = parked_lanes_.next(worker + 1))
      notify_waiter(waiters_[worker], wakes);

    return;
  }
  if (prepared && prepared->projected &&
      (!prepared->wake || steady_now() < *prepared->wake)) {
    route_wakes(*prepared, wakes);
    return;
  }

  logical_now_ = steady_now(); // Only steady-clock run() registers waiters.
  if (assessable_.empty()) {
    if (!ledger_.try_advance(admission::accounting_time{logical_now_}))
      std::terminate();

    update_timer({}, wakes);

    return;
  }

  readiness spare;
  inspect(spare, committing);
  route_wakes(spare, wakes);
}

void fabric::signal_change_and_unlock(
    std::unique_lock<std::mutex> &lock) noexcept {
  wake_batch wakes;
  signal_change({}, &wakes);

  // The target condition variables live with the fabric. The wait predicates
  // were updated under the gate and hold no pointers to reused slots.
  lock.unlock();

  for (auto *waiting : std::span(wakes.targets).first(wakes.count))
    notify_waiter(*waiting, nullptr);
}

void fabric::route_wakes(readiness &spare, wake_batch *wakes) noexcept {
  auto available = parked_lanes_;
  available.exclude(reserved_lanes_);
  auto reusable = available;
  reusable.retain(signaled_lanes_);

  auto fresh = available;
  fresh.exclude(signaled_lanes_);
  const auto any_available = [&] {
    return !reusable.empty() || !fresh.empty();
  };

  const auto start = wake_cursor_;

  const auto select_worker = [&](lane_set workers, record const &entry,
                                 bool control_only) -> index {
    if (!control_only || (entry.retiring && entry.result == outcome::value))
      match_lanes(workers, entry);

    for (bool wrapped : {false, true}) {
      const auto end = wrapped ? start : lanes_.size();
      for (auto worker = workers.next(wrapped ? 0 : start); worker < end;
           worker = workers.next(worker + 1)) {
        if (control_only ? control_ready(entry, lanes_[worker])
                         : permit_available(entry, worker, spare))
          return worker;
      }
    }

    return absent;
  };

  auto const assign = [&](bool control_only) {
    const auto next_candidate = [&](std::size_t first) {
      if (control_only)
        return std::min(queued(queue::control).next(first),
                        spare.extra_control.next(first));

      return std::min(next_pending(first), spare.extra_payload.next(first));
    };

    for (bool wrapped : {false, true}) {
      const auto end = wrapped ? next_ : slots_.size();
      for (auto i = next_candidate(wrapped ? 0 : next_);
           i < end && any_available(); i = next_candidate(i + 1)) {
        auto &candidate = slots_[i];

        auto &entry = candidate.occupied();

        if (!control_only && !payload_ready(entry, spare))
          continue;

        // Reuse a wake already in flight before issuing another. One wake is
        // assigned once per scan, with one available permit per useful entry.
        auto worker = select_worker(reusable, entry, control_only);
        if (worker != absent) {
          reusable.erase(worker);
        } else {
          worker = select_worker(fresh, entry, control_only);
          if (worker == absent)
            continue;

          fresh.erase(worker);
          signaled_lanes_.insert(worker);
          ++waiters_[worker].work_wakes;
          notify_waiter(waiters_[worker], wakes);
          wake_cursor_ = (worker + 1) % lanes_.size();
        }

        if (!control_only) {
          if (!entry.static_assessment &&
              !spare.traffic.try_spend(entry.item.plan, entry.item.grant))
            std::terminate();

          spend_permit(spare, worker);
          reserved_lanes_.insert(worker);
          waiters_[worker].payload = &candidate;
          entry.wake_worker = worker;

          if (spare.turn == &candidate)
            spare.turn = nullptr;

          if (spare.global == 0)
            return;
        }
      }
    }
  };
  if (!queued(queue::control).empty() || !spare.extra_control.empty())
    assign(true);

  if (any_available() && spare.global != 0)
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
  if (!due || (timer_owner_ && (!parked_lanes_.contains(*timer_owner_) ||
                                signaled_lanes_.contains(*timer_owner_))))
    timer_owner_.reset();
  if (due && !timer_owner_) {
    auto waiting = parked_lanes_;

    waiting.exclude(signaled_lanes_);
    if (const auto worker = waiting.next(); worker != absent)
      timer_owner_ = worker;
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
                  readiness &current, bool maintenance) noexcept {
  auto &waiting = waiters_[worker];
  parked_lanes_.insert(worker);

  // An unsuccessful selection leaves the ledger, queue and reservations
  // intact. This lane cannot serve the projected turn, so parking it does
  // not change the turn's placement. The projection ends at the first wait.
  signal_change({}, nullptr, &current);

  current.release_projection();

  while (!signaled_lanes_.contains(worker) && !retired()) {
    auto const due = timer_for(worker);

    auto const changed = [&] {
      return signaled_lanes_.contains(worker) || retired() ||
             timer_for(worker) != due;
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
  parked_lanes_.erase(worker);
  signaled_lanes_.erase(worker);
  release_wake(worker);
}

auto fabric::inspect_parking(std::size_t worker) noexcept -> parking {
  std::lock_guard lock(mutex_);

  if (worker >= lanes_.size())
    std::terminate();

  auto const &waiting = waiters_[worker];

  return {parked_lanes_.contains(worker), waiting.work_wakes,
          timer_for(worker)};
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
  if (assessable_.empty()) {
    if (!ledger_.try_advance(admission::accounting_time{logical_now_}))
      std::terminate();

    return {false, retired(), {}};
  }

  readiness current;
  inspect(current);

  auto const action = select(worker, current);
  if (action.chosen != nullptr) {
    current.release_projection();

    const bool progressed = dispatch(action, worker, lock, realtime) != 0;

    return {progressed, retired(), {}};
  }

  return {false, retired(), current.wake};
}

auto fabric::steady_now() const noexcept -> tick {
  return *admission::to_tick(
      std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() -
                                                           epoch_));
}

auto fabric::select_steady(std::size_t worker, readiness &current) noexcept
    -> selection {
  logical_now_ = steady_now();
  if (assessable_.empty()) {
    if (!ledger_.try_advance(admission::accounting_time{logical_now_}))
      std::terminate();

    return {};
  }

  // Producers reach this bounded reservation path only after observing
  // contention on mutex_. The coordinator keeps scheduled queues private
  // while producers reserve slots and append to the ingress FIFO.
  const bool allow_ingress = occupied_ > 1;
  if (allow_ingress)
    ingress_window_.store(ingress_window::open, std::memory_order_release);

  inspect(current);

  index_set adopted_records;

  const bool adopted = allow_ingress && adopt_ingress(adopted_records);
  if (adopted) {
    // The fabric gate excludes all other readiness mutations and this
    // iteration keeps the same logical time, so only these slots need
    // classification before selection. Commit remains authoritative.
    if (prepare_incremental_readiness(current, adopted_records))
      inspect(current);
  }

  auto selected = select(worker, current);

  selected.adopted_ingress = adopted;

  return selected;
}

void fabric::run(std::size_t worker) noexcept {
  std::unique_lock lock(mutex_);

  if (worker >= lanes_.size())
    std::terminate();

  while (!retired()) {
    readiness current;

    auto const action = select_steady(worker, current);
    if (action.chosen != nullptr) {
      current.release_projection();

      dispatch(action, worker, lock, true, continuation_turns);
    } else {
      park(worker, lock, current);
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

  constexpr unsigned maintenance_interval = 16;

  while (!retired()) {
    readiness current;

    auto const action = select_steady(worker, current);
    if (action.chosen != nullptr) {
      current.release_projection();

      const auto turn_budget =
          std::min(continuation_turns, maintenance_interval - batch);

      batch += std::max(1U, dispatch(action, worker, lock, true, turn_budget));
      if (batch < maintenance_interval)
        continue;
    } else {
      park(worker, lock, current, true);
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

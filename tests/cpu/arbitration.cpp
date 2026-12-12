#include "fabric.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <random>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace sched_flow::cpu;
using admission::accounting_time;
using admission::status;
using admission::tick;
using sched_flow::control::operation_control;
using workers::outcome;
using workers::placement;
using workers::publication;
using namespace std::chrono_literals;

constexpr unsigned capacity = 7;
constexpr unsigned reserved = 2;
constexpr unsigned identities = 10;
constexpr unsigned no_id = identities;
constexpr unsigned no_slot = capacity;
constexpr unsigned permit_limit = 2;
constexpr unsigned grant_core = 1;
constexpr auto normal = admission::service_class::normal;
constexpr auto normal_index = static_cast<unsigned>(normal);
constexpr std::array lanes{workers::lane{0, false}, workers::lane{1, true}};
constexpr workers::service_policy service{{2, 1, 3, 1, 1, 1}, tick{6ms}, 3};
constexpr admission::traffic maximum{3, 0, 0, 0};
constexpr admission::traffic grant_amount{3, 0, 0, 0};

auto policy() -> admission::configuration_policy {
  admission::configuration_policy result{};

  result.root = {{1000, 0, 0, 0}, {6, 0, 0, 0}};
  result.classes[normal_index] = result.root;

  return result;
}

auto profile(std::span<grants::slot> backing) -> grants::profile {
  return {backing, {1, 0, 0, 0}, grant_amount};
}

struct delivery {
  unsigned attempts{};
  unsigned admitted{};
  unsigned starts{};
  unsigned settled{};
  unsigned retired{};
  unsigned completed{};
  outcome result{};
  bool operator==(delivery const &) const = default;
};

struct probe {
  std::array<unsigned, capacity> slots{};
  std::array<unsigned, capacity> bypass{};
  std::array<unsigned, lanes.size()> eligible{};
  std::array<std::pair<unsigned, bool>, lanes.size()> selected{};
  unsigned turn{no_id};
  std::optional<tick> wake;
};

struct context {
  unsigned id;
  delivery observed{};
  unsigned remaining{};
  bool fail_commit{};
  bool stop{};
  bool occupied{};
  std::optional<operation_control::drain_ref> drain;
};

auto identity(void const *data) -> unsigned {
  return static_cast<context const *>(data)->id;
}
} // namespace

namespace sched_flow::cpu::workers {
struct fabric_test_access {
  // Reserve through the staged path at the event's logical timestamp.
  static auto stage(fabric &owner, work const &item, probe &observation)
      -> publication {
    std::lock_guard lock(owner.mutex_);

    fabric::readiness readiness;
    owner.inspect(readiness);

    publication result;
    {
      std::lock_guard ingress(owner.ingress_mutex_);
      result = owner.reserve_publication(item, false, true);
      owner.ingress_window_.store(fabric::ingress_window::pending,
                                  std::memory_order_relaxed);
    }

    fabric::index_set adopted;
    if (owner.adopt_ingress(adopted) &&
        owner.prepare_incremental_readiness(readiness, adopted))
      owner.inspect(readiness);

    observation = snapshot(owner, readiness);

    owner.publish_usage();

    return result;
  }

  static void move_to_rollover(fabric &owner) {
    std::lock_guard lock(owner.mutex_);
    const auto offset = owner.last_bypass_epoch - owner.bypass_epoch_;

    for (auto &slot : owner.slots_)
      if (auto &entry = slot.entry;
          entry && entry->bypass != 0 && entry->bypass < slot::paused_bypass)
        entry->bypass += offset;

    owner.bypass_epoch_ += offset;
  }

  // Hold a record outside the queues, as during an unbounded stop check.
  static bool claim(fabric &owner, void const *id, bool release) {
    std::lock_guard lock(owner.mutex_);

    auto *entry = owner.find_identity(id);
    if (!entry || entry->retiring ||
        (release ? entry->membership != slot::queue::claimed
                 : entry->membership != slot::queue::task &&
                       entry->membership != slot::queue::vector))
      return false;

    owner.set_queue(entry->storage, release ? owner.pending_queue(*entry)
                                            : slot::queue::claimed);

    return true;
  }

  static auto observe(fabric &owner, tick now) -> probe {
    std::lock_guard lock(owner.mutex_);
    owner.logical_now_ = now;

    fabric::readiness state;
    owner.inspect(state);
    owner.publish_usage();

    return snapshot(owner, state);
  }

  static auto snapshot(fabric &owner, fabric::readiness const &state) -> probe {
    probe result;

    result.slots.fill(no_id);

    result.wake = state.wake;

    if (state.turn)
      result.turn = identity(state.turn->occupied().item.context);

    const auto remaining = owner.remaining_;
    const auto service_class = owner.service_class_;

    for (unsigned worker = 0; worker != lanes.size(); ++worker) {
      const auto selected = owner.select(worker, state);
      result.selected[worker] = {
          selected.chosen ? identity(selected.chosen->occupied().item.context)
                          : no_id,
          selected.execute};
      owner.remaining_ = remaining;
      owner.service_class_ = service_class;
    }

    for (unsigned i = 0; i != owner.slots_.size(); ++i) {
      auto const &slot = owner.slots_[i];

      if (!slot.entry)
        continue;

      auto const &entry = *slot.entry;

      const auto id = identity(entry.item.context);
      result.slots[i] = id;
      result.bypass[i] = owner.bypass_count(entry);

      for (unsigned worker = 0; worker != lanes.size(); ++worker)
        if ((entry.membership == slot::queue::control &&
             owner.control_ready(entry, lanes[worker])) ||
            ((entry.membership == slot::queue::task ||
              entry.membership == slot::queue::vector) &&
             owner.runnable(entry, worker, state)))
          result.eligible[worker] |= 1U << id;
    }

    return result;
  }
};
} // namespace sched_flow::cpu::workers

namespace {
enum class action {
  publish,
  stage,
  ready,
  stop,
  claim,
  release,
  drive,
  acknowledge,
  advance,
  rollover,
  issue,
  recall,
  report_spent,
  report_release,
  settle,
};

struct job {
  admission::service_class service{normal};
  unsigned charge{};
  unsigned deadline_ms{};
  unsigned priority{};
  std::optional<std::size_t> core{};
  unsigned segments{1};
  bool ready{true};
  bool vector{};
  bool retire{};
  bool fail_commit{};
  bool reserved{};
  bool use_grant{};
};

struct event {
  action type;
  unsigned arg{};
  job work{};
};

struct drive {
  unsigned id{no_id};
  bool attempted{};
  std::optional<tick> wake;
  bool operator==(drive const &) const = default;
};

struct grant_observation {
  std::optional<admission::error> error;
  std::optional<grants::settlement> settlement;
  std::optional<admission::quantity> sequence;
  admission::traffic spent{};
  admission::traffic unused{};
  bool operator==(grant_observation const &) const = default;
};

auto plan(job work, tick now) -> admission::plan {
  return {work.service,
          {work.charge, 0, 0, 0},
          work.deadline_ms
              ? std::optional{now +
                              tick{std::chrono::milliseconds{work.deadline_ms}}}
              : std::nullopt};
}

bool compatible(job work, unsigned worker) {
  return (!work.core || *work.core == lanes[worker].core) &&
         (!work.vector || lanes[worker].vector_allowed);
}

template <typename Result> void must(Result const &result) {
  if (!result)
    std::abort();
}

// The eager arbitration rules are from 9e641b8. This state owns plain
// per-slot counters and scans its records in slot order. It uses a separate
// ledger for the admission contract, so a speculative or authoritative
// change in the fabric cannot advance the reference's balances.
class eager {
public:
  eager() {
    must(ledger_.configure(policy(), maximum, permit_limit, cores_, {},
                           profile(grants_)));
  }

  ~eager() {
    must(ledger_.try_recall_grants());
    if (report_)
      static_cast<void>(
          ledger_.try_settle_grant(*report_, accounting_time{now_}));

    if (auto pending = ledger_.try_recalled_grant(grant_core);
        pending && *pending) {
      for (unsigned i = 0; i != 2; ++i) {
        auto release = ledger_.try_prepare_grant_report(**pending, true);
        must(release);

        must(ledger_.try_settle_grant(*release, accounting_time{now_}) ==
             grants::settlement::applied);
        if (release->release)
          break;
      }
    }
  }

  auto publish(unsigned id, job work) -> publication {
    if (std::ranges::all_of(records_,
                            [](auto const &slot) { return slot.has_value(); }))
      return publication::full;

    if (find(id) != no_slot || (!compatible(work, 0) && !compatible(work, 1)))
      return publication::invalid;

    const auto begin = work.reserved ? 0U : reserved;
    const auto end = work.reserved ? reserved : capacity;

    auto free = no_slot;

    for (unsigned worker = 0; worker != lanes.size(); ++worker) {
      const auto home = (publication_lane_ + worker) % lanes.size();
      if (!compatible(work, home))
        continue;
      for (auto slot = begin; slot != end; ++slot)
        if (!records_[slot] && slot % lanes.size() == home) {
          free = slot;
          break;
        }

      if (free != no_slot)
        break;
    }

    if (free == no_slot)
      for (auto slot = begin; slot != end; ++slot)
        if (!records_[slot]) {
          free = slot;
          break;
        }
    if (free == no_slot)
      return publication::full;

    publication_lane_ = (free + 1) % lanes.size();
    records_[free].emplace(record{id, work, plan(work, now_), now_, order_++,
                                  work.use_grant ? token_ : std::nullopt});

    return publication::accepted;
  }

  bool ready(unsigned id) {
    const auto slot = find(id);
    if (slot == no_slot || records_[slot]->retiring || records_[slot]->claimed)
      return false;

    records_[slot]->work.ready = true;

    return true;
  }

  bool stop(unsigned id) {
    const auto slot = find(id);
    if (slot == no_slot || records_[slot]->retiring)
      return false;

    records_[slot]->stopped = true;

    return true;
  }

  bool acknowledge(unsigned id) {
    const auto slot = find(id);
    if (slot == no_slot || !records_[slot]->retiring ||
        records_[slot]->acknowledged)
      return false;

    records_[slot]->acknowledged = true;

    return true;
  }

  bool claim(unsigned id, bool release) {
    const auto slot = find(id);
    if (slot == no_slot)
      return false;

    auto &entry = *records_[slot];

    if (entry.retiring || (release ? !entry.claimed
                                   : entry.claimed || !entry.work.ready ||
                                         entry.result != outcome::value))
      return false;

    entry.claimed = !release;

    return true;
  }

  void advance(tick elapsed) { now_ += elapsed; }

  auto run(unsigned worker) -> drive {
    const auto view = inspect();
    const auto choice = select(worker, view);

    if (choice.slot == no_slot)
      return {.wake = view.wake};

    auto &entry = *records_[choice.slot];

    const auto id = entry.id;
    auto &result = observed[id];

    prefer_control_ = choice.execute;
    cursor_ = (choice.slot + 1) % capacity;

    auto &turn = accumulating_[static_cast<unsigned>(entry.work.service)];

    if (turn == choice.slot)
      turn = no_slot;

    if (choice.execute) {
      for (auto &pending : records_)
        if (pending && pending->work.ready && !pending->retiring &&
            !pending->claimed)
          pending->bypass = std::min(pending->bypass + 1, service.bypass);

      ++result.attempts;

      if (commit(entry, worker, view.traffic) == status::sealed) {
        entry.result = outcome::stopped;
      } else {
        ++result.admitted;
        ++result.starts;
        ++result.settled;

        if (--entry.work.segments) {
          entry.entered = now_;
          entry.order = order_++;
          entry.bypass = 0;

          return {id, true, {}};
        }
      }
    }

    if (entry.work.retire && !entry.retiring) {
      entry.retiring = true;
      ++result.retired;
    } else {
      ++result.completed;
      result.result = entry.result;

      records_[choice.slot].reset();
    }

    return {id, choice.execute, {}};
  }

  auto observe() -> probe {
    const auto view = inspect();

    probe result;

    result.slots.fill(no_id);

    result.wake = view.wake;

    if (view.turn != no_slot)
      result.turn = records_[view.turn]->id;

    const auto weights = weights_;

    const auto service_class = service_class_;

    for (unsigned worker = 0; worker != lanes.size(); ++worker) {
      const auto selected = select(worker, view);
      result.selected[worker] = {
          selected.slot != no_slot ? records_[selected.slot]->id : no_id,
          selected.execute};
      weights_ = weights;
      service_class_ = service_class;
    }

    for (unsigned i = 0; i != capacity; ++i) {
      if (!records_[i])
        continue;

      auto const &entry = *records_[i];
      result.slots[i] = entry.id;

      result.bypass[i] = entry.bypass;
      for (unsigned worker = 0; worker != lanes.size(); ++worker)
        if (control_ready(entry, worker) || runnable(i, worker, view))
          result.eligible[worker] |= 1U << entry.id;
    }

    return result;
  }

  auto grant(action operation) -> grant_observation {
    grant_observation result{};

    if (operation == action::issue) {
      if (accumulating_[normal_index] != no_slot) {
        result.error = admission::error::grant_blocked;
      } else {
        const auto token = ledger_.try_issue_grant(
            grant_core, normal, grant_amount, accounting_time{now_});
        if (token) {
          token_ = *token;
          outstanding_ = true;
        } else
          result.error = token.error();
      }
    } else if (operation == action::recall) {
      must(ledger_.try_recall_grants());
    } else if (operation == action::settle) {
      if (report_) {
        result.settlement =
            ledger_.try_settle_grant(*report_, accounting_time{now_});
        if (result.settlement == grants::settlement::applied &&
            report_->release)
          outstanding_ = false;
      }
    } else if (token_) {
      const auto report = ledger_.try_prepare_grant_report(
          *token_, operation == action::report_release);
      if (report) {
        report_ = *report;
        result.sequence = report->sequence;
        result.spent = report->spent;
        result.unused = report->unused;
      } else {
        result.error = report.error();
      }
    }

    return result;
  }

  [[nodiscard]] bool recalled() {
    const auto grant = ledger_.try_recalled_grant(grant_core);
    must(grant);

    return grant->has_value();
  }

  auto accounts() -> admission::ledger::account_usage {
    const auto result = ledger_.try_inspect();
    must(result);

    return *result;
  }

  std::array<delivery, identities> observed{};

private:
  struct record {
    unsigned id;
    job work;
    admission::plan plan;
    tick entered;
    unsigned order;
    std::optional<grants::token> grant;
    unsigned bypass{};
    outcome result{outcome::value};
    bool stopped{};
    bool retiring{};
    bool acknowledged{};
    bool claimed{};
  };

  struct readiness {
    admission::traffic_projection traffic;
    std::array<status, capacity> assessment{};
    std::optional<tick> wake{};
    unsigned turn{no_slot};
  };

  struct selection {
    unsigned slot{no_slot};
    bool execute{};
  };

  auto find(unsigned id) const -> unsigned {
    for (unsigned i = 0; i != capacity; ++i)
      if (records_[i] && records_[i]->id == id)
        return i;

    return no_slot;
  }

  bool aged(record const &entry) const {
    return entry.bypass == service.bypass ||
           now_ - entry.entered >= service.age;
  }

  bool before(record const &left, record const &right) const {
    if (aged(left) != aged(right))
      return aged(left);
    if (aged(left))
      return left.order < right.order;

    const auto l = left.plan.deadline.value_or(tick::max());

    const auto r = right.plan.deadline.value_or(tick::max());

    return l == r ? left.work.priority > right.work.priority : l < r;
  }

  bool control_ready(record const &entry, unsigned worker) const {
    if (entry.claimed)
      return false;

    if (entry.retiring)
      return entry.acknowledged &&
             (entry.result != outcome::value || compatible(entry.work, worker));

    return entry.result != outcome::value;
  }

  bool funded(unsigned slot, readiness const &view) const {
    if (view.assessment[slot] != status::committed)
      return false;

    auto const &entry = *records_[slot];

    const auto accumulating =
        accumulating_[static_cast<unsigned>(entry.work.service)];

    return accumulating == no_slot || accumulating == slot ||
           entry.work.charge == 0;
  }

  bool runnable(unsigned slot, unsigned worker, readiness const &view) const {
    if (!funded(slot, view) || !compatible(records_[slot]->work, worker))
      return false;
    if (view.turn == no_slot || view.turn == slot)
      return true;
    // At most one permit per core. The first compatible core owns the
    // prospective aged turn.
    const unsigned turn_worker =
        compatible(records_[view.turn]->work, 1) ? 1 : 0;

    return worker != turn_worker;
  }

  auto inspect(bool allow_recall = true) -> readiness {
    auto traffic = ledger_.try_project_traffic(accounting_time{now_});
    must(traffic);
    readiness view{std::move(*traffic)};

    view.assessment.fill(status::inactive);

    const auto earlier = [&](tick at) {
      if (!view.wake || at < *view.wake)
        view.wake = at;
    };

    std::array<unsigned, admission::class_count> newly_aged;
    newly_aged.fill(no_slot);

    for (unsigned i = 0; i != capacity; ++i) {
      if (!records_[i] || records_[i]->retiring || records_[i]->claimed)
        continue;

      auto &entry = *records_[i];

      if (entry.stopped ||
          (entry.plan.deadline && *entry.plan.deadline <= now_)) {
        entry.result = entry.stopped ? outcome::stopped : outcome::expired;
        continue;
      }

      if (entry.plan.deadline)
        earlier(*entry.plan.deadline);

      if (!entry.work.ready)
        continue;

      const auto decision = view.traffic.assess(entry.plan, entry.grant);

      view.assessment[i] = decision.status;
      if (decision.status != status::committed &&
          decision.status != status::refill &&
          decision.status != status::grant_return) {
        entry.result = outcome::rejected;
        continue;
      }

      const auto cls = static_cast<unsigned>(entry.work.service);

      if (outstanding_ && !aged(entry) &&
          (decision.status == status::refill ||
           decision.status == status::grant_return))
        earlier(entry.entered + service.age);
      if (entry.work.charge && accumulating_[cls] == no_slot && aged(entry) &&
          (newly_aged[cls] == no_slot ||
           before(entry, *records_[newly_aged[cls]])))
        newly_aged[cls] = i;
    }

    bool recalled = false;

    for (unsigned cls = 0; cls != admission::class_count; ++cls) {
      if (newly_aged[cls] != no_slot)
        accumulating_[cls] = newly_aged[cls];

      const auto turn = accumulating_[cls];
      if (allow_recall && outstanding_ && turn != no_slot &&
          (view.assessment[turn] == status::grant_return ||
           view.assessment[turn] == status::refill)) {
        const auto result =
            ledger_.try_recall_conflicting(records_[turn]->plan);
        must(result);
        recalled |= *result;
      }
    }

    if (recalled)
      return inspect(false);

    for (unsigned i = 0; i != capacity; ++i) {
      if (!records_[i])
        continue;

      auto const &entry = *records_[i];
      if (view.assessment[i] == status::refill) {
        const auto accumulating =
            accumulating_[static_cast<unsigned>(entry.work.service)];
        if (accumulating == no_slot || accumulating == i)
          earlier(view.traffic.assess(entry.plan, entry.grant).retry_at);
      }
      if (funded(i, view) && aged(entry) &&
          (view.turn == no_slot || before(entry, *records_[view.turn])))
        view.turn = i;
    }

    return view;
  }

  auto select(unsigned worker, readiness const &view) -> selection {
    unsigned control = no_slot;

    for (unsigned offset = 0; offset != capacity; ++offset) {
      const auto i = (cursor_ + offset) % capacity;
      if (records_[i] && control_ready(*records_[i], worker)) {
        control = i;
        break;
      }
    }

    if (prefer_control_ && control != no_slot)
      return {control, false};
    if (view.turn != no_slot && runnable(view.turn, worker, view))
      return {view.turn, true};

    std::array<unsigned, admission::class_count> best;
    best.fill(no_slot);

    for (unsigned offset = 0; offset != capacity; ++offset) {
      const auto i = (cursor_ + offset) % capacity;
      if (!records_[i] || !runnable(i, worker, view))
        continue;

      auto const &entry = *records_[i];

      auto &fitting = best[static_cast<unsigned>(entry.work.service)];

      if (fitting == no_slot || before(entry, *records_[fitting]) ||
          (!aged(entry) && !before(*records_[fitting], entry) &&
           i % lanes.size() == worker && fitting % lanes.size() != worker))
        fitting = i;
    }

    if (std::ranges::all_of(best, [](unsigned i) { return i == no_slot; }))
      return {control, false};
    for (;;) {
      for (unsigned offset = 0; offset != best.size(); ++offset) {
        const auto cls = (service_class_ + offset) % best.size();
        if (best[cls] != no_slot && weights_[cls]) {
          --weights_[cls];
          service_class_ = weights_[cls] ? cls : (cls + 1) % best.size();

          return {best[cls], true};
        }
      }

      weights_ = service.weight;
    }
  }

  auto commit(record const &entry, unsigned worker,
              admission::traffic_projection const &traffic) -> status {
    operation_control control{
        {nullptr, +[](void *, sched_flow::control::progress) noexcept {}},
        {nullptr, +[](void *) noexcept {}},
        1};
    auto published = control.try_publish();
    admission::segment segment{ledger_, published.take_work(), entry.plan};
    std::move(published).retire();

    const auto token =
        entry.grant && traffic.grant_funds(entry.plan, *entry.grant)
            ? entry.grant
            : std::nullopt;

    const auto result = ledger_.try_commit(
        segment, lanes[worker].core, accounting_time{now_}, {true, true, true},
        token, {&entry, +[](void const *data) noexcept {
                  return static_cast<record const *>(data)->work.fail_commit;
                }});
    if (result.status == status::committed)
      must(ledger_.try_settle(segment) == status::settled);
    else
      must(result.status == status::sealed);

    return result.status;
  }

  std::array<admission::core_state, lanes.size()> cores_{
      admission::core_state{1}, admission::core_state{1}};
  std::array<grants::slot, lanes.size()> grants_{};
  admission::ledger ledger_;
  std::array<std::optional<record>, capacity> records_{};
  std::array<unsigned, admission::class_count> accumulating_{
      no_slot, no_slot, no_slot, no_slot, no_slot, no_slot};
  std::optional<grants::token> token_;
  std::optional<grants::report> report_;
  decltype(service.weight) weights_ = service.weight;
  tick now_{};
  unsigned order_{};
  unsigned publication_lane_{};
  unsigned cursor_{};
  unsigned service_class_{};
  bool prefer_control_{true};
  bool outstanding_{};
};

class optimized {
public:
  optimized()
      : fabric_{workers::fabric::checked{},
                slots_,
                cores_,
                lanes,
                policy(),
                maximum,
                permit_limit,
                service,
                {},
                profile(grants_),
                reserved,
                true} {
    must(fabric_.valid());

    for (unsigned i = 0; i != contexts_.size(); ++i)
      contexts_[i].id = i;
  }

  ~optimized() {
    for (auto &entry : contexts_) {
      static_cast<void>(claim(entry.id, true));
      static_cast<void>(fabric_.stop(&entry));
      static_cast<void>(acknowledge(entry.id));
    }

    fabric_.finish();
    if (report_)
      static_cast<void>(fabric_.settle_grant(*report_, now_));

    const auto pending = fabric_.recalled_grant(grant_core);
    if (pending && *pending) {
      for (unsigned i = 0; i != 2; ++i) {
        auto release = fabric_.prepare_grant_report(**pending, true);
        must(release);

        must(fabric_.settle_grant(*release, now_) ==
             grants::settlement::applied);
        if (release->release)
          break;
      }
    }

    for (unsigned turn = 0; turn != 2 * capacity + 1; ++turn) {
      for (auto &entry : contexts_)
        static_cast<void>(acknowledge(entry.id));

      for (unsigned worker = 0; worker != lanes.size(); ++worker)
        if (fabric_.drive(worker, now_).retired)
          return;
    }

    std::abort();
  }

  auto publish(unsigned id, job work, bool staged) -> publication {
    auto &entry = contexts_[id];
    // The test intentionally submits duplicate identities. Keep the
    // callbacks of the existing occupation intact if a duplicate is refused.
    if (!entry.occupied) {
      entry.remaining = work.segments;
      entry.fail_commit = work.fail_commit;
      entry.stop = false;
    }

    const workers::work descriptor{
        .plan = plan(work, now_),
        .view = work.vector ? placement::vector : placement::task,
        .context = &entry,
        .execute = nullptr,
        .complete = +[](void *data, outcome value) noexcept {
          auto &item = *static_cast<context *>(data);

          ++item.observed.completed;
          item.observed.result = value;
          item.occupied = false;
        },
        .core = work.core,
        .priority = work.priority,
        .ready = work.ready,
        .retire = work.retire ? +[](void *data, operation_control::drain_ref &&drain) noexcept {
          auto &item = *static_cast<context *>(data);

          ++item.observed.retired;
          item.drain.emplace(std::move(drain));
        } : nullptr,
        .step = +[](void *data) noexcept {
          auto &item = *static_cast<context *>(data);
          return --item.remaining != 0;
        },
        .grant = work.use_grant ? token_ : std::nullopt,
        .reserved = work.reserved,
        .observer = {&entry,
                     +[](void *data, workers::work_transition transition,
                         admission::traffic const &, std::size_t, tick) noexcept {
                       auto &item = *static_cast<context *>(data);

                       switch (transition) {
                       case workers::work_transition::eligible:
                         ++item.observed.attempts;
                         item.stop = item.fail_commit;

                         break;
                       case workers::work_transition::dispatched:
                         ++item.observed.admitted;

                         break;
                       case workers::work_transition::started:
                         ++item.observed.starts;

                         break;
                       case workers::work_transition::ended:
                         break;
                       }
                     },
                     +[](void *data) noexcept {
                       ++static_cast<context *>(data)->observed.settled;
                     }},
        .stop = work.fail_commit ? admission::stop_check{&entry, +[](void const *data) noexcept {
          return static_cast<context const *>(data)->stop;
        }} : admission::stop_check{},
        .bounded_stop = work.fail_commit,
    };

    using access = workers::fabric_test_access;

    const auto result =
        staged ? access::stage(fabric_, descriptor, staged_.emplace())
               : fabric_.publish(descriptor);
    if (result == publication::accepted)
      entry.occupied = true;

    return result;
  }

  bool ready(unsigned id) { return fabric_.ready(&contexts_[id]); }
  bool stop(unsigned id) { return fabric_.stop(&contexts_[id]); }

  bool claim(unsigned id, bool release) {
    return workers::fabric_test_access::claim(fabric_, &contexts_[id], release);
  }

  bool acknowledge(unsigned id) {
    auto &item = contexts_[id];

    if (!item.drain)
      return false;

    std::move(*item.drain).complete();
    item.drain.reset();

    return true;
  }

  void advance(tick elapsed) { now_ += elapsed; }

  auto run(unsigned worker) -> drive {
    const auto before = deliveries();

    const auto result = fabric_.drive(worker, now_);

    if (!result.progressed)
      return {.wake = result.wake};

    for (auto const &item : contexts_)
      if (item.observed != before[item.id])
        return {
            item.id, item.observed.attempts != before[item.id].attempts, {}};

    std::abort();
  }

  auto observe() -> probe {
    if (staged_) {
      auto result = *staged_;
      staged_.reset();

      return result;
    }

    return workers::fabric_test_access::observe(fabric_, now_);
  }

  void move_to_rollover() {
    workers::fabric_test_access::move_to_rollover(fabric_);
  }

  auto grant(action operation) -> grant_observation {
    grant_observation result{};

    if (operation == action::issue) {
      const auto token =
          fabric_.issue_grant(grant_core, normal, grant_amount, now_);
      if (token)
        token_ = *token;
      else
        result.error = token.error();
    } else if (operation == action::recall) {
      fabric_.recall_grants();
    } else if (operation == action::settle) {
      if (report_)
        result.settlement = fabric_.settle_grant(*report_, now_);
    } else if (token_) {
      const auto report = fabric_.prepare_grant_report(
          *token_, operation == action::report_release);
      if (report) {
        report_ = *report;
        result.sequence = report->sequence;
        result.spent = report->spent;
        result.unused = report->unused;
      } else {
        result.error = report.error();
      }
    }

    return result;
  }

  [[nodiscard]] bool recalled() {
    const auto grant = fabric_.recalled_grant(grant_core);
    must(grant);

    return grant->has_value();
  }

  auto accounts() const -> admission::ledger::account_usage {
    const auto result = fabric_.try_usage();
    must(result);

    return result->permits_and_tokens;
  }

  auto deliveries() const -> std::array<delivery, identities> {
    std::array<delivery, identities> result;
    for (auto const &item : contexts_)
      result[item.id] = item.observed;

    return result;
  }

private:
  std::array<context, identities> contexts_{};
  std::array<workers::slot, capacity> slots_{};
  std::array<admission::core_state, lanes.size()> cores_{
      admission::core_state{1}, admission::core_state{1}};
  std::array<grants::slot, lanes.size()> grants_{};
  workers::fabric fabric_;
  std::optional<grants::token> token_;
  std::optional<grants::report> report_;
  std::optional<probe> staged_;
  tick now_{};
};

struct failure {
  std::size_t index;
  char const *comparison;
};

auto replay(std::span<event const> events, bool verbose = false)
    -> std::optional<failure> {
  eager model;

  optimized fabric;
  for (std::size_t index = 0; index != events.size(); ++index) {
    auto const &[type, arg, work] = events[index];
    switch (type) {
    case action::publish:
    case action::stage:
      if (model.publish(arg, work) !=
          fabric.publish(arg, work, type == action::stage))
        return failure{index, "publication"};

      break;
    case action::ready:
      if (model.ready(arg) != fabric.ready(arg))
        return failure{index, "dependency readiness"};

      break;
    case action::stop:
      if (model.stop(arg) != fabric.stop(arg))
        return failure{index, "stop"};

      break;
    case action::claim:
    case action::release:
      if (model.claim(arg, type == action::release) !=
          fabric.claim(arg, type == action::release))
        return failure{index, "claim or release"};

      break;
    case action::acknowledge:
      if (model.acknowledge(arg) != fabric.acknowledge(arg))
        return failure{index, "retirement acknowledgement"};

      break;
    case action::drive: {
      const auto expected = model.run(arg);
      const auto actual = fabric.run(arg);
      if (expected != actual) {
        if (verbose)
          std::fprintf(
              stderr, "expected id=%u attempt=%d; actual id=%u attempt=%d\n",
              expected.id, expected.attempted, actual.id, actual.attempted);
        return failure{index, "selected identity, attempted commit or wait"};
      }
      break;
    }
    case action::advance: {
      const tick elapsed{std::chrono::milliseconds{arg}};
      model.advance(elapsed);
      fabric.advance(elapsed);

      break;
    }
    case action::rollover:
      fabric.move_to_rollover();

      break;
    case action::issue:
    case action::recall:
    case action::report_spent:
    case action::report_release:
    case action::settle:
      if (model.grant(type) != fabric.grant(type))
        return failure{index, "grant issue, recall, report or settlement"};

      break;
    }

    auto const expected = model.observe();

    auto const actual = fabric.observe();

    if (expected.slots != actual.slots)
      return failure{index, "occupied slot identity"};

    if (expected.bypass != actual.bypass)
      return failure{index, "effective bypass"};

    if (expected.turn != actual.turn)
      return failure{index, "aged turn"};

    if (expected.eligible != actual.eligible)
      return failure{index, "wake-eligible identities by lane"};

    if (expected.wake != actual.wake)
      return failure{index, "required timer progress"};

    if (expected.selected != actual.selected)
      return failure{index, "selected identities by lane"};

    if (model.recalled() != fabric.recalled())
      return failure{index, "recalled grant identity"};
    if (model.observed != fabric.deliveries())
      return failure{index, "admission, settlement or terminal delivery"};

    auto const expected_usage = model.accounts();

    auto const actual_usage = fabric.accounts();

    if (expected_usage.root_balance != actual_usage.root_balance ||
        expected_usage.observed != actual_usage.observed ||
        expected_usage.active != actual_usage.active)
      return failure{index, "authoritative ledger usage"};
  }
  return std::nullopt;
}

void validate(unsigned seed, std::span<event const> events) {
  const auto initial = replay(events);
  if (!initial)
    return;

  // Delete events while the same comparison still fails. Each replay uses
  // new owners and contexts, so the resulting trace is independently usable.
  std::vector<event> minimal(events.begin(),
                             events.begin() + initial->index + 1);
  for (std::size_t i = 0; i < minimal.size();) {
    auto trial = minimal;
    trial.erase(trial.begin() + i);

    const auto failure = replay(trial);
    if (failure &&
        std::string_view{failure->comparison} == initial->comparison) {
      trial.resize(failure->index + 1);
      minimal = std::move(trial);
      i = 0;
    } else {
      ++i;
    }
  }

  const auto failure = replay(minimal, true).value_or(*initial);
  std::fprintf(stderr, "seed=%u mismatch=%s event=%zu\n", seed,
               failure.comparison, failure.index);
  constexpr std::array names{
      "publish", "stage",  "ready",        "stop",           "claim",
      "release", "drive",  "ack",          "advance",        "rollover",
      "issue",   "recall", "report-spent", "report-release", "settle"};
  for (auto const &[type, arg, work] : minimal) {
    std::fprintf(stderr,
                 "%s %u class=%u charge=%u deadline_ms=%u priority=%u "
                 "core=%d segments=%u ready=%d vector=%d retire=%d "
                 "fail_commit=%d reserved=%d grant=%d\n",
                 names[static_cast<unsigned>(type)], arg,
                 static_cast<unsigned>(work.service), work.charge,
                 work.deadline_ms, work.priority,
                 work.core ? static_cast<int>(*work.core) : -1, work.segments,
                 work.ready, work.vector, work.retire, work.fail_commit,
                 work.reserved, work.use_grant);
  }
  std::abort();
}

void focused() {
  using enum action;

  using enum admission::service_class;

  const std::array events{
      event{publish, 0, {.service = critical}},
      event{publish, 1, {.deadline_ms = 9, .ready = false}},
      event{claim, 0},
      event{publish, 2, {.priority = 9, .fail_commit = true}},
      event{drive, 1},
      event{rollover},
      event{stage, 3, {.segments = 2, .vector = true, .retire = true}},
      event{release, 0},
      event{ready, 1},
      event{drive, 0},
      event{drive, 1},
      event{drive, 0},
      event{drive, 1},
      event{acknowledge, 3},
      event{drive, 0},
      event{drive, 1},
      event{stage, 0, {.deadline_ms = 1, .ready = false, .reserved = true}},
      event{advance, 1},
      event{drive, 1},
      event{publish, 4, {.reserved = true}},
      event{stop, 4},
      event{drive, 0},
      event{issue},
      event{publish, 5, {.charge = 2, .core = grant_core, .use_grant = true}},
      event{drive, 1},
      event{report_spent},
      event{settle},
      event{publish, 6, {.charge = 3}},
      event{drive, 0},
      event{publish, 7, {.charge = 3}},
      event{advance, 6},
      event{recall},
      event{report_release},
      event{settle},
      event{settle},
      event{drive, 0},
      event{advance, 8},
      event{drive, 0},
  };
  validate(0, events);

  const std::array weighted{
      event{publish, 0, {.service = critical}},
      event{publish, 1, {.service = critical}},
      event{publish, 2, {.service = critical}},
      event{publish, 3, {.service = interactive}},
      event{drive, 0},
      event{drive, 1},
      event{publish, 4, {.service = interactive}},
      event{drive, 0},
      event{drive, 1},
      event{drive, 0},
  };
  validate(1, weighted);

  // Staged work can require an earlier refill than either queued record.
  const std::array refill{
      event{publish, 0, {.charge = 3}},
      event{publish, 1, {.charge = 3}},
      event{drive, 0},
      event{drive, 1},
      event{publish, 2, {.charge = 3}},
      event{publish, 3, {.charge = 2}},
      event{stage, 4, {.charge = 1}},
      event{advance, 1},
      event{drive, 0},
  };
  validate(2, refill);

  const std::array recall_by_bypass{
      event{issue},          event{publish, 0, {.charge = 3}},
      event{drive, 0},       event{publish, 1, {.charge = 3}},
      event{stage, 2, {}},   event{publish, 3, {}},
      event{publish, 4, {}}, event{drive, 0},
      event{drive, 1},       event{drive, 0},
      event{report_release}, event{settle},
      event{drive, 0},
  };
  validate(3, recall_by_bypass);
}

void randomized(unsigned seed) {
  std::mt19937 random{seed};
  const auto below = [&random](unsigned bound) {
    return static_cast<unsigned>(random() % bound);
  };

  std::array<event, 384> events;
  for (auto &item : events) {
    const auto id = below(identities);
    switch (below(16)) {
    case 0:
    case 1:
    case 2:
    case 3:
    case 4: {
      const bool metered = below(3) == 0;
      const auto core = below(4);
      const bool vector = below(4) == 0;
      item = {
          below(4) == 0 ? action::stage : action::publish,
          id,
          {.service = metered ? normal
                              : static_cast<admission::service_class>(
                                    below(admission::class_count)),
           .charge = metered ? 1 + below(3) : 0,
           .deadline_ms = below(3) == 0 ? 1 + below(9) : 0,
           .priority = below(4),
           .core = core < 2 ? std::optional<std::size_t>{core} : std::nullopt,
           .segments = vector ? 1 + below(3) : 1,
           .ready = below(4) != 0,
           .vector = vector,
           .retire = below(4) == 0,
           .fail_commit = below(8) == 0,
           .reserved = below(5) == 0}};

      break;
    }
    case 5:
      item = {action::ready, id};

      break;
    case 6:
      item = {action::stop, id};

      break;
    case 7:
      item = {action::acknowledge, id};

      break;
    case 8:
      item = {action::advance, below(4)};

      break;
    case 9:
      item = {action::rollover};

      break;
    default:
      item = {action::drive, below(lanes.size())};

      break;
    }
  }

  validate(seed, events);
}
} // namespace

int main() {
  focused();

  for (unsigned seed : {17U, 31U, 255U, 65537U, 91751U, 0xdecafbadU})
    randomized(seed);
}

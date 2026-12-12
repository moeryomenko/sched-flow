#include "../../src/memory/worker_observation.hpp"
#include "callback_retirement.hpp"
#include "fabric.hpp"
#include <sched-flow/hosted.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <semaphore>
#include <string_view>
#include <thread>
#include <utility>

namespace sched_flow::cpu::workers {
struct fabric_test_access {
  static auto identity_bucket(fabric const &owner, void const *context)
      -> std::size_t {
    return owner.identity_bucket(context);
  }

  static bool nested_grant_projections(fabric &owner, admission::plan plan,
                                       grants::token grant) noexcept {
    std::lock_guard lock(owner.mutex_);

    fabric::readiness outer, inner;
    owner.prepare_readiness(outer, {});

    if (!outer.traffic.grant_funds(plan, grant) ||
        !outer.traffic.try_spend(plan, grant))
      return false;

    owner.prepare_readiness(inner, {});

    if (outer.traffic.grant_funds(plan, grant) ||
        !inner.traffic.grant_funds(plan, grant))
      return false;

    outer.release_projection();
    owner.prepare_readiness(outer, {});

    return outer.traffic.grant_funds(plan, grant) &&
           inner.traffic.grant_funds(plan, grant);
  }

  static bool aged_adoption_recalls_grant(fabric &owner,
                                          work const &item) noexcept {
    std::lock_guard lock(owner.mutex_);

    fabric::readiness current;
    owner.inspect(current);
    owner.ingress_window_.store(fabric::ingress_window::open,
                                std::memory_order_release);
    auto const published = owner.try_ingress(item);

    fabric::index_set adopted;

    bool const arrived = owner.adopt_ingress(adopted);
    if (published != publication::accepted || !arrived)
      return false;

    // Exercise incremental recall directly. A fresh steady-clock publication
    // normally reaches its age boundary in a later scheduling turn.
    auto *entry = owner.find_identity(item.context);
    if (!entry)
      return false;

    entry->bypass = 0;

    return owner.prepare_incremental_readiness(current, adopted);
  }

  static auto bypass_count(fabric &owner, void const *identity) noexcept
      -> unsigned {
    std::lock_guard lock(owner.mutex_);

    auto const *entry = owner.find_identity(identity);
    if (!entry)
      std::abort();

    return owner.bypass_count(*entry);
  }

  static bool stage_and_adopt(fabric &owner, work const &item) noexcept {
    std::lock_guard lock(owner.mutex_);
    owner.ingress_window_.store(fabric::ingress_window::open,
                                std::memory_order_release);
    auto const published = owner.try_ingress(item);
    auto const *entry = owner.find_identity(item.context);
    const bool paused = entry && entry->bypass == slot::paused_bypass;

    fabric::index_set adopted;

    return owner.adopt_ingress(adopted) && published == publication::accepted &&
           paused;
  }

  static void move_bypass_to_rollover(fabric &owner) noexcept {
    std::lock_guard lock(owner.mutex_);
    const auto offset = owner.last_bypass_epoch - owner.bypass_epoch_;

    for (auto &storage : owner.slots_)
      if (storage.entry && storage.entry->bypass != 0 &&
          storage.entry->bypass < slot::paused_bypass)
        storage.entry->bypass += offset;

    owner.bypass_epoch_ += offset;
  }

  static bool selective_assessment_matches_full(fabric &owner) noexcept {
    std::lock_guard lock(owner.mutex_);

    fabric::readiness indexed, full;
    owner.prepare_readiness(indexed, {});

    std::array<bool, fabric::max_slots> funded{};

    for (std::size_t i = 0; i != owner.slots_.size(); ++i)
      if (auto const &entry = owner.slots_[i].entry)
        funded[i] = owner.payload_ready(*entry, indexed);

    owner.prepare_readiness(full, {}, true);

    if (indexed.global != full.global || indexed.wake != full.wake)
      return false;

    for (std::size_t worker = 0; worker != owner.lanes_.size(); ++worker)
      if (owner.core_permits(indexed, worker) !=
          owner.core_permits(full, worker))
        return false;

    for (std::size_t i = 0; i != owner.slots_.size(); ++i)
      if (auto const &entry = owner.slots_[i].entry;
          entry && funded[i] != owner.payload_ready(*entry, full))
        return false;

    return true;
  }
};
} // namespace sched_flow::cpu::workers

namespace {
using namespace sched_flow::cpu;
using namespace std::chrono_literals;

void check(bool value) {
  if (!value)
    std::abort();
}

void refill() {
  admission::configuration_policy policy{};

  policy.root = {{10, 0, 0, 0}, {2, 0, 0, 0}};
  policy.classes[2] = policy.root;

  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array<workers::slot, 4> queue{};

  std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {2, 0, 0, 0}, 1, {}, {});

  unsigned executions{};

  auto execute = +[](void *data) noexcept { ++*static_cast<unsigned *>(data); };

  auto finish = +[](void *, workers::outcome result) noexcept {
    check(result == workers::outcome::value);
  };

  unsigned vectors{};

  workers::work task{{admission::service_class::normal, {2, 0, 0, 0}, {}},
                     workers::placement::task,
                     &executions,
                     execute,
                     finish};
  workers::work vector{{admission::service_class::normal, {2, 0, 0, 0}, {}},
                       workers::placement::vector,
                       &vectors,
                       execute,
                       finish};

  check(fabric.publish(task) == workers::publication::accepted);
  check(fabric.publish(vector) == workers::publication::accepted);
  check(fabric.drive(0, admission::tick{}).progressed);
  auto wait = fabric.drive(0, admission::tick{199'999'999});

  check(!wait.progressed && wait.wake == admission::tick{200ms});

  check(fabric.drive(0, admission::tick{200'000'000}).progressed);

  check(executions == 1 && vectors == 1);
}

void idle_drive_refills_traffic() {
  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root = {{10, 0, 0, 0}, {1, 0, 0, 0}};
  policy.classes[static_cast<std::size_t>(normal)] = policy.root;

  std::array cores{admission::core_state{1}};

  const std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 1> queue{};
  workers::fabric fabric(workers::fabric::checked{}, queue, cores, lanes,
                         policy, {1, 0, 0, 0}, 1, {}, {}, {}, 0, true);
  check(fabric.valid());

  unsigned completed{};
  const workers::work item{
      {normal, {1, 0, 0, 0}, {}},
      workers::placement::task,
      &completed,
      nullptr,
      +[](void *context, workers::outcome result) noexcept {
        check(result == workers::outcome::value);

        check(++*static_cast<unsigned *>(context) == 1);
      }};
  check(fabric.publish(item) == workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);
  const auto drained = fabric.try_usage();
  check(drained && drained->permits_and_tokens.root_balance[0] == 0);

  check(!fabric.drive(0, admission::tick{100ms}).progressed);
  check(fabric.reconfigure(policy, admission::tick{99ms}) ==
        std::unexpected(admission::error::stale_time));
  fabric.finish();
  const auto refilled = fabric.try_usage();
  check(refilled && refilled->permits_and_tokens.root_balance[0] ==
                        admission::credit_per_unit);

  check(completed == 1 && fabric.drive(0, admission::tick{100ms}).retired);
}

void yielded_segments_reacquire_admission() {
  admission::configuration_policy policy{};

  policy.root = {{10, 0, 0, 0}, {1, 0, 0, 0}};
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{1}};

  std::array<workers::slot, 1> queue{};

  std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 0}, 1, {}, {});

  struct observation {
    unsigned steps{};
    unsigned completions{};
    workers::outcome result{workers::outcome::rejected};
    std::optional<sched_flow::control::operation_control::drain_ref> ack{};
  } state;
  workers::work item{
      .plan = {admission::service_class::normal, {1, 0, 0, 0}, {}},
      .view = workers::placement::vector,
      .context = &state,
      .execute = nullptr,
      .complete =
          +[](void *context, workers::outcome result) noexcept {
            auto &state = *static_cast<observation *>(context);

            ++state.completions;
            state.result = result;
          },
      .step =
          +[](void *context) noexcept {
            return ++static_cast<observation *>(context)->steps < 2;
          }};
  check(fabric.publish(item) == workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);

  check(state.steps == 1 && state.completions == 0);

  check(fabric.publish(item) == workers::publication::full);
  auto deferred = fabric.drive(0, admission::tick{99ms});

  check(!deferred.progressed && deferred.wake == admission::tick{100ms});

  check(fabric.drive(0, admission::tick{100ms}).progressed);

  check(state.steps == 2 && state.completions == 1 &&
        state.result == workers::outcome::value);
  state.steps = 0;
  state.completions = 0;
  item.retire =
      +[](void *context,
          sched_flow::control::operation_control::drain_ref &&ack) noexcept {
        static_cast<observation *>(context)->ack.emplace(std::move(ack));
      };

  check(fabric.publish(item) == workers::publication::accepted);
  check(fabric.drive(0, admission::tick{200ms}).progressed);
  check(fabric.stop(&state));
  check(fabric.drive(0, admission::tick{200ms}).progressed);

  if (!state.ack)
    std::abort();

  check(state.completions == 0);

  check(!fabric.drive(0, admission::tick{200ms}).progressed);

  std::move(*state.ack).complete();
  state.ack.reset();

  check(fabric.drive(0, admission::tick{200ms}).progressed);

  check(state.steps == 1 && state.completions == 1 &&
        state.result == workers::outcome::stopped);

  // The next refill must leave the cancelled segment retired.
  auto const next_refill = admission::tick{300ms};
  check(!fabric.drive(0, next_refill).progressed);
  fabric.finish();
  check(fabric.publish(item) == workers::publication::closed);
  check(fabric.drive(0, next_refill).retired);

  check(state.steps == 1 && state.completions == 1);
}

void worker_owned_segment_continuation() {
  enum class scenario { drain, stop_before, stop_between, expire, compete };

  constexpr auto service = admission::service_class::normal;

  constexpr auto deadline = 500ms;

  for (auto const test :
       {scenario::drain, scenario::stop_before, scenario::stop_between,
        scenario::expire, scenario::compete}) {
    std::array cores{admission::core_state{1}};

    const std::array lanes{workers::lane{0, true}};

    std::array<workers::slot, 2> queue{};

    admission::configuration_policy policy{admission::mode::observe, {}, {}};
    workers::fabric fabric(workers::fabric::checked{}, queue, cores, lanes,
                           policy, {1, 0, 0, 0}, 1, {}, {}, {}, 0, true);
    check(fabric.valid());

    // The fabric epoch precedes this reading. After this bound the
    // operation's deadline has passed, regardless of thread scheduling.
    const auto expires_by = workers::fabric::clock::now() + deadline;

    struct observation {
      workers::fabric &fabric;
      scenario test;
      std::binary_semaphore entered{0};
      std::binary_semaphore resume{0};
      std::binary_semaphore done{0};
      std::atomic<bool> stop{};
      unsigned steps{};
      unsigned settlements{};
      unsigned deliveries{};
      bool competitor_ran{};
      workers::outcome result{workers::outcome::rejected};
    } state{fabric, test};
    workers::work const vector{
        .plan = {service,
                 {1, 0, 0, 0},
                 test == scenario::expire
                     ? std::optional<admission::tick>{deadline}
                     : std::nullopt},
        .view = workers::placement::vector,
        .context = &state,
        .execute = nullptr,
        .complete =
            +[](void *context, workers::outcome result) noexcept {
              auto &state = *static_cast<observation *>(context);

              check(++state.deliveries == 1);
              state.result = result;
              state.done.release();
            },
        .step =
            +[](void *context) noexcept {
              auto &state = *static_cast<observation *>(context);

              const auto usage = state.fabric.try_usage();
              check(usage && usage->permits_and_tokens.active == 1);

              ++state.steps;

              if (state.steps == 2 && state.test != scenario::drain) {
                state.entered.release();
                check(state.resume.try_acquire_for(3s));
              }

              if (state.steps == 3 && state.test == scenario::compete)
                check(state.competitor_ran);

              return state.steps < 19;
            },
        .observer = {&state, nullptr,
                     +[](void *context) noexcept {
                       ++static_cast<observation *>(context)->settlements;
                     }},
        .stop = {&state.stop,
                 +[](void const *context) noexcept {
                   return static_cast<std::atomic<bool> const *>(context)->load(
                       std::memory_order_acquire);
                 }},
        .bounded_stop = true};
    check(fabric.publish(vector, true) == workers::publication::accepted);

    if (test == scenario::stop_before)
      state.stop.store(true, std::memory_order_release);

    std::thread worker([&] { fabric.run(0); });

    if (test == scenario::stop_between || test == scenario::expire ||
        test == scenario::compete) {
      check(state.entered.try_acquire_for(3s));

      if (test == scenario::stop_between)
        state.stop.store(true, std::memory_order_release);
      if (test == scenario::expire)
        std::this_thread::sleep_until(expires_by);
      if (test == scenario::compete) {
        workers::work const task{
            .plan = {service, {}, {}},
            .view = workers::placement::task,
            .context = &state.competitor_ran,
            .execute =
                +[](void *context) noexcept {
                  *static_cast<bool *>(context) = true;
                },
            .complete =
                +[](void *, workers::outcome result) noexcept {
                  check(result == workers::outcome::value);
                },
            .priority = 1};
        check(fabric.publish(task, true) == workers::publication::accepted);
      }

      state.resume.release();
    }

    check(state.done.try_acquire_for(3s));

    fabric.finish();

    worker.join();

    if (test == scenario::stop_before || test == scenario::stop_between) {
      check(state.steps == (test == scenario::stop_before ? 0U : 2U));
      check(state.result == workers::outcome::stopped);
    } else if (test == scenario::expire) {
      check(state.steps == 2 && state.result == workers::outcome::expired);
    } else {
      check(state.steps == 19 && state.result == workers::outcome::value);
    }

    const auto usage = fabric.try_usage();

    check(state.settlements == state.steps && state.deliveries == 1);
    check(usage && usage->occupied == 0 && usage->delivering == 0 &&
          usage->permits_and_tokens.active == 0 &&
          usage->permits_and_tokens.observed[0] == state.steps);
  }
}

void native_refill() {
  admission::configuration_policy policy{};

  policy.root = {{20, 0, 0, 0}, {1, 0, 0, 0}};
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{1}, admission::core_state{1}};

  std::array<workers::slot, 3> queue{};

  std::array lanes{workers::lane{0, false}, workers::lane{1, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 0}, 1, {}, {});

  std::array<workers::fabric::clock::time_point, 2> times{};

  auto execute = +[](void *data) noexcept {
    *static_cast<workers::fabric::clock::time_point *>(data) =
        workers::fabric::clock::now();
  };

  auto complete = +[](void *, workers::outcome result) noexcept {
    check(result == workers::outcome::value);
  };
  for (auto &time : times) {
    check(fabric.publish({{admission::service_class::normal, {1, 0, 0, 0}, {}},
                          workers::placement::vector,
                          &time,
                          execute,
                          complete}) == workers::publication::accepted);
  }

  auto start = workers::fabric::clock::now();

  fabric.finish();
  std::thread task_driver([&] { fabric.run(0); });
  std::thread vector_driver([&] { fabric.run(1); });

  task_driver.join();

  vector_driver.join();

  check(times[0] >= start);
  check(std::max(times[0], times[1]) - start >= 50ms);
}

void stop_orders_against_commit() {
  using enum workers::work_transition;

  for (const auto boundary : {eligible, dispatched, ended}) {
    admission::configuration_policy policy{};

    policy.root = {{}, {1, 0, 0, 0}};
    policy.classes[2] = policy.root;

    std::array cores{admission::core_state{1}};

    std::array<workers::slot, 1> queue{};

    const std::array lanes{workers::lane{0, true}};
    workers::fabric fabric(workers::fabric::checked{}, queue, cores, lanes,
                           policy, {1, 0, 0, 0}, 1, {}, {}, {}, 0, true);
    check(fabric.valid());

    struct observation {
      workers::work_transition boundary;
      std::atomic<bool> stop{};
      unsigned executed{};
      unsigned deliveries{};
    } state{boundary};
    const workers::work item{
        .plan = {admission::service_class::normal, {1, 0, 0, 0}, {}},
        .view = workers::placement::vector,
        .context = &state,
        .execute = nullptr,
        .complete =
            +[](void *context, workers::outcome result) noexcept {
              auto &seen = *static_cast<observation *>(context);

              check(result == workers::outcome::stopped);

              check(++seen.deliveries == 1);
            },
        .step =
            +[](void *context) noexcept {
              ++static_cast<observation *>(context)->executed;
              return false;
            },
        .observer = {&state,
                     +[](void *context, workers::work_transition transition,
                         admission::traffic const &, std::size_t,
                         admission::tick) noexcept {
                       auto &seen = *static_cast<observation *>(context);

                       if (transition == seen.boundary)
                         seen.stop.store(true, std::memory_order_release);
                     }},
        .stop = {&state,
                 +[](void const *context) noexcept {
                   return static_cast<observation const *>(context)->stop.load(
                       std::memory_order_acquire);
                 }},
        .bounded_stop = true};
    check(fabric.publish(item) == workers::publication::accepted);
    check(fabric.drive(0, {}).progressed);
    const auto sample = fabric.try_usage();
    check(sample && sample->occupied == 0 &&
          sample->permits_and_tokens.active == 0 &&
          sample->permits_and_tokens.root_balance[0] ==
              (boundary == eligible ? admission::credit_per_unit : 0));
    check(state.deliveries == 1 &&
          state.executed == (boundary == ended ? 1U : 0U));
  }
}

struct event {
  unsigned id;
  std::span<unsigned> order;
  unsigned *count;
  workers::outcome result{workers::outcome::rejected};
  std::binary_semaphore *done{};

  auto work(admission::service_class cls,
            workers::placement placement = workers::placement::task) noexcept
      -> workers::work {
    return {{cls, {}, {}},
            placement,
            this,
            nullptr,
            +[](void *context, workers::outcome result) noexcept {
              auto &entry = *static_cast<event *>(context);

              entry.result = result;
              entry.order[(*entry.count)++] = entry.id;

              if (entry.done != nullptr)
                entry.done->release();
            }};
  }
};

void bypass_eligibility_and_failed_commit() {
  using enum admission::service_class;

  using enum workers::publication;

  using access = workers::fabric_test_access;

  admission::configuration_policy policy{};

  std::array cores{admission::core_state{1}, admission::core_state{1}};

  std::array<workers::slot, 5> slots{};

  const std::array lanes{workers::lane{0, true}, workers::lane{1, true}};

  workers::service_policy service;

  service.bypass = 2;

  workers::fabric fabric(slots, cores, lanes, policy, {}, 1, service, {});

  std::array<unsigned, 6> order{};

  unsigned completed{};
  event old{0, order, &completed}, dependency{1, order, &completed},
      attempt{2, order, &completed}, staged{3, order, &completed},
      expired{4, order, &completed}, last{5, order, &completed};
  auto pending = dependency.work(normal);

  pending.ready = false;
  pending.plan.deadline = admission::tick{10ms};

  check(fabric.publish(old.work(normal)) == accepted);
  check(fabric.publish(pending) == accepted);

  std::atomic<bool> stop{};

  auto failing = attempt.work(normal);

  failing.priority = 1;
  failing.observer = {&stop,
                      +[](void *context, workers::work_transition transition,
                          admission::traffic const &, std::size_t,
                          admission::tick) noexcept {
                        if (transition == workers::work_transition::eligible)
                          static_cast<std::atomic<bool> *>(context)->store(
                              true, std::memory_order_relaxed);
                      }};
  failing.stop = {
      &stop, +[](void const *context) noexcept {
        return static_cast<std::atomic<bool> const *>(context)->load(
            std::memory_order_relaxed);
      }};
  failing.bounded_stop = true;

  check(fabric.publish(failing) == accepted);
  check(fabric.drive(0, {}).progressed);

  check(attempt.result == workers::outcome::stopped);

  // Eager counters for old, blocked and staged, updated at each attempt.
  std::array<unsigned, 3> eager{};
  const auto advance = [&](std::array<bool, 3> eligible) {
    for (std::size_t i = 0; i != eager.size(); ++i)
      if (eligible[i])
        eager[i] = std::min(eager[i] + 1, service.bypass);
  };
  advance({true, false, false});

  check(access::bypass_count(fabric, &old) == eager[0]);
  check(access::bypass_count(fabric, &dependency) == eager[1]);
  access::move_bypass_to_rollover(fabric);

  auto later = staged.work(normal);

  later.priority = 10;

  check(access::stage_and_adopt(fabric, later));
  check(access::bypass_count(fabric, &staged) == eager[2]);
  check(fabric.ready(&dependency));
  check(fabric.ready(&dependency)); // Already eligible.
  check(fabric.drive(0, {}).progressed);

  advance({true, true, true});

  check(order[1] == dependency.id); // Deadline outranks priority.
  check(access::bypass_count(fabric, &old) == eager[0]);
  check(access::bypass_count(fabric, &staged) == eager[2]);
  check(fabric.drive(0, {}).progressed);

  advance({true, false, true});

  check(order[2] == old.id); // Aging outranks the staged priority.
  check(access::bypass_count(fabric, &staged) == eager[2]);

  auto due = expired.work(normal);

  due.plan.deadline = admission::tick{1ms};

  check(fabric.publish(due) == accepted);

  auto remote = last.work(normal);

  remote.core = 1;

  check(fabric.publish(remote) == accepted);
  check(fabric.stop(&staged));
  check(fabric.drive(0, admission::tick{1ms}).progressed);
  check(fabric.drive(0, admission::tick{1ms}).progressed);

  check(staged.result == workers::outcome::stopped);

  check(expired.result == workers::outcome::expired);

  check(access::bypass_count(fabric, &last) == 0);
  fabric.finish();
  check(fabric.drive(1, admission::tick{1ms}).retired);

  check(completed == order.size() && order.back() == last.id);
}

void bound_candidate_selection() {
  using enum admission::service_class;

  using enum workers::publication;

  std::array cores{admission::core_state{1}, admission::core_state{1},
                   admission::core_state{1}};

  std::array<workers::slot, 8> slots{};

  const std::array lanes{workers::lane{0, false}, workers::lane{0, true},
                         workers::lane{1, true}, workers::lane{2, false}};
  workers::fabric fabric(slots, cores, lanes, {}, {}, 2, {}, {});

  std::array<unsigned, 6> order{};

  unsigned completed{};
  event remote{0, order, &completed}, local_task{1, order, &completed},
      local_vector{2, order, &completed}, dependency{3, order, &completed},
      control{4, order, &completed}, reused{5, order, &completed};
  auto remote_work = remote.work(normal);

  remote_work.core = 1;
  remote_work.priority = 100;

  auto task = local_task.work(normal);

  task.core = 0;

  auto vector = local_vector.work(normal, workers::placement::vector);

  vector.core = 0;

  auto blocked = dependency.work(normal);

  blocked.core = 2;
  blocked.ready = false;

  auto cancelled = control.work(normal);

  cancelled.core = 1;

  check(fabric.publish(remote_work) == accepted);
  check(fabric.publish(task) == accepted);
  check(fabric.publish(vector) == accepted);
  check(workers::fabric_test_access::stage_and_adopt(fabric, blocked));
  check(fabric.publish(cancelled) == accepted);
  check(fabric.stop(&control));
  check(fabric.drive(0, {}).progressed);
  check(fabric.drive(0, {}).progressed);
  check(!fabric.drive(0, {}).progressed);
  check(fabric.drive(1, {}).progressed);
  check(fabric.drive(2, {}).progressed);
  check(!fabric.drive(3, {}).progressed);
  check(fabric.ready(&dependency));
  check(fabric.drive(3, {}).progressed);

  auto next = reused.work(normal);

  next.core = 2;

  check(fabric.publish(next) == accepted);
  check(!fabric.drive(2, {}).progressed);
  fabric.finish();
  check(fabric.drive(3, {}).retired);

  check(completed == order.size());
  check(order == std::array{4U, 1U, 2U, 0U, 3U, 5U});
}

void identity_collision_and_reuse() {
  using enum admission::service_class;

  using enum workers::publication;

  std::array cores{admission::core_state{1}};

  std::array<workers::slot, 5> slots{};

  const std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(slots, cores, lanes, {}, {}, 1, {}, {}, {}, 1);

  std::array<event, 128> candidates{};

  std::array<std::array<event *, 4>, 16> buckets{};

  std::array<unsigned, 16> count{};

  std::array<unsigned, 6> order{};

  unsigned completed{};

  for (auto &candidate : candidates) {
    const auto bucket =
        workers::fabric_test_access::identity_bucket(fabric, &candidate);

    auto &size = count[bucket];
    if (size != buckets[bucket].size())
      buckets[bucket][size++] = &candidate;
  }

  const auto cluster = std::ranges::find(count.rbegin(), count.rend(), 4U);
  check(cluster != count.rend());
  const auto &collision = buckets[count.rend() - cluster - 1];

  for (unsigned i = 0; i != collision.size(); ++i)
    *collision[i] = {i, order, &completed};

  check(fabric.publish(collision[0]->work(normal)) == accepted);

  auto dependency = collision[1]->work(normal);

  dependency.ready = false;

  check(fabric.publish(dependency) == accepted);
  check(workers::fabric_test_access::stage_and_adopt(
      fabric, collision[2]->work(normal)));
  check(fabric.publish(collision[3]->work(normal)) == accepted);

  event control{4, order, &completed};
  auto reserved = control.work(normal);

  reserved.reserved = true;

  check(fabric.publish(reserved) == accepted);
  check(fabric.stop(collision[0]));
  check(fabric.drive(0, {}).progressed);
  check(fabric.publish(collision[3]->work(normal)) == invalid);
  check(!fabric.stop(collision[0]));
  check(fabric.ready(collision[1]));
  check(fabric.stop(collision[2]));
  check(fabric.publish(collision[0]->work(normal)) == accepted);

  fabric.finish();
  for (unsigned step = 0; step != 5; ++step) {
    const auto drive = fabric.drive(0, {});

    check(drive.progressed && drive.retired == (step == 4));
  }

  std::ranges::sort(order);
  check(completed == order.size());
  check(order == std::array{0U, 0U, 1U, 2U, 3U, 4U});
}

void selective_assessment_after_policy_and_readiness_changes() {
  using enum admission::service_class;

  using enum workers::publication;

  using access = workers::fabric_test_access;

  admission::configuration_policy policy{};

  policy.root = {{10, 0, 0, 0}, {2, 0, 0, 0}};
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{1}};

  std::array<workers::slot, 5> slots{};

  const std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(slots, cores, lanes, policy, {2, 0, 0, 0}, 1, {}, {});

  std::array<unsigned, 4> order{};

  unsigned count{};
  event ready{0, order, &count}, dependency{1, order, &count},
      metered{2, order, &count}, dated{3, order, &count};
  auto blocked = dependency.work(normal);

  blocked.ready = false;

  auto costly = metered.work(normal);

  costly.plan.charge[0] = 2;

  auto due = dated.work(normal);

  due.plan.deadline = admission::tick{1ms};

  check(fabric.publish(ready.work(normal)) == accepted);
  check(fabric.publish(blocked) == accepted);
  check(fabric.publish(costly) == accepted);
  check(fabric.publish(due) == accepted);
  check(access::selective_assessment_matches_full(fabric));
  check(fabric.ready(&dependency));
  check(fabric.stop(&ready));

  // Policy and balances may change without advancing the accounting clock.
  policy.root.burst[0] = 1;
  policy.classes[2] = policy.root;

  check(fabric.reconfigure(policy, admission::tick{}).has_value());
  check(access::selective_assessment_matches_full(fabric));
  check(fabric.drive(0, admission::tick{1ms}).progressed);
  check(access::selective_assessment_matches_full(fabric));

  fabric.finish();
  for (unsigned turn = 0; turn != 3; ++turn) {
    const auto drive = fabric.drive(0, admission::tick{1ms});

    check(drive.progressed && drive.retired == (turn == 2));
  }

  check(count == order.size());

  check(ready.result == workers::outcome::stopped);

  check(dependency.result == workers::outcome::value);

  check(metered.result == workers::outcome::rejected);

  check(dated.result == workers::outcome::expired);
}

void publication_during_assessment() {
  using enum admission::service_class;

  using enum workers::publication;

  std::array cores{admission::core_state{1}, admission::core_state{1},
                   admission::core_state{1}, admission::core_state{1},
                   admission::core_state{1}, admission::core_state{1},
                   admission::core_state{1}, admission::core_state{1}};

  std::array<workers::lane, 8> lanes;
  for (std::size_t i = 0; i != lanes.size(); ++i)
    lanes[i] = {i, true};

  std::array<workers::slot, 4> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {}, {}, 1);

  struct pause {
    std::atomic<bool> armed{};
    mutable std::binary_semaphore entered{0}, resume{0};
    mutable std::atomic<bool> blocked{};

    static bool stop(void const *context) noexcept {
      auto const &gate = *static_cast<pause const *>(context);

      if (gate.armed.load(std::memory_order_acquire) &&
          !gate.blocked.exchange(true, std::memory_order_relaxed)) {
        gate.entered.release();
        check(gate.resume.try_acquire_for(3s));
      }

      return false;
    }
  } assessment, stop_query;

  struct completion {
    std::binary_semaphore done{0};
    workers::outcome result{workers::outcome::rejected};
    unsigned deliveries{};

    auto work(std::size_t core) noexcept -> workers::work {
      return {{normal, {}, {}},
              workers::placement::task,
              this,
              nullptr,
              +[](void *context, workers::outcome result) noexcept {
                auto &seen = *static_cast<completion *>(context);

                check(++seen.deliveries == 1);
                seen.result = result;
                seen.done.release();
              },
              core};
    }
  } blocker, queued, dependency, reserved, excess;

  std::thread parked([&] { fabric.run(1); });

  const auto deadline = workers::fabric::clock::now() + 3s;
  while (!fabric.inspect_parking(1).parked) {
    check(workers::fabric::clock::now() < deadline);

    std::this_thread::yield();
  }

  auto probe = blocker.work(0);

  probe.ready = false;
  probe.stop = {&assessment, &pause::stop};
  probe.bounded_stop = true;

  check(fabric.publish(probe, true) == accepted);

  auto ordinary = queued.work(0);

  ordinary.stop = {&stop_query, &pause::stop};

  stop_query.armed.store(true, std::memory_order_relaxed);

  check(fabric.publish(ordinary, true) == accepted);
  std::thread driver([&] {
    assessment.armed.store(true, std::memory_order_release);

    fabric.run(0);
  });

  check(assessment.entered.try_acquire_for(3s));

  auto deferred = dependency.work(0);

  deferred.ready = false;

  check(fabric.publish(deferred) == busy);
  check(fabric.publish(deferred, true) == accepted);
  check(fabric.publish(deferred, true) == invalid);
  check(fabric.publish(excess.work(0), true) == full);

  auto control = reserved.work(1);

  control.reserved = true;

  check(fabric.publish(control, true) == accepted);
  check(fabric.publish(control, true) == full);

  assessment.resume.release();

  // The staged slot must wake its core while the other worker queries a
  // stop token outside the fabric gate.
  check(stop_query.entered.try_acquire_for(3s));

  check(reserved.done.try_acquire_for(3s));

  stop_query.resume.release();

  check(fabric.stop(&blocker));
  check(fabric.stop(&dependency));
  fabric.finish();
  check(fabric.publish(excess.work(0), true) == closed);

  driver.join();

  parked.join();

  check(blocker.deliveries == 1 && queued.deliveries == 1 &&
        dependency.deliveries == 1 && reserved.deliveries == 1 &&
        excess.deliveries == 0);
  check(blocker.result == workers::outcome::stopped &&
        queued.result == workers::outcome::value &&
        dependency.result == workers::outcome::stopped &&
        reserved.result == workers::outcome::value &&
        excess.result == workers::outcome::rejected);
}

void ingress_topologies() {
  using enum admission::service_class;

  using enum workers::publication;

  const auto exercise = [](std::size_t worker_count, bool smt,
                           bool restricted) {
    std::array<admission::core_state, 16> cores{};

    std::array<workers::lane, 16> lanes{};

    for (std::size_t worker = 0; worker != worker_count; ++worker) {
      const auto core = smt ? 0 : (restricted ? 2 + worker * 3 : worker);
      lanes[worker] = {core, true};
    }

    std::array<workers::slot, 4> queue{};
    workers::fabric fabric(queue, cores, std::span{lanes}.first(worker_count),
                           {}, {}, 1, {}, {}, {}, 0);

    struct pause {
      mutable std::binary_semaphore entered{0};
      mutable std::binary_semaphore resume{0};
      mutable std::atomic<bool> armed{true};

      static bool stop(void const *context) noexcept {
        auto const &gate = *static_cast<pause const *>(context);

        if (gate.armed.exchange(false, std::memory_order_acq_rel)) {
          gate.entered.release();
          check(gate.resume.try_acquire_for(3s));
        }

        return false;
      }
    } assessment;

    struct completion {
      std::binary_semaphore done{0};
      unsigned deliveries{};
      workers::outcome result{workers::outcome::rejected};

      auto work() noexcept -> workers::work {
        return {{normal, {}, {}},
                workers::placement::task,
                this,
                nullptr,
                +[](void *context, workers::outcome outcome) noexcept {
                  auto &seen = *static_cast<completion *>(context);

                  ++seen.deliveries;
                  seen.result = outcome;
                  seen.done.release();
                }};
      }
    } blocked, backlog, staged;
    auto blocker = blocked.work();

    blocker.ready = false;
    blocker.stop = {&assessment, &pause::stop};
    blocker.bounded_stop = true;

    check(fabric.publish(blocker, true) == accepted);

    auto queued = backlog.work();

    queued.view = workers::placement::vector;
    queued.ready = false;

    check(fabric.publish(queued, true) == accepted);

    std::array<std::thread, 16> drivers;
    for (std::size_t worker = 0; worker != worker_count; ++worker)
      drivers[worker] = std::thread([&, worker] { fabric.run(worker); });

    check(assessment.entered.try_acquire_for(3s));

    auto staged_item = staged.work();

    staged_item.ready = false;

    check(fabric.publish(staged_item, true) == accepted);

    std::binary_semaphore cancellation_started{0};
    std::thread cancellation([&] {
      cancellation_started.release();

      check(fabric.stop(&staged));
    });
    cancellation_started.acquire();

    assessment.resume.release();

    check(staged.done.try_acquire_for(3s));

    cancellation.join();

    check(fabric.stop(&blocked));
    check(fabric.stop(&backlog));
    fabric.finish();

    for (std::size_t worker = 0; worker != worker_count; ++worker)
      drivers[worker].join();

    check(blocked.deliveries == 1 &&
          blocked.result == workers::outcome::stopped);

    check(backlog.deliveries == 1 &&
          backlog.result == workers::outcome::stopped);

    check(staged.deliveries == 1 && staged.result == workers::outcome::stopped);
  };
  exercise(1, false, false);
  exercise(4, false, false);
  exercise(8, false, false);
  exercise(16, false, false);
  exercise(4, true, false);
  exercise(4, false, true);
}

void ingress_empty_after_rejection() {
  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 3> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {}, {}, 0);

  struct pause {
    mutable std::binary_semaphore entered{0};
    mutable std::binary_semaphore resume{0};
    mutable std::atomic<bool> armed{true};

    static bool stop(void const *context) noexcept {
      auto const &gate = *static_cast<pause const *>(context);

      if (gate.armed.exchange(false, std::memory_order_acq_rel)) {
        gate.entered.release();
        check(gate.resume.try_acquire_for(3s));
      }

      return false;
    }
  } assessment;

  struct completion {
    unsigned deliveries{};
    workers::outcome result{workers::outcome::rejected};
  } state, backlog_state;
  auto blocker =
      workers::work{.plan = {admission::service_class::normal, {}, {}},
                    .view = workers::placement::task,
                    .context = &state,
                    .execute = nullptr,
                    .complete =
                        +[](void *context, workers::outcome result) noexcept {
                          auto &seen = *static_cast<completion *>(context);

                          ++seen.deliveries;
                          seen.result = result;
                        },
                    .stop = {&assessment, &pause::stop},
                    .bounded_stop = true};

  blocker.ready = false;

  check(fabric.publish(blocker, true) == workers::publication::accepted);
  auto backlog = blocker;

  backlog.context = &backlog_state;
  backlog.view = workers::placement::vector;
  backlog.stop = {};
  backlog.bounded_stop = false;

  check(fabric.publish(backlog, true) == workers::publication::accepted);
  std::thread driver([&] { fabric.run(0); });

  check(assessment.entered.try_acquire_for(3s));

  check(fabric.publish(blocker, true) == workers::publication::invalid);

  assessment.resume.release();

  check(fabric.stop(&state));
  check(fabric.stop(&backlog_state));
  fabric.finish();

  driver.join();

  check(state.deliveries == 1 && state.result == workers::outcome::stopped);

  check(backlog_state.deliveries == 1 &&
        backlog_state.result == workers::outcome::stopped);
}

void ingress_shutdown_race() {
  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 4> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {}, {}, 0);

  struct pause {
    mutable std::binary_semaphore entered{0};
    mutable std::binary_semaphore resume{0};
    mutable std::atomic<bool> armed{true};

    static bool stop(void const *context) noexcept {
      auto const &gate = *static_cast<pause const *>(context);

      if (gate.armed.exchange(false, std::memory_order_acq_rel)) {
        gate.entered.release();
        check(gate.resume.try_acquire_for(3s));
      }

      return false;
    }
  } assessment;

  struct completion {
    std::binary_semaphore done{0};
    workers::outcome result{workers::outcome::rejected};
    unsigned deliveries{};

    auto work() noexcept -> workers::work {
      return {{admission::service_class::normal, {}, {}},
              workers::placement::task,
              this,
              nullptr,
              +[](void *context, workers::outcome result) noexcept {
                auto &seen = *static_cast<completion *>(context);

                ++seen.deliveries;
                seen.result = result;
                seen.done.release();
              }};
    }
  } first, second, staged;
  auto blocker = first.work();

  blocker.stop = {&assessment, &pause::stop};
  blocker.bounded_stop = true;

  check(fabric.publish(blocker, true) == workers::publication::accepted);
  check(fabric.publish(second.work(), true) == workers::publication::accepted);
  std::thread driver([&] { fabric.run(0); });

  check(assessment.entered.try_acquire_for(3s));

  check(fabric.publish(staged.work(), true) == workers::publication::accepted);

  std::binary_semaphore shutdown_started{0};
  std::thread shutdown([&] {
    shutdown_started.release();

    fabric.finish();
  });
  shutdown_started.acquire();

  assessment.resume.release();

  check(first.done.try_acquire_for(3s));

  check(second.done.try_acquire_for(3s));

  check(staged.done.try_acquire_for(3s));

  shutdown.join();

  driver.join();

  check(first.deliveries == 1 && first.result == workers::outcome::value);

  check(second.deliveries == 1 && second.result == workers::outcome::value);

  check(staged.deliveries == 1 && staged.result == workers::outcome::value);
}

auto ingress_deadline_order(bool staged) -> std::array<unsigned, 2> {
  using enum admission::service_class;

  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 3> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {});

  std::array<unsigned, 3> order{};

  unsigned count{};

  std::binary_semaphore ordinary_done{0}, expired_done{0};

  event blocked{0, order, &count}, ordinary{1, order, &count},
      expired{2, order, &count};

  ordinary.done = &ordinary_done;
  expired.done = &expired_done;

  struct pause {
    mutable std::atomic<bool> armed{};
    mutable std::binary_semaphore entered{0}, resume{0};

    static bool stop(void const *context) noexcept {
      auto const &gate = *static_cast<pause const *>(context);

      if (gate.armed.exchange(false, std::memory_order_acq_rel)) {
        gate.entered.release();
        gate.resume.acquire();
      }

      return false;
    }
  } assessment;

  auto dependency = blocked.work(normal);

  dependency.ready = false;
  dependency.bounded_stop = true;
  dependency.stop = {&assessment, &pause::stop};

  check(fabric.publish(dependency) == workers::publication::accepted);
  check(fabric.publish(ordinary.work(normal)) ==
        workers::publication::accepted);

  auto expired_work = expired.work(normal);

  expired_work.plan.deadline = admission::tick{};

  if (!staged)
    check(fabric.publish(expired_work) == workers::publication::accepted);

  std::thread driver([&] {
    assessment.armed.store(true, std::memory_order_release);

    fabric.run(0);
  });

  check(assessment.entered.try_acquire_for(3s));

  if (staged)
    check(fabric.publish(expired_work, true) == workers::publication::accepted);

  assessment.resume.release();

  check(ordinary_done.try_acquire_for(3s));

  check(expired_done.try_acquire_for(3s));

  check(count == 2);

  check(fabric.stop(&blocked));
  fabric.finish();

  driver.join();

  check(count == 3);

  check(blocked.result == workers::outcome::stopped);

  check(expired.result == workers::outcome::expired);

  check(ordinary.result == workers::outcome::value);

  return {order[0], order[1]};
}

void incremental_ingress_deadline_order() {
  check(ingress_deadline_order(false) == ingress_deadline_order(true));

  const auto compare = [](admission::tick age, std::uint32_t bypass) {
    const auto run = [age, bypass](bool staged) {
      using enum admission::service_class;

      std::array<admission::core_state, 1> cores{admission::core_state{1}};

      std::array lanes{workers::lane{0, true}};

      std::array<workers::slot, 7> queue{};

      workers::service_policy service{{2, 1, 1, 1, 1, 1}, age, bypass};
      workers::fabric fabric(queue, cores, lanes, {}, {}, 1, service, {});

      std::array<unsigned, 7> order{};

      unsigned count{};

      std::binary_semaphore done0{0}, done1{0}, done2{0}, done3{0}, done4{0},
          done5{0};

      std::array<event, 6> events{
          event{0, order, &count}, event{1, order, &count},
          event{2, order, &count}, event{3, order, &count},
          event{4, order, &count}, event{5, order, &count}};

      std::array<std::binary_semaphore *, 6> completions{
          &done0, &done1, &done2, &done3, &done4, &done5};
      for (std::size_t i = 0; i != events.size(); ++i)
        events[i].done = completions[i];

      struct pause {
        mutable std::atomic<bool> armed{true};
        mutable std::binary_semaphore entered{0}, resume{0};
        static bool stop(void const *context) noexcept {
          auto const &gate = *static_cast<pause const *>(context);

          if (gate.armed.exchange(false, std::memory_order_acq_rel)) {
            gate.entered.release();
            gate.resume.acquire();
          }

          return false;
        }
      } assessment;

      struct blocked_state {
        std::array<unsigned, 7> *order;
        unsigned *count;
      } blocked{&order, &count};
      auto dependency =
          workers::work{{normal, {}, {}},
                        workers::placement::task,
                        &blocked,
                        nullptr,
                        +[](void *context, workers::outcome) noexcept {
                          auto &seen = *static_cast<blocked_state *>(context);

                          (*seen.order)[(*seen.count)++] = 99;
                        }};

      dependency.ready = false;
      dependency.bounded_stop = true;
      dependency.stop = {&assessment, &pause::stop};

      check(fabric.publish(dependency) == workers::publication::accepted);

      const std::array classes{critical,   normal,   interactive,
                               background, critical, normal};

      const std::array priorities{1, 0, 0, 0, 0, 1};

      const auto publish = [&](std::size_t i, bool realtime) {
        auto item = events[i].work(classes[i]);
        item.priority = priorities[i];

        check(fabric.publish(item, realtime) == workers::publication::accepted);
      };
      for (std::size_t i = 0; i != (staged ? 3 : events.size()); ++i)
        publish(i, false);

      std::thread driver([&] { fabric.run(0); });

      check(assessment.entered.try_acquire_for(3s));

      if (staged) {
        for (std::size_t i = 3; i != events.size(); ++i)
          publish(i, true);
      }

      assessment.resume.release();

      for (auto *completion : completions)
        check(completion->try_acquire_for(3s));

      check(count == 6);

      check(fabric.stop(&blocked));
      fabric.finish();

      driver.join();

      check(count == 7);

      return std::array{order[0], order[1], order[2],
                        order[3], order[4], order[5]};
    };
    auto const direct = run(false);
    auto const incremental = run(true);
    if (direct != incremental) {
      std::fprintf(stderr, "readiness equivalence failed age=%lld bypass=%u: ",
                   static_cast<long long>(age.count()), bypass);
      for (auto value : direct)
        std::fprintf(stderr, "%u ", value);
      std::fprintf(stderr, "vs ");
      for (auto value : incremental)
        std::fprintf(stderr, "%u ", value);
      std::fprintf(stderr, "\n");
      check(false);
    }
  };

  compare(admission::tick{1ns}, 100);
  compare(admission::tick{std::chrono::hours{1}}, 100);
  compare(admission::tick{std::chrono::hours{1}}, 1);
}

auto ingress_grant_recall_order(bool staged) -> std::array<unsigned, 2> {
  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root.burst[0] = 4;
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{1}, admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 4> queue{};

  std::array<grants::slot, 2> backing{};

  workers::service_policy service;

  service.age = 10ns;

  workers::fabric fabric(queue, cores, lanes, policy, {4, 0, 0, 0}, 1, service,
                         {}, {backing, {1, 0, 0, 0}, {3, 0, 0, 0}});
  auto const issued = fabric.issue_grant(1, normal, {3, 0, 0, 0}, 0ns);
  check(issued.has_value());
  auto const grant = *issued;

  std::array<unsigned, 2> order{};

  unsigned count{};

  std::binary_semaphore waiting_done{0}, incoming_done{0};

  event waiting{0, order, &count}, incoming{1, order, &count};

  waiting.done = &waiting_done;
  incoming.done = &incoming_done;

  struct pause {
    mutable std::atomic<bool> armed{true};
    mutable std::binary_semaphore entered{0}, resume{0};
    static bool stop(void const *context) noexcept {
      auto const &gate = *static_cast<pause const *>(context);

      if (gate.armed.exchange(false, std::memory_order_acq_rel)) {
        gate.entered.release();
        gate.resume.acquire();
      }

      return false;
    }
  } assessment;

  struct blocker_state {
    std::binary_semaphore done{0};
  } blocker;
  workers::work dependency{
      {normal, {}, {}},
      workers::placement::task,
      &blocker,
      nullptr,
      +[](void *context, workers::outcome result) noexcept {
        check(result == workers::outcome::stopped);

        static_cast<blocker_state *>(context)->done.release();
      }};

  dependency.ready = false;
  dependency.bounded_stop = true;
  dependency.stop = {&assessment, &pause::stop};

  check(fabric.publish(dependency) == workers::publication::accepted);

  auto first = waiting.work(normal);

  first.plan.charge[0] = 2;

  check(fabric.publish(first) == workers::publication::accepted);

  auto second = incoming.work(normal);

  second.plan.charge[0] = 1;

  if (!staged)
    check(fabric.publish(second) == workers::publication::accepted);

  std::thread driver([&] { fabric.run(0); });

  check(assessment.entered.try_acquire_for(3s));

  if (staged)
    check(fabric.publish(second, true) == workers::publication::accepted);

  assessment.resume.release();

  auto const park_deadline = workers::fabric::clock::now() + 3s;
  while (!fabric.inspect_parking(0).parked) {
    check(workers::fabric::clock::now() < park_deadline);

    std::this_thread::yield();
  }

  auto const recalled = fabric.recalled_grant(1);
  check(recalled && *recalled == grant);
  auto const report = fabric.prepare_grant_report(grant, true);
  check(report.has_value());
  check(fabric.settle_grant(*report) == grants::settlement::applied);

  check(waiting_done.try_acquire_for(3s));

  check(incoming_done.try_acquire_for(3s));

  check(count == 2);

  check(fabric.stop(&blocker));
  fabric.finish();

  check(blocker.done.try_acquire_for(3s));

  driver.join();

  return order;
}

void incremental_ingress_recall_order() {
  check(ingress_grant_recall_order(false) == ingress_grant_recall_order(true));

  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root.burst[0] = 4;
  policy.classes[static_cast<std::size_t>(normal)] = policy.root;

  std::array cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 2> queue{};

  std::array<grants::slot, 1> backing{};
  workers::fabric fabric(queue, cores, lanes, policy, {4, 0, 0, 0}, 1, {}, {},
                         {backing, {1, 0, 0, 0}, {3, 0, 0, 0}});
  auto const grant = fabric.issue_grant(0, normal, {3, 0, 0, 0}, 0ns);
  check(grant.has_value());

  std::array<unsigned, 1> order{};

  unsigned completed{};
  event incoming{0, order, &completed};
  auto item = incoming.work(normal);

  item.plan.charge[0] = 2;

  check(workers::fabric_test_access::aged_adoption_recalls_grant(fabric, item));
  check(fabric.recalled_grant(0) == grant);
  auto const report = fabric.prepare_grant_report(*grant, true);
  check(report.has_value());
  check(fabric.settle_grant(*report, 0ns) == grants::settlement::applied);
  check(fabric.drive(0, 0ns).progressed);

  check(completed == 1 && incoming.result == workers::outcome::value);
}

void weighted_deadline_and_control() {
  using enum admission::service_class;

  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array<workers::slot, 6> queue{};

  std::array lanes{workers::lane{0, true}};

  workers::service_policy service{{2, 1, 1, 1, 1, 1}, admission::tick{1s}, 16};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, service, {});

  std::array<unsigned, 6> order{};

  unsigned count{};
  std::array events{event{0, order, &count}, event{1, order, &count},
                    event{2, order, &count}, event{3, order, &count},
                    event{4, order, &count}, event{5, order, &count}};
  auto dependency = events[0].work(critical);

  dependency.ready = false;
  dependency.plan.deadline = 1ms;

  auto priority = events[1].work(critical);

  priority.priority = 1;

  auto due = events[2].work(critical, workers::placement::vector);

  due.plan.deadline = 10ms;

  check(fabric.publish(dependency) == workers::publication::accepted);
  check(fabric.publish(priority) == workers::publication::accepted);
  check(fabric.publish(due) == workers::publication::accepted);
  check(fabric.publish(events[3].work(critical)) ==
        workers::publication::accepted);
  check(fabric.publish(events[4].work(interactive)) ==
        workers::publication::accepted);
  check(fabric.publish(events[5].work(interactive)) ==
        workers::publication::accepted);

  check(fabric.publish(dependency) == workers::publication::full);
  for (auto time : {0ms, 0ms, 0ms, 0ms, 1ms})
    check(fabric.drive(0, admission::tick{time}).progressed);

  check((order == std::array<unsigned, 6>{2, 1, 4, 3, 0, 0}));

  check(events[0].result == workers::outcome::expired);
  check(fabric.stop(&events[5]));
  fabric.finish();
  check(fabric.publish(dependency) == workers::publication::closed);
  check(fabric.drive(0, admission::tick{1ms}).retired);

  check(events[5].result == workers::outcome::stopped);

  check(count == 6);
}

void accumulation() {
  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root = {{10, 0, 0, 0}, {2, 0, 0, 0}};
  policy.classes[2] = policy.root;

  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array<workers::slot, 4> queue{};

  std::array lanes{workers::lane{0, true}};

  workers::service_policy service;

  service.bypass = 1;

  workers::fabric fabric(queue, cores, lanes, policy, {2, 0, 0, 0}, 1, service,
                         {});

  std::array<unsigned, 4> order{};

  unsigned count{};
  event drain{0, order, &count}, large{1, order, &count},
      small{2, order, &count}, unrelated{3, order, &count};
  auto consume = drain.work(normal);

  consume.plan.charge[0] = 2;

  check(fabric.publish(consume) == workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);

  auto hungry = large.work(normal, workers::placement::vector);

  hungry.plan.charge[0] = 2;

  check(fabric.publish(hungry) == workers::publication::accepted);

  auto competing = small.work(normal);

  competing.plan.charge[0] = 1;

  check(fabric.publish(competing) == workers::publication::accepted);
  check(fabric.publish(unrelated.work(interactive)) ==
        workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);
  auto wait = fabric.drive(0, admission::tick{100ms});

  check(!wait.progressed && wait.wake == admission::tick{200ms});

  check(fabric.drive(0, admission::tick{200ms}).progressed);
  check(fabric.drive(0, admission::tick{300ms}).progressed);

  check((order == std::array<unsigned, 4>{0, 3, 1, 2}));
}

void local_selection_and_steal() {
  using enum admission::service_class;

  std::array<admission::core_state, 2> cores{admission::core_state{1},
                                             admission::core_state{1}};

  std::array<workers::slot, 2> queue{};

  std::array lanes{workers::lane{0, false}, workers::lane{1, true}};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {});

  std::array<unsigned, 3> order{};

  unsigned count{};
  event remote{0, order, &count}, local{1, order, &count},
      vector{2, order, &count};
  check(fabric.publish(remote.work(normal)) == workers::publication::accepted);
  check(fabric.publish(local.work(normal)) == workers::publication::accepted);
  check(fabric.drive(1, {}).progressed);
  check(fabric.drive(1, {}).progressed);
  check(fabric.publish(vector.work(normal, workers::placement::vector)) ==
        workers::publication::accepted);
  check(!fabric.drive(0, {}).progressed);
  check(fabric.drive(1, {}).progressed);

  check((order == std::array<unsigned, 3>{1, 0, 2}));
}

void partitioned_queue_reuse() {
  using enum admission::service_class;

  using enum workers::placement;

  using enum workers::publication;

  std::array cores{admission::core_state{1}, admission::core_state{0}};

  const std::array lanes{workers::lane{0, false}, workers::lane{0, true},
                         workers::lane{1, false}};

  std::array<workers::slot, 5> slots{};
  workers::fabric fabric(slots, cores, lanes, {}, {}, 1, {}, {}, {}, 2);

  std::array<unsigned, 6> order{};

  unsigned count{};
  std::array jobs{event{0, order, &count}, event{1, order, &count},
                  event{2, order, &count}, event{3, order, &count},
                  event{4, order, &count}, event{5, order, &count}};
  auto first = jobs[0].work(normal, vector);

  first.reserved = true;

  auto second = jobs[1].work(normal, vector);

  second.reserved = true;

  auto blocked = jobs[2].work(normal, vector);

  blocked.ready = false;

  check(fabric.publish(first) == accepted &&
        fabric.publish(second) == accepted);

  check(slots[1].occupied().item.context == &jobs[0] &&
        slots[0].occupied().item.context == &jobs[1]);

  check(fabric.publish(blocked) == accepted);
  check(fabric.publish(blocked) == invalid);
  check(fabric.publish(jobs[3].work(normal)) == accepted);
  check(fabric.publish(jobs[4].work(normal, vector)) == accepted);
  check(slots[4].occupied().item.context == &jobs[2] &&
        slots[3].occupied().item.context == &jobs[3] &&
        slots[2].occupied().item.context == &jobs[4]);

  check(fabric.drive(0, 0ns).progressed);
  check(fabric.publish(first) == invalid);

  auto reserved = jobs[5].work(normal);

  reserved.reserved = true;

  check(fabric.publish(reserved) == full); // The only free slot is ordinary.
  check(fabric.publish(jobs[5].work(normal)) == accepted);
  check(fabric.drive(1, 0ns).progressed);
  check(fabric.drive(1, 0ns).progressed);
  check(fabric.drive(1, 0ns).progressed);
  check(fabric.drive(1, 0ns).progressed);
  check(!fabric.drive(1, 0ns).progressed);
  check(fabric.ready(&jobs[2]));
  check(fabric.drive(1, 0ns).progressed);

  check((order == std::array<unsigned, 6>{3, 0, 4, 5, 1, 2}));
}

void sparse_membership_wraparound() {
  using enum admission::service_class;

  std::array cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 130> slots{};
  workers::fabric fabric(slots, cores, lanes, {}, {}, 1, {}, {});

  std::array<unsigned, 131> order{};

  unsigned count{};

  std::array<event, 130> jobs{};
  for (std::size_t i = 0; i != jobs.size(); ++i) {
    jobs[i] = {static_cast<unsigned>(i), order, &count};
    auto work = jobs[i].work(normal, i % 2 == 0 ? workers::placement::task
                                                : workers::placement::vector);

    work.ready = false;

    check(fabric.publish(work) == workers::publication::accepted);
  }

  check(fabric.ready(&jobs[129]));
  check(fabric.drive(0, 0ns).progressed);

  auto reused = jobs[129].work(normal);
  check(fabric.publish(reused) == workers::publication::accepted);
  check(fabric.ready(&jobs[63]) && fabric.stop(&jobs[64]));
  check(fabric.drive(0, 0ns).progressed);
  check(fabric.drive(0, 0ns).progressed);
  check(fabric.drive(0, 0ns).progressed);

  check(count == 4 && order[0] == 129 && order[1] == 64 && order[2] == 129 &&
        order[3] == 63);

  fabric.cancel_application();

  fabric.finish();
  while (count != order.size())
    check(fabric.drive(0, 0ns).progressed);

  check(fabric.drive(0, 0ns).retired);
}

void refreshed_control_and_claim() {
  using enum admission::service_class;

  std::array cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 3> slots{};

  admission::configuration_policy policy{};

  policy.root = {{1, 0, 0, 0}, {1, 0, 0, 0}};
  policy.classes[static_cast<std::size_t>(normal)] = policy.root;

  workers::fabric fabric(slots, cores, lanes, policy, {2, 0, 0, 0}, 1, {}, {});

  std::array<unsigned, 3> order{};

  unsigned count{};
  event old{0, order, &count};
  auto expired = old.work(normal);

  expired.plan.deadline = 0ns;

  unsigned executions{};
  struct request {
    unsigned &executions;
    event done;
  } changed{executions, {1, order, &count}};
  workers::work work{
      {normal, {2, 0, 0, 0}, {}},
      workers::placement::vector,
      &changed,
      +[](void *data) noexcept { ++static_cast<request *>(data)->executions; },
      +[](void *data, workers::outcome result) noexcept {
        auto &done = static_cast<request *>(data)->done;

        done.work(normal).complete(&done, result);
      }};

  check(fabric.publish(expired) == workers::publication::accepted);
  check(fabric.publish(work) == workers::publication::accepted);
  check(fabric.drive(0, 0ns).progressed &&
        old.result == workers::outcome::expired);

  policy.root.burst[0] = 2;
  policy.classes[static_cast<std::size_t>(normal)] = policy.root;

  check(fabric.reconfigure(policy, 0ns).has_value());
  check(!fabric.drive(0, 0ns).progressed);
  check(fabric.drive(0, 1s).progressed);

  check(executions == 1 && changed.done.result == workers::outcome::rejected);

  event revalidated{2, order, &count};
  auto claim = revalidated.work(normal);

  claim.plan.charge[0] = 1;

  struct change_on_check {
    workers::fabric &fabric;
    workers::work &work;
  } state{fabric, claim};
  claim.stop = {&state, +[](void const *data) noexcept {
                  const auto &state =
                      *static_cast<change_on_check const *>(data);

                  check(state.fabric.publish(state.work) ==
                        workers::publication::invalid);
                  check(!state.fabric.ready(state.work.context));
                  check(state.fabric.reconfigure({}, 2s).has_value());

                  return false;
                }};

  check(fabric.publish(claim) == workers::publication::accepted);
  check(!fabric.drive(0, 2s).progressed);
  check(fabric.stop(&revalidated));
  check(fabric.drive(0, 2s).progressed);

  check(revalidated.result == workers::outcome::stopped);

  check(count == 3 && !fabric.drive(0, 2s).progressed);
}

void retirement_queue_handshake(bool early) {
  using enum admission::service_class;

  using sched_flow::control::operation_control;

  std::array cores{admission::core_state{1}};

  std::array lanes{workers::lane{0, false}, workers::lane{0, true},
                   workers::lane{0, true}};

  std::array<workers::slot, 2> slots{};

  workers::fabric fabric(slots, cores, lanes, {}, {}, 1, {}, {});
  struct operation {
    workers::fabric &fabric;
    bool early;
    unsigned completed{};
    std::optional<operation_control::drain_ref> delayed;
    auto work() noexcept -> workers::work {
      return {{normal, {}, {}},
              workers::placement::vector,
              this,
              nullptr,
              +[](void *data, workers::outcome result) noexcept {
                auto &self = *static_cast<operation *>(data);

                check(result == workers::outcome::value);

                if (++self.completed == 1) {
                  auto reuse = self.work();

                  reuse.view = workers::placement::task;
                  reuse.retire = nullptr;

                  check(self.fabric.publish(reuse) ==
                        workers::publication::accepted);
                }
              },
              {},
              0,
              true,
              +[](void *data, operation_control::drain_ref &&ack) noexcept {
                auto &self = *static_cast<operation *>(data);

                if (self.early)
                  std::move(ack).complete();
                else
                  self.delayed.emplace(std::move(ack));

                check(!self.fabric.drive(2, 0ns).progressed);
                check(self.fabric.publish(self.work()) ==
                      workers::publication::invalid);
              }};
    }
  } job{fabric, early, 0, {}};
  check(fabric.publish(job.work()) == workers::publication::accepted);

  check(fabric.drive(1, 0ns).progressed && job.completed == 0);
  if (!early) {
    check(!fabric.drive(1, 0ns).progressed);
    check(fabric.publish(job.work()) == workers::publication::invalid);
    std::move(*job.delayed).complete();
  }

  check(!fabric.drive(0, 0ns).progressed);
  check(fabric.drive(1, 0ns).progressed && job.completed == 1);
  check(fabric.drive(0, 0ns).progressed && job.completed == 2);
  fabric.finish();
  check(fabric.drive(2, 0ns).retired);
}

void placement_skips_disabled_core() {
  using enum admission::service_class;

  std::array cores{admission::core_state{0}, admission::core_state{1}};

  std::array lanes{workers::lane{0, true}, workers::lane{1, false},
                   workers::lane{1, true}};

  std::array<workers::slot, 2> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {});

  std::array<unsigned, 1> order{};

  unsigned count{};
  event vector{9, order, &count};
  auto job = vector.work(normal, workers::placement::vector);

  job.core = 0;

  check(fabric.publish(job) == workers::publication::invalid);

  job.core.reset();

  check(fabric.publish(job) == workers::publication::accepted);
  check(!fabric.drive(0, {}).progressed);
  check(!fabric.drive(1, {}).progressed);
  check(fabric.drive(2, {}).progressed);

  check(count == 1 && vector.result == workers::outcome::value);
}

void permit_turn_preserves_surplus() {
  using enum admission::service_class;

  std::array cores{admission::core_state{2}, admission::core_state{2}};

  std::array lanes{workers::lane{0, true}, workers::lane{1, false}};

  std::array<workers::slot, 3> queue{};

  workers::service_policy service;

  service.age = 10ns;

  workers::fabric fabric(queue, cores, lanes, {}, {}, 3, service, {});

  struct active_entry {
    std::binary_semaphore entered{0};
    std::binary_semaphore release{0};
  } active;
  workers::work blocking{{normal, {}, {}},
                         workers::placement::task,
                         &active,
                         +[](void *context) noexcept {
                           auto &entry = *static_cast<active_entry *>(context);

                           entry.entered.release();
                           entry.release.acquire();
                         },
                         +[](void *, workers::outcome result) noexcept {
                           check(result == workers::outcome::value);
                         },
                         0};
  check(fabric.publish(blocking) == workers::publication::accepted);
  std::thread driver([&] { check(fabric.drive(0, {}).progressed); });

  check(active.entered.try_acquire_for(3s));

  std::array<unsigned, 2> order{};

  unsigned count{};
  event vector{1, order, &count}, task{2, order, &count};
  check(fabric.publish(vector.work(normal, workers::placement::vector)) ==
        workers::publication::accepted);
  check(!fabric.drive(1, 10ns).progressed);
  check(fabric.publish(task.work(critical)) == workers::publication::accepted);
  check(fabric.drive(1, 10ns).progressed);

  check(task.result == workers::outcome::value);

  active.release.release();

  driver.join();

  check(fabric.drive(0, 10ns).progressed);

  check(vector.result == workers::outcome::value);

  check((order == std::array<unsigned, 2>{2, 1}));
}

void mutable_core_permits(bool adjacent) {
  std::array cores{admission::core_state{1}, admission::core_state{1},
                   admission::core_state{0}};

  std::array lanes{workers::lane{0, true}, workers::lane{0, true},
                   workers::lane{1, false}};
  if (!adjacent)
    std::swap(lanes[1], lanes[2]);

  std::array<workers::slot, 5> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 2, {}, {});
  check(!fabric.set_core_limit(2, 1));
  std::array drivers{std::thread([&] { fabric.run(0); }),
                     std::thread([&] { fabric.run(1); }),
                     std::thread([&] { fabric.run(2); })};

  struct task {
    std::binary_semaphore entered{0}, release{0}, completed{0};
    unsigned deliveries{};
    workers::outcome result{workers::outcome::rejected};
  } first, second, third, unrelated, cancelled;

  auto publish = [&](task &target, std::size_t core = 0) {
    workers::work job{{admission::service_class::normal, {}, {}},
                      workers::placement::task,
                      &target,
                      +[](void *context) noexcept {
                        auto &item = *static_cast<task *>(context);

                        item.entered.release();

                        if (!item.release.try_acquire_for(3s))
                          std::abort();
                      },
                      +[](void *context, workers::outcome result) noexcept {
                        auto &item = *static_cast<task *>(context);

                        check(++item.deliveries == 1);
                        item.result = result;
                        item.completed.release();
                      },
                      core};

    const auto deadline = workers::fabric::clock::now() + 3s;

    for (;;) {
      const auto status = fabric.publish(job, true);
      if (status == workers::publication::accepted)
        return;

      check(status == workers::publication::busy &&
            workers::fabric::clock::now() < deadline);

      std::this_thread::yield();
    }
  };
  publish(first);

  check(first.entered.try_acquire_for(3s));

  publish(second);

  check(fabric.set_core_limit(0, 2).has_value());

  check(second.entered.try_acquire_for(3s));

  check(fabric.set_core_limit(0, 1).has_value());

  publish(third);
  publish(unrelated, 1);
  publish(cancelled);
  check(fabric.stop(&cancelled));

  // Both global permits are still held and core 0 is saturated. The parked
  // lane on core 1 must handle control work before it can dispatch its task.
  check(cancelled.completed.try_acquire_for(3s));
  check(cancelled.result == workers::outcome::stopped);

  check(!unrelated.entered.try_acquire());

  check(!third.entered.try_acquire());

  first.release.release();
  check(first.completed.try_acquire_for(3s));

  check(unrelated.entered.try_acquire_for(3s));

  check(!third.entered.try_acquire());

  second.release.release();
  check(second.completed.try_acquire_for(3s));

  check(third.entered.try_acquire_for(3s));

  fabric.finish();
  check(!fabric.set_core_limit(0, 2));

  third.release.release();
  check(third.completed.try_acquire_for(3s));

  unrelated.release.release();
  check(unrelated.completed.try_acquire_for(3s));

  for (auto &driver : drivers)
    driver.join();

  for (auto const *item : {&first, &second, &third, &unrelated})
    check(item->deliveries == 1 && item->result == workers::outcome::value);
}

void targeted_parking() {
  using enum admission::service_class;

  std::array cores{admission::core_state{0}, admission::core_state{1},
                   admission::core_state{1}};

  std::array lanes{workers::lane{0, false}, workers::lane{1, true},
                   workers::lane{2, false}};

  std::array<workers::slot, 3> queue{};

  auto const before_start = workers::fabric::clock::now();

  workers::fabric fabric(queue, cores, lanes, {}, {}, 2, {}, {});
  std::thread control_agent([&] { fabric.run(0); });
  std::thread vector_agent([&] { fabric.run(1); });
  std::thread task_agent([&] { fabric.run(2); });

  auto until = [](auto predicate) {
    auto const limit = workers::fabric::clock::now() + 3s;
    while (!predicate()) {
      check(workers::fabric::clock::now() < limit);

      std::this_thread::yield();
    }
  };
  until([&] {
    return fabric.inspect_parking(0).parked &&
           fabric.inspect_parking(1).parked && fabric.inspect_parking(2).parked;
  });
  check(fabric.reconfigure({}, admission::tick{}) ==
        std::unexpected(admission::error::stale_time));

  struct signal {
    std::binary_semaphore delivered{0};
    unsigned deliveries{};
    workers::outcome result{workers::outcome::rejected};
  } first, second, published, became_ready, expired;
  workers::work job{{normal, {}, 1h},
                    workers::placement::vector,
                    &first,
                    nullptr,
                    +[](void *context, workers::outcome result) noexcept {
                      auto &target = *static_cast<signal *>(context);

                      check(++target.deliveries == 1);
                      target.result = result;
                      target.delivered.release();
                    }};

  job.ready = false;

  until([&] {
    return fabric.publish(job, true) == workers::publication::accepted;
  });
  check(fabric.inspect_parking(0).timer == admission::tick{1h});

  check(!fabric.inspect_parking(1).timer && !fabric.inspect_parking(2).timer);
  for (std::size_t worker = 0; worker != lanes.size(); ++worker)
    check(fabric.inspect_parking(worker).work_wakes == 0);

  check(fabric.ready(&first));

  check(first.delivered.try_acquire_for(3s));
  check(first.result == workers::outcome::value);

  until([&] { return fabric.inspect_parking(1).parked; });
  check(fabric.inspect_parking(0).work_wakes == 0);
  check(fabric.inspect_parking(1).work_wakes == 1);
  check(fabric.inspect_parking(2).work_wakes == 0);
  check(!fabric.inspect_parking(0).timer);

  job.context = &second;

  until([&] {
    return fabric.publish(job, true) == workers::publication::accepted;
  });
  check(fabric.stop(&second));

  check(second.delivered.try_acquire_for(3s));
  check(second.result == workers::outcome::stopped);

  std::uint64_t total{};
  for (std::size_t worker = 0; worker != lanes.size(); ++worker)
    total += fabric.inspect_parking(worker).work_wakes;

  check(total == 2);

  until([&] { return fabric.inspect_parking(1).parked; });
  auto vector_wakes = fabric.inspect_parking(1).work_wakes;
  auto const task_wakes = fabric.inspect_parking(2).work_wakes;

  job.plan.deadline.reset();

  for (auto *target : {&published, &became_ready}) {
    job.context = target;
    job.ready = target == &published;

    until([&] {
      return fabric.publish(job, true) == workers::publication::accepted;
    });
    if (!job.ready) {
      check(fabric.inspect_parking(1).work_wakes == vector_wakes);
      check(fabric.ready(target));
    }

    check(target->delivered.try_acquire_for(3s));
    check(target->result == workers::outcome::value);

    until([&] { return fabric.inspect_parking(1).parked; });
    check(fabric.inspect_parking(1).work_wakes == ++vector_wakes);
  }

  check(fabric.inspect_parking(2).work_wakes == task_wakes);

  job.context = &expired;
  job.ready = false;
  job.plan.deadline =
      *admission::to_tick(std::chrono::ceil<std::chrono::nanoseconds>(
          workers::fabric::clock::now() - before_start + 50ms));

  until([&] {
    return fabric.publish(job, true) == workers::publication::accepted;
  });

  check(expired.delivered.try_acquire_for(3s));
  check(expired.result == workers::outcome::expired);

  fabric.finish();

  control_agent.join();

  vector_agent.join();

  task_agent.join();
}

void indexed_wakes_across_bitmap_words(bool shared_core) {
  constexpr auto service = admission::service_class::normal;

  constexpr std::size_t primary = 65;

  constexpr std::size_t peer = 129;

  const std::size_t peer_core = shared_core ? 1 : 2;

  std::array cores{admission::core_state{0}, admission::core_state{1},
                   admission::core_state{1}};

  std::array<workers::lane, peer + 1> lanes{};
  lanes[primary] = {1, true};
  lanes[peer] = {peer_core, true};

  std::array<workers::slot, 2> queue{};
  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, {}, {});
  std::thread first_worker([&] { fabric.run(primary); });
  std::thread second_worker([&] { fabric.run(peer); });

  const auto timeout = workers::fabric::clock::now() + 3s;
  while (!fabric.inspect_parking(primary).parked ||
         !fabric.inspect_parking(peer).parked) {
    check(workers::fabric::clock::now() < timeout);

    std::this_thread::yield();
  }

  struct observation {
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
    std::binary_semaphore complete{0};
    workers::outcome result{workers::outcome::rejected};
  } first, second;
  workers::work admitted{
      .plan = {service, {}, {}},
      .view = workers::placement::vector,
      .context = &first,
      .execute =
          +[](void *context) noexcept {
            auto &state = *static_cast<observation *>(context);

            state.entered.release();
            check(state.resume.try_acquire_for(3s));
          },
      .complete =
          +[](void *context, workers::outcome result) noexcept {
            auto &state = *static_cast<observation *>(context);

            state.result = result;
            state.complete.release();
          },
      .core = 1,
      .ready = false};
  check(fabric.publish(admitted, true) == workers::publication::accepted);
  check(fabric.publish(admitted, true) == workers::publication::invalid);
  check(fabric.inspect_parking(primary).work_wakes == 0);
  check(fabric.ready(&first));

  check(first.entered.try_acquire_for(3s));

  auto deferred = admitted;

  deferred.ready = true;
  deferred.context = &second;
  deferred.execute = nullptr;
  deferred.core = peer_core;

  check(fabric.publish(deferred, true) == workers::publication::accepted);
  check(fabric.inspect_parking(primary).work_wakes == 1);
  check(fabric.inspect_parking(peer).work_wakes == 0);

  // The peer services control while the primary owns the only global
  // permit. It must reconsider useful work on release even on another core.
  check(fabric.stop(&second));

  check(second.complete.try_acquire_for(3s));
  check(second.result == workers::outcome::stopped);

  auto reused = fabric.publish(deferred, true);
  while (reused == workers::publication::busy) {
    check(workers::fabric::clock::now() < timeout);

    std::this_thread::yield();

    reused = fabric.publish(deferred, true);
  }

  check(reused == workers::publication::accepted);

  fabric.finish();

  first.resume.release();
  check(first.complete.try_acquire_for(3s));

  check(second.complete.try_acquire_for(3s));

  first_worker.join();

  second_worker.join();

  check(first.result == workers::outcome::value);

  check(second.result == workers::outcome::value);
}

void shared_wake_traffic_and_cancellation() {
  using enum admission::service_class;

  constexpr auto charge = 100U;
  constexpr auto budget = 2 * charge;

  admission::configuration_policy policy{};

  policy.root = {{1, 0, 0, 0}, {budget, 0, 0, 0}};
  policy.classes[static_cast<std::size_t>(normal)] = policy.root;

  std::array cores{admission::core_state{1}};

  const std::array lanes{workers::lane{0, false}, workers::lane{0, true},
                         workers::lane{0, true}, workers::lane{0, true}};

  std::array<workers::slot, 4> queue{};

  workers::service_policy service;

  service.age = 1h;

  workers::fabric fabric(workers::fabric::checked{}, queue, cores, lanes,
                         policy, {budget, 0, 0, 0}, 4, service, {}, {}, 0,
                         true);
  check(fabric.valid());

  struct observation {
    std::span<workers::slot> queue;
    std::counting_semaphore<3> entered{0}, release{0}, delivered{0};
    void const *first{};
    std::optional<std::size_t> reused_worker{};
  } observed{queue};

  struct task {
    observation &observed;
    std::atomic<bool> stop{};
    workers::outcome result{workers::outcome::rejected};
    unsigned deliveries{};
  };

  std::array jobs{task{observed}, task{observed}, task{observed}};

  struct blocker {
    std::binary_semaphore entered{0}, release{0};
    unsigned deliveries{};
  } active;
  const workers::work hold{
      {normal, {}, {}},
      workers::placement::task,
      &active,
      +[](void *context) noexcept {
        auto &item = *static_cast<blocker *>(context);

        item.entered.release();
        check(item.release.try_acquire_for(3s));
      },
      +[](void *context, workers::outcome result) noexcept {
        check(result == workers::outcome::value);

        check(++static_cast<blocker *>(context)->deliveries == 1);
      }};
  check(fabric.publish(hold, true) == workers::publication::accepted);
  std::thread driver([&] { check(fabric.drive_steady(0).progressed); });

  check(active.entered.try_acquire_for(3s));

  std::array parked{std::thread([&] { fabric.run(1); }),
                    std::thread([&] { fabric.run(2); }),
                    std::thread([&] { fabric.run(3); })};

  auto const park_deadline = workers::fabric::clock::now() + 3s;

  for (std::size_t worker = 1; worker != lanes.size(); ++worker) {
    while (!fabric.inspect_parking(worker).parked) {
      check(workers::fabric::clock::now() < park_deadline);

      std::this_thread::yield();
    }
  }

  auto const observe =
      +[](void *context, workers::work_transition phase,
          admission::traffic const &, std::size_t, admission::tick) noexcept {
        if (phase != workers::work_transition::eligible &&
            phase != workers::work_transition::dispatched)
          return;
        // Both transitions run under the fabric mutex.
        auto &seen = static_cast<task *>(context)->observed;
        if (phase == workers::work_transition::eligible && !seen.first) {
          seen.first = context;

          for (auto &slot : seen.queue) {
            if (!slot.entry || !slot.entry->wake_worker)
              continue;

            check(!seen.reused_worker);
            seen.reused_worker = slot.entry->wake_worker;
            static_cast<task *>(slot.entry->item.context)
                ->stop.store(true, std::memory_order_release);
          }

          check(seen.reused_worker.has_value());
        }
        if (phase == workers::work_transition::dispatched &&
            seen.first == context) {
          // The cancelled route's lane handles control using its existing wake.
          // The remaining useful task gets a different lane and the spare
          // credit.
          unsigned reservations{};

          for (auto &slot : seen.queue) {
            if (slot.entry && slot.entry->wake_worker) {
              check(slot.entry->wake_worker != seen.reused_worker);

              ++reservations;
            }
          }

          check(reservations == 1);
        }
      };
  for (auto &job : jobs) {
    const workers::work item{
        .plan = {normal, {charge, 0, 0, 0}, {}},
        .view = workers::placement::vector,
        .context = &job,
        .execute =
            +[](void *context) noexcept {
              auto &seen = static_cast<task *>(context)->observed;

              seen.entered.release();
              check(seen.release.try_acquire_for(3s));
            },
        .complete =
            +[](void *context, workers::outcome result) noexcept {
              auto &done = *static_cast<task *>(context);

              check(++done.deliveries == 1);
              done.result = result;
              done.observed.delivered.release();
            },
        .core = 0,
        .observer = {&job, observe},
        .stop = {&job,
                 +[](void const *context) noexcept {
                   return static_cast<task const *>(context)->stop.load(
                       std::memory_order_acquire);
                 }},
        .bounded_stop = true};

    auto const deadline = workers::fabric::clock::now() + 3s;
    for (auto status = fabric.publish(item, true);
         status != workers::publication::accepted;
         status = fabric.publish(item, true)) {
      check(status == workers::publication::busy &&
            workers::fabric::clock::now() < deadline);

      std::this_thread::yield();
    }
  }

  const auto pending = fabric.try_usage();
  check(pending && pending->permits_and_tokens.active == 1 &&
        pending->permits_and_tokens.root_balance[0] ==
            budget * admission::credit_per_unit);

  check(fabric.set_core_limit(0, 4).has_value());

  check(observed.entered.try_acquire_for(3s));
  check(observed.entered.try_acquire_for(3s));
  check(observed.delivered.try_acquire_for(3s));

  auto running = fabric.try_usage();

  auto const snapshot_deadline = workers::fabric::clock::now() + 3s;
  while (!running) {
    check(workers::fabric::clock::now() < snapshot_deadline);

    std::this_thread::yield();

    running = fabric.try_usage();
  }
  // Enforced traffic is debited from the balance. A little accrual between
  // commits is possible, but a missed or duplicate charge costs 100 units.
  check(running->permits_and_tokens.active == 3 &&
        running->permits_and_tokens.root_balance[0] <
            (charge / 2) * admission::credit_per_unit);

  fabric.finish();

  observed.release.release(2);

  active.release.release();

  check(observed.delivered.try_acquire_for(3s));
  check(observed.delivered.try_acquire_for(3s));

  driver.join();

  for (auto &worker : parked)
    worker.join();

  unsigned stopped{};

  for (auto const &job : jobs) {
    check(job.deliveries == 1);
    check(job.result ==
          (job.stop ? workers::outcome::stopped : workers::outcome::value));
    stopped += job.stop;
  }

  const auto drained = fabric.try_usage();
  check(stopped == 1 && active.deliveries == 1 && drained &&
        drained->occupied == 0 && drained->delivering == 0 &&
        drained->permits_and_tokens.active == 0 &&
        drained->permits_and_tokens.root_balance[0] <
            (charge / 2) * admission::credit_per_unit);
}

void shared_refill_wakes(bool owner_can_dispatch) {
  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root = {{2, 0, 0, 2}, {1, 0, 0, 1}};
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{owner_can_dispatch ? 1U : 0U},
                   admission::core_state{1}, admission::core_state{1}};
  std::array lanes{workers::lane{0, owner_can_dispatch}, workers::lane{1, true},
                   workers::lane{2, true}};

  std::array<workers::slot, 3> queue{};
  workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 1}, 2, {}, {});
  std::array drivers{std::thread([&] { fabric.run(0); }),
                     std::thread([&] { fabric.run(1); }),
                     std::thread([&] { fabric.run(2); })};

  auto until = [](auto predicate) {
    auto const limit = workers::fabric::clock::now() + 4s;
    while (!predicate()) {
      check(workers::fabric::clock::now() < limit);

      std::this_thread::yield();
    }
  };

  auto all_parked = [&] {
    return fabric.inspect_parking(0).parked &&
           fabric.inspect_parking(1).parked && fabric.inspect_parking(2).parked;
  };
  auto wakes = [&] {
    return fabric.inspect_parking(0).work_wakes +
           fabric.inspect_parking(1).work_wakes +
           fabric.inspect_parking(2).work_wakes;
  };

  struct event {
    std::binary_semaphore entered{0};
    std::binary_semaphore release{0};
    bool hold{};
  } drain, first, second;

  first.hold = true;
  second.hold = true;

  auto publish = [&](event &entry) {
    workers::work job{{normal, {1, 0, 0, 1}, {}},
                      workers::placement::vector,
                      &entry,
                      +[](void *context) noexcept {
                        auto &running = *static_cast<event *>(context);

                        running.entered.release();

                        if (running.hold)
                          running.release.acquire();
                      },
                      +[](void *, workers::outcome result) noexcept {
                        check(result == workers::outcome::value);
                      }};
    until([&] {
      return fabric.publish(job, true) == workers::publication::accepted;
    });
  };
  until(all_parked);

  publish(drain);

  check(drain.entered.try_acquire_for(4s));

  until(all_parked);

  auto const before_refill = wakes();

  publish(first);
  publish(second);

  check(fabric.inspect_parking(0).timer.has_value());
  check(!fabric.inspect_parking(1).timer && !fabric.inspect_parking(2).timer);

  check(wakes() == before_refill);

  event *running{};
  until([&] {
    if (first.entered.try_acquire())
      running = &first;
    else if (second.entered.try_acquire())
      running = &second;

    return running != nullptr;
  });

  check(wakes() - before_refill == (owner_can_dispatch ? 0U : 1U));

  auto &waiting = running == &first ? second : first;

  check(!waiting.entered.try_acquire());
  // The next refill must arm even if the first segment hasn't settled.
  check(waiting.entered.try_acquire_for(4s));

  running->release.release();

  waiting.release.release();

  fabric.finish();

  for (auto &driver : drivers)
    driver.join();
}

void permit_turn_and_retirement() {
  using enum admission::service_class;

  std::array<admission::core_state, 2> cores{admission::core_state{1},
                                             admission::core_state{1}};

  std::array<workers::slot, 3> queue{};

  std::array lanes{workers::lane{0, false}, workers::lane{1, true},
                   workers::lane{0, false}};

  workers::service_policy service;

  service.age = 1ns;

  workers::fabric fabric(queue, cores, lanes, {}, {}, 1, service, {});

  std::array<unsigned, 2> order{};

  unsigned count{};

  std::binary_semaphore running(0), proceed(0);
  struct active_entry {
    std::binary_semaphore &running;
    std::binary_semaphore &proceed;
  } active{running, proceed};
  workers::work blocking{{normal, {}, {}},
                         workers::placement::task,
                         &active,
                         +[](void *context) noexcept {
                           auto &entry = *static_cast<active_entry *>(context);

                           entry.running.release();
                           entry.proceed.acquire();
                         },
                         +[](void *, workers::outcome result) noexcept {
                           check(result == workers::outcome::value);
                         }};
  check(fabric.publish(blocking) == workers::publication::accepted);
  std::thread driver([&] { check(fabric.drive(0, {}).progressed); });

  running.acquire();

  event older{1, order, &count}, younger{2, order, &count};
  auto vector = older.work(normal, workers::placement::vector);
  check(fabric.publish(vector) == workers::publication::accepted);
  check(!fabric.drive(1, admission::tick{1ns}).progressed);

  using sched_flow::control::callback_retirement_service;

  using sched_flow::control::operation_control;

  callback_retirement_service<128, alignof(std::max_align_t)> retirement(1);

  using reservation_type = decltype(retirement)::reservation;

  auto reservation = retirement.try_reserve();
  check(reservation.has_value());

  sched_flow::inplace_stop_source source;
  reservation->register_callback(source.get_token(),
                                 {nullptr, +[](void *) noexcept {}});
  struct cancelled_entry {
    reservation_type &reservation;
    bool completed{};
  } cancelled{*reservation};
  workers::work cancelled_work{
      {normal, {}, {}},
      workers::placement::task,
      &cancelled,
      nullptr,
      +[](void *context, workers::outcome result) noexcept {
        check(result == workers::outcome::stopped);

        static_cast<cancelled_entry *>(context)->completed = true;
      }};

  cancelled_work.retire =
      +[](void *context, operation_control::drain_ref &&ack) noexcept {
        std::move(static_cast<cancelled_entry *>(context)->reservation)
            .retire(std::move(ack));
      };

  check(fabric.publish(cancelled_work) == workers::publication::accepted);
  check(fabric.stop(&cancelled));

  check(fabric.drive(1, admission::tick{1ns}).progressed);
  while (!cancelled.completed) {
    static_cast<void>(fabric.drive(1, admission::tick{1ns}));

    std::this_thread::yield();
  }

  check(fabric.publish(younger.work(critical)) ==
        workers::publication::accepted);

  proceed.release();

  driver.join();

  check(!fabric.drive(2, admission::tick{1ns}).progressed);
  check(fabric.drive(1, admission::tick{1ns}).progressed);
  check(fabric.drive(2, admission::tick{1ns}).progressed);

  check((order == std::array<unsigned, 2>{1, 2}));
}
void grant_dispatch_and_age_recall() {
  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root.burst[0] = 4;
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{1}, admission::core_state{1}};

  std::array<workers::slot, 3> queue{};

  std::array lanes{workers::lane{0, false}, workers::lane{1, true}};

  std::array<grants::slot, 2> backing{};

  workers::service_policy service;

  service.age = 10ns;

  workers::fabric fabric(queue, cores, lanes, policy, {4, 0, 0, 0}, 1, service,
                         {}, {backing, {1, 0, 0, 0}, {3, 0, 0, 0}});
  auto const issued = fabric.issue_grant(1, normal, {3, 0, 0, 0}, 0ns);
  check(issued.has_value());
  auto const grant = *issued;

  std::array<unsigned, 3> order{};

  unsigned count{};
  event spent{1, order, &count}, stopped{2, order, &count},
      waiting{3, order, &count};
  auto vector = spent.work(normal, workers::placement::vector);

  vector.grant = grant;
  vector.plan.charge[0] = 2;

  check(fabric.publish(vector) == workers::publication::invalid);

  vector.core = 1;

  check(fabric.publish(vector) == workers::publication::accepted);
  auto cancelled = vector;

  cancelled.context = &stopped;

  check(fabric.publish(cancelled) == workers::publication::accepted);
  check(fabric.stop(&stopped));
  check(fabric.drive(0, admission::tick{}).progressed);
  check(!fabric.drive(0, admission::tick{}).progressed);
  check(fabric.drive(1, admission::tick{}).progressed);

  auto charged = waiting.work(normal);

  charged.plan.charge[0] = 2;

  check(fabric.publish(charged) == workers::publication::accepted);
  auto const wait = fabric.drive(0, admission::tick{9ns});

  check(!wait.progressed && wait.wake == admission::tick{10ns});

  auto const before_age = fabric.recalled_grant(1);
  check(before_age && !*before_age);

  auto const aged = fabric.drive(0, admission::tick{10ns});

  check(!aged.progressed && !aged.wake);

  auto const after_age = fabric.recalled_grant(1);
  check(after_age && *after_age == grant);

  check(fabric.issue_grant(0, normal, {1, 0, 0, 0}, 10ns) ==
        std::unexpected(admission::error::grant_blocked));
  auto const report = fabric.prepare_grant_report(grant, true);
  check(report && report->spent[0] == 2 * admission::credit_per_unit);
  check(report->unused[0] == admission::credit_per_unit);
  check(fabric.settle_grant(*report, 11ns) == grants::settlement::applied);
  check(fabric.settle_grant(*report, 10ns) == grants::settlement::duplicate);
  check(fabric.drive(0, admission::tick{11ns}).progressed);

  check((order == std::array<unsigned, 3>{2, 1, 3}));

  check(spent.result == workers::outcome::value);

  check(stopped.result == workers::outcome::stopped);

  check(waiting.result == workers::outcome::value);

  check(count == 3);

  fabric.finish();
  check(fabric.drive(0, admission::tick{11ns}).retired);
}

void grant_ack_wakes_closed_fabric() {
  using enum admission::service_class;

  admission::configuration_policy policy{};

  policy.root.burst[0] = 2;
  policy.classes[2] = policy.root;

  std::array cores{admission::core_state{1}};

  std::array<workers::slot, 1> queue{};

  std::array lanes{workers::lane{0, true}};

  std::array<grants::slot, 1> backing{};

  workers::service_policy service;

  service.age = 1h;

  workers::fabric fabric(queue, cores, lanes, policy, {2, 0, 0, 0}, 1, service,
                         {}, {backing, {1, 0, 0, 0}, {1, 0, 0, 0}});
  auto const issued = fabric.issue_grant(0, normal, {1, 0, 0, 0});
  check(issued.has_value());
  auto const grant = *issued;

  std::array<unsigned, 1> order{};

  unsigned count{};
  event waiting{1, order, &count};
  auto work = waiting.work(normal);

  work.plan.charge[0] = 2;

  check(fabric.publish(work, true) == workers::publication::accepted);
  std::thread driver([&] { fabric.run(0); });

  auto const limit = workers::fabric::clock::now() + 2s;
  while (!fabric.inspect_parking(0).parked) {
    check(workers::fabric::clock::now() < limit);

    std::this_thread::yield();
  }

  auto const before = fabric.inspect_parking(0).work_wakes;
  fabric.finish();
  check(fabric.publish(work, true) == workers::publication::closed);
  check(fabric.issue_grant(0, normal, {1, 0, 0, 0}) ==
        std::unexpected(admission::error::grant_blocked));
  auto const recalled = fabric.recalled_grant(0);
  check(recalled && *recalled == grant);
  auto const report = fabric.prepare_grant_report(grant, true);
  check(report.has_value());

  check(fabric.inspect_parking(0).work_wakes == before);
  check(fabric.settle_grant(*report) == grants::settlement::applied);

  driver.join();

  check(fabric.inspect_parking(0).work_wakes == before + 1);

  check(count == 1 && waiting.result == workers::outcome::value);
}

void pending_read_recall_preserves_write_wake() {
  using enum admission::service_class;

  constexpr auto cls = static_cast<std::size_t>(normal);

  admission::configuration_policy policy{};

  policy.root = {{1, 1, 0, 0}, {6, 2, 0, 0}};
  policy.classes[cls] = policy.root;

  auto target = policy;

  target.root.burst[0] = 2;
  target.classes[cls] = target.root;

  std::array cores{admission::core_state{1}};

  std::array<workers::slot, 1> queue{};

  std::array lanes{workers::lane{0, true}};

  std::array<grants::slot, 1> backing{};

  workers::service_policy service;

  service.age = 100ms;

  workers::fabric fabric(queue, cores, lanes, policy, {6, 2, 0, 0}, 1, service,
                         {}, {backing, {1, 0, 0, 0}, {4, 0, 0, 0}});
  auto const issued = fabric.issue_grant(0, normal, {4, 0, 0, 0}, 0ns);
  check(issued.has_value());

  std::array<unsigned, 3> order{};

  unsigned count{};
  event drain{1, order, &count}, write_only{2, order, &count},
      mixed{3, order, &count};
  auto work = drain.work(normal);

  work.plan.charge[1] = 2;

  check(fabric.publish(work) == workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);
  check(fabric.reconfigure(target, 0ns) ==
        std::unexpected(admission::error::drain_required));
  auto const recalled = fabric.recalled_grant(0);
  check(recalled && *recalled == *issued);

  work = write_only.work(normal);
  work.plan.charge[1] = 1;

  check(fabric.publish(work) == workers::publication::accepted);
  auto const before_age = fabric.drive(0, {});

  check(!before_age.progressed && before_age.wake == 100ms);

  auto const aged = fabric.drive(0, admission::tick{100ms});

  check(!aged.progressed && aged.wake == 1s);

  check(fabric.drive(0, admission::tick{1s}).progressed);

  check(write_only.result == workers::outcome::value);

  work = mixed.work(normal);
  work.plan.charge = {1, 1, 0, 0};

  check(fabric.publish(work) == workers::publication::accepted);
  auto const before_mixed_age = fabric.drive(0, admission::tick{1s});

  check(!before_mixed_age.progressed && before_mixed_age.wake == 1100ms);

  auto const mixed_aged = fabric.drive(0, admission::tick{1100ms});

  check(!mixed_aged.progressed && !mixed_aged.wake);

  auto const still_waiting = fabric.drive(0, admission::tick{2s});

  check(!still_waiting.progressed && !still_waiting.wake);

  auto const release = fabric.prepare_grant_report(*issued, true);
  check(release && release->spent == admission::traffic{});
  check(release->unused[0] == 4 * admission::credit_per_unit);
  check(fabric.settle_grant(*release, 2s) == grants::settlement::applied);
  check(fabric.settle_grant(*release, 2s) == grants::settlement::duplicate);
  check(fabric.drive(0, admission::tick{2s}).progressed);

  check(mixed.result == workers::outcome::value);

  check((order == std::array<unsigned, 3>{1, 2, 3}));
}

void grant_funded_vector_yield_reacquires_admission() {
  constexpr auto normal = admission::service_class::normal;

  constexpr auto scale = admission::credit_per_unit;

  admission::configuration_policy policy{};

  policy.root = {{1, 0, 0, 0}, {3, 0, 0, 0}};
  policy.classes[static_cast<std::size_t>(normal)] = policy.root;

  std::array cores{admission::core_state{1}};

  std::array<workers::slot, 1> queue{};

  std::array lanes{workers::lane{0, true}};

  std::array<grants::slot, 1> backing{};

  workers::service_policy service;

  service.age = 100ms;

  workers::fabric fabric(queue, cores, lanes, policy, {2, 0, 0, 0}, 1, service,
                         {}, {backing, {1, 0, 0, 0}, {2, 0, 0, 0}});
  auto const grant = fabric.issue_grant(0, normal, {2, 0, 0, 0}, 0ns);
  check(grant.has_value());
  check(workers::fabric_test_access::nested_grant_projections(
      fabric, {normal, {2, 0, 0, 0}, {}}, *grant));

  struct observation {
    unsigned steps{};
    unsigned completions{};
  } state;
  workers::work item{.plan = {normal, {2, 0, 0, 0}, {}},
                     .view = workers::placement::vector,
                     .context = &state,
                     .execute = nullptr,
                     .complete =
                         +[](void *context, workers::outcome result) noexcept {
                           check(result == workers::outcome::value);

                           ++static_cast<observation *>(context)->completions;
                         },
                     .core = 0,
                     .step =
                         +[](void *context) noexcept {
                           return ++static_cast<observation *>(context)->steps <
                                  2;
                         },
                     .grant = *grant};
  check(fabric.publish(item) == workers::publication::accepted);
  check(fabric.drive(0, {}).progressed);

  check(state.steps == 1 && state.completions == 0);

  check(fabric.publish(item) == workers::publication::full);
  auto const deferred = fabric.drive(0, {});

  check(!deferred.progressed && deferred.wake == 100ms);

  auto const aged = fabric.drive(0, admission::tick{100ms});

  check(!aged.progressed && !aged.wake);

  auto const recalled = fabric.recalled_grant(0);
  check(recalled && *recalled == *grant);
  auto const spent = fabric.prepare_grant_report(*grant, false);
  check(spent && spent->spent == admission::traffic{2 * scale, 0, 0, 0});
  check(spent->unused == admission::traffic{});
  check(fabric.settle_grant(*spent, 200ms) == grants::settlement::applied);
  auto const after_report = fabric.drive(0, admission::tick{200ms});

  check(!after_report.progressed && after_report.wake == 1200ms);

  check(state.steps == 1 && state.completions == 0);

  check(fabric.drive(0, admission::tick{1200ms}).progressed);

  check(state.steps == 2 && state.completions == 1);

  auto const release = fabric.prepare_grant_report(*grant, true);
  check(release && release->spent == admission::traffic{} &&
        release->unused == admission::traffic{});
  check(fabric.settle_grant(*release, 1200ms) == grants::settlement::applied);
  fabric.finish();
  check(fabric.drive(0, admission::tick{1200ms}).retired);
}
void recall_during_active_vector_segment() {
  constexpr auto service = admission::service_class::normal;

  constexpr auto scale = admission::credit_per_unit;

  admission::configuration_policy policy{};

  policy.root.burst[0] = 4;
  policy.classes[static_cast<std::size_t>(service)] = policy.root;

  std::array cores{admission::core_state{1}};

  const std::array lanes{workers::lane{0, true}};

  std::array<workers::slot, 1> queue{};

  std::array<grants::slot, 1> backing{};
  workers::fabric fabric(workers::fabric::checked{}, queue, cores, lanes,
                         policy, {1, 0, 0, 0}, 1, {}, {},
                         {backing, {1, 0, 0, 0}, {3, 0, 0, 0}}, 0, true);
  check(fabric.valid());
  const auto grant = fabric.issue_grant(0, service, {3, 0, 0, 0}, 0ns);
  check(grant.has_value());

  struct observation {
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
    unsigned steps{};
    unsigned completions{};
  } state;
  workers::work const vector{
      .plan = {service, {1, 0, 0, 0}, {}},
      .view = workers::placement::vector,
      .context = &state,
      .execute = nullptr,
      .complete =
          +[](void *context, workers::outcome result) noexcept {
            check(result == workers::outcome::value);

            check(++static_cast<observation *>(context)->completions == 1);
          },
      .core = 0,
      .step =
          +[](void *context) noexcept {
            auto &state = *static_cast<observation *>(context);

            if (++state.steps == 1) {
              state.entered.release();
              check(state.resume.try_acquire_for(3s));
            }

            return state.steps < 3;
          },
      .grant = *grant};
  check(fabric.publish(vector) == workers::publication::accepted);
  std::thread driver([&] { check(fabric.drive(0, {}).progressed); });

  check(state.entered.try_acquire_for(3s));

  fabric.recall_grants();
  check(fabric.recalled_grant(0).value() == grant.value());
  const auto report = fabric.prepare_grant_report(*grant, true);
  check(report && report->spent[0] == scale && report->unused[0] == 2 * scale);
  check(fabric.settle_grant(*report, 0ns) == grants::settlement::applied);
  const auto during = fabric.try_usage();
  check(during && during->permits_and_tokens.active == 1);

  state.resume.release();

  driver.join();

  check(state.steps == 1 && state.completions == 0);

  check(fabric.drive(0, {}).progressed);
  check(fabric.drive(0, {}).progressed);

  check(state.steps == 3 && state.completions == 1);

  const auto settled = fabric.try_usage();
  check(settled && settled->permits_and_tokens.active == 0 &&
        settled->permits_and_tokens.root_balance[0] == scale);
}

struct allocation_probe {
  std::binary_semaphore done{0};
  sched_flow::memory::worker_resource *expected{};
  void *allocation{};
};

struct allocation_receiver {
  using receiver_concept = sched_flow::execution::receiver_t;
  allocation_probe *probe;
  bool *busy;
  void set_value() && noexcept {
    auto *resource = sched_flow::memory::current_worker_resource();
    check(resource == probe->expected);
    probe->allocation = resource->try_allocate(32, 16);
    probe->done.release();
  }
  void set_stopped() && noexcept { std::abort(); }
  void set_error(sched_flow::execution::fixed_pool_error error) && noexcept {
    check(error == sched_flow::execution::fixed_pool_error::busy);

    *busy = true;
  }
};

void idle_hosted_remote_collection() {
#if defined(__linux__)
  namespace mem = sched_flow::memory;

  namespace ex = sched_flow::execution;

  check(mem::current_worker_resource() == nullptr);

  auto resource = std::make_shared<mem::worker_resource>();
  std::array resources{resource};
  ex::fixed_thread_pool pool{1, 1, ex::fixed_pool_placement::portable,
                             resources};

  allocation_probe probe;

  probe.expected = resource.get();

  auto const admission_deadline = workers::fabric::clock::now() + 2s;

  for (;;) {
    bool busy = false;
    auto operation = ex::connect(ex::schedule(pool.get_scheduler()),
                                 allocation_receiver{&probe, &busy});
    ex::start(operation);

    if (busy) {
      check(workers::fabric::clock::now() < admission_deadline);

      std::this_thread::yield();

      continue;
    }

    check(probe.done.try_acquire_until(admission_deadline));
    check(probe.allocation != nullptr);

    auto const before = mem::detail::worker_observation::collected(*resource);
    resource->deallocate(probe.allocation, 32, 16);

    auto const limit = workers::fabric::clock::now() + 5s;
    while (mem::detail::worker_observation::collected(*resource) == before &&
           workers::fabric::clock::now() < limit)
      std::this_thread::sleep_for(1ms);

    check(mem::detail::worker_observation::collected(*resource) > before);

    pool.finish();
    pool.join();

    break;
  }

  check(mem::current_worker_resource() == nullptr);
#endif
}

void busy_fabric_remote_collection() {
#if defined(__linux__)
  namespace mem = sched_flow::memory;

  admission::configuration_policy policy{};

  policy.root = {{64, 0, 0, 0}, {64, 0, 0, 0}};
  policy.classes[2] = policy.root;

  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array<workers::slot, 32> queue{};

  std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 0}, 1, {}, {});

  struct state {
    mem::worker_resource resource;
    std::binary_semaphore allocated{0};
    std::binary_semaphore released{0};
    std::binary_semaphore done{0};
    void *block{};
    unsigned executed{};
    unsigned completed{};
    unsigned collected_at{};
  } probe;

  struct task_context {
    state *probe;
  };

  std::array<task_context, 32> contexts{};

  workers::work task{{admission::service_class::normal, {1, 0, 0, 0}, {}},
                     workers::placement::task,
                     nullptr,
                     +[](void *context) noexcept {
                       ++static_cast<task_context *>(context)->probe->executed;
                     },
                     +[](void *context, workers::outcome result) noexcept {
                       check(result == workers::outcome::value);

                       auto &s = *static_cast<task_context *>(context)->probe;

                       if (++s.completed == 32)
                         s.done.release();
                     }};

  for (auto &context : contexts) {
    context.probe = &probe;
    task.context = &context;

    check(fabric.publish(task) == workers::publication::accepted);
  }

  workers::fabric::maintenance_hook hook{
      &probe, +[](void *context, std::size_t, std::uint32_t) noexcept {
        auto &s = *static_cast<state *>(context);

        if (s.resource.collect(4, 1) != 0)
          s.collected_at = s.executed;
      }};
  std::thread driver([&] {
    check(probe.resource.bind());
    probe.block = probe.resource.try_allocate(32, 16);
    check(probe.block != nullptr);
    probe.allocated.release();
    probe.released.acquire();

    fabric.run(0, hook);

    probe.resource.retire();
  });

  check(probe.allocated.try_acquire_for(2s));
  probe.resource.deallocate(probe.block, 32, 16);
  probe.released.release();
  check(probe.done.try_acquire_for(2s));

  fabric.finish();

  driver.join();

  check(probe.completed == 32 && probe.executed == 32);
  check(probe.collected_at == 16);
  check(mem::detail::worker_observation::collected(probe.resource) == 1);
#endif
}

void hosted_resource_lifetime() {
#if defined(__linux__)
  auto resource = std::make_shared<sched_flow::memory::worker_resource>();
  std::array resources{resource};
  sched_flow::execution::fixed_thread_pool pool{
      1, 1, sched_flow::execution::fixed_pool_placement::portable, resources};

  check(!resource->bind());

  pool.finish();
  pool.join();

  check(resource->bind());
  resource->retire();
#endif
}

void idle_maintenance_reenters_fabric() {
  admission::configuration_policy policy{};

  std::array<admission::core_state, 1> cores{admission::core_state{1}};

  std::array<workers::slot, 1> queue{};

  std::array lanes{workers::lane{0, true}};
  workers::fabric fabric(queue, cores, lanes, policy, {1, 0, 0, 0}, 1, {}, {});
  struct state {
    workers::fabric *fabric;
    std::atomic<unsigned> calls{};
    std::atomic<unsigned> available{};
  } probe{&fabric};
  workers::fabric::maintenance_hook hook{
      &probe,
      +[](void *context, std::size_t worker, std::uint32_t free) noexcept {
        auto &s = *static_cast<state *>(context);

        (void)s.fabric->inspect_parking(worker);
        s.available.store(free, std::memory_order_relaxed);
        s.calls.fetch_add(1, std::memory_order_release);
      }};
  std::thread driver([&] { fabric.run(0, hook); });

  auto const limit = workers::fabric::clock::now() + 2s;
  while (probe.calls.load(std::memory_order_acquire) == 0 &&
         workers::fabric::clock::now() < limit)
    std::this_thread::yield();

  check(probe.calls.load(std::memory_order_acquire) != 0);
  check(probe.available.load(std::memory_order_relaxed) == 1);

  fabric.finish();

  driver.join();
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view{argv[1]} == "ingress") {
    publication_during_assessment();

    incremental_ingress_deadline_order();

    incremental_ingress_recall_order();

    ingress_topologies();

    ingress_empty_after_rejection();

    ingress_shutdown_race();

    return 0;
  }
  if (argc == 2 && std::string_view{argv[1]} == "ingress-topologies") {
    ingress_topologies();
    return 0;
  }
  if (argc == 2 && std::string_view{argv[1]} == "ingress-empty") {
    ingress_empty_after_rejection();
    return 0;
  }
  if (argc == 2 && std::string_view{argv[1]} == "ingress-incremental") {
    incremental_ingress_deadline_order();

    incremental_ingress_recall_order();

    return 0;
  }
  if (argc == 2 && std::string_view{argv[1]} == "grants") {
    grant_dispatch_and_age_recall();

    grant_ack_wakes_closed_fabric();

    pending_read_recall_preserves_write_wake();

    grant_funded_vector_yield_reacquires_admission();

    recall_during_active_vector_segment();

    return 0;
  }

  check(argc == 1);

  idle_hosted_remote_collection();

  busy_fabric_remote_collection();

  hosted_resource_lifetime();

  idle_maintenance_reenters_fabric();

  refill();

  idle_drive_refills_traffic();

  yielded_segments_reacquire_admission();

  worker_owned_segment_continuation();

  stop_orders_against_commit();

  bypass_eligibility_and_failed_commit();

  bound_candidate_selection();

  identity_collision_and_reuse();

  selective_assessment_after_policy_and_readiness_changes();

  native_refill();

  weighted_deadline_and_control();

  accumulation();

  local_selection_and_steal();

  partitioned_queue_reuse();

  publication_during_assessment();

  incremental_ingress_deadline_order();

  incremental_ingress_recall_order();

  ingress_topologies();

  ingress_empty_after_rejection();

  ingress_shutdown_race();

  sparse_membership_wraparound();

  refreshed_control_and_claim();

  retirement_queue_handshake(true);

  retirement_queue_handshake(false);

  placement_skips_disabled_core();

  permit_turn_preserves_surplus();

  mutable_core_permits(true);

  mutable_core_permits(false);

  targeted_parking();

  indexed_wakes_across_bitmap_words(true);

  indexed_wakes_across_bitmap_words(false);

  shared_wake_traffic_and_cancellation();

  shared_refill_wakes(false);

  shared_refill_wakes(true);

  permit_turn_and_retirement();
}

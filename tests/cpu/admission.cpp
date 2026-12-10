#include "ledger.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <iostream>
#include <limits>
#include <source_location>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

namespace {
using namespace sched_flow::cpu::admission;
using sched_flow::control::operation_control;
using sched_flow::control::progress;

constexpr auto scale = credit_per_unit;
constexpr auto normal = service_class::normal;
constexpr auto normal_index = static_cast<std::size_t>(normal);
constexpr auto rescue = service_class::rescue;
constexpr auto rescue_index = static_cast<std::size_t>(rescue);
constexpr eligibility ready{true, true, true};

auto at(tick now = tick{}) -> accounting_time { return accounting_time{now}; }

auto read_test_clock(void const *context) noexcept -> tick {
  return *static_cast<tick const *>(context);
}

void check(bool value,
           std::source_location where = std::source_location::current()) {
  if (!value) {
    std::cerr << where.file_name() << ':' << where.line() << '\n';
    std::abort();
  }
}

auto reserve_work(operation_control &control) -> operation_control::work_ref {
  auto publisher = control.try_publish();
  return publisher.take_work();
}

struct fixture {
  core_state cores[2]{core_state{1}, core_state{2}};
  ledger account;
  operation_control control{{nullptr, [](void *, progress) noexcept {}},
                            {nullptr, [](void *) noexcept {}}};
  explicit fixture(configuration_policy policy, tick now = tick{0}) {
    check(
        account.configure(policy, {10, 10, 10, 10}, 2, cores, now).has_value());
  }
};

auto policy() -> configuration_policy {
  configuration_policy result{.mode = mode::fixed,
                              .root = {{10, 10, 10, 10}, {12, 12, 12, 12}},
                              .classes = {}};
  result.classes[normal_index] = {{8, 8, 8, 8}, {8, 8, 8, 8}};
  result.classes[rescue_index] = {{2, 2, 2, 2}, {4, 4, 4, 4}};
  return result;
}

void speculative_traffic() {
  fixture setup{policy()};
  auto budget = setup.account.try_project_traffic(at());
  check(budget.has_value());
  plan const first{normal, {8, 1, 1, 8}, {}};
  check(budget->try_spend(first));
  plan const conflicting{normal, {0, 7, 0, 1}, {}};
  check(budget->assess(conflicting) ==
        decision{status::refill, tick{125'000'000}});
  check(!budget->try_spend(conflicting));
  check(budget->try_spend({normal, {0, 7, 7, 0}, {}}));
  check(budget->try_spend({rescue, {4, 4, 4, 4}, {}}));
  check(!budget->try_spend(first));

  // The actual ledger still has its initial credits and both permits.
  auto const snapshot = setup.account.try_snapshot(at(), 0);
  check(snapshot && snapshot->root.balance == traffic{12 * scale, 12 * scale,
                                                      12 * scale, 12 * scale});
  check(snapshot->active == 0);
  segment real{setup.account, reserve_work(setup.control), first};
  check(setup.account.try_commit(real, 0, at(), ready).status ==
        status::committed);
  check(setup.account.try_settle(real) == status::settled);

  auto observe_policy = policy();
  observe_policy.mode = mode::observe;
  fixture observe{observe_policy};
  auto shadow = observe.account.try_project_traffic(at());
  check(shadow && shadow->try_spend(first) && shadow->try_spend(first));
}

void prepared_assessment(mode accounting) {
  auto config = policy();
  config.mode = accounting;
  fixture scalar{config};
  fixture batched{config};
  const plan charge{normal, {8, 0, 0, 0}, {}};
  const plan empty{normal, {}, {}};
  const plan dated{normal, {}, tick{125'000'000}};
  const plan excessive{normal, {11, 0, 0, 0}, {}};
  const std::array plans{charge, empty, dated, excessive};
  struct records {
    segment running, request, probe, expired, oversized;
    records(fixture &setup, std::array<plan, 4> const &plans)
        : running(setup.account, reserve_work(setup.control), plans[0]),
          request(setup.account, reserve_work(setup.control), plans[0]),
          probe(setup.account, reserve_work(setup.control), plans[1]),
          expired(setup.account, reserve_work(setup.control), plans[2]),
          oversized(setup.account, reserve_work(setup.control), plans[3]) {}
  };
  records left{scalar, plans};
  records right{batched, plans};
  for (auto *setup : {&scalar, &batched}) {
    auto &running = setup == &scalar ? left.running : right.running;
    check(setup->account.try_commit(running, 0, at(), ready).status ==
          status::committed);
  }
  struct clock_sample {
    tick now{125'000'000};
    mutable unsigned reads{};
  } sampled;
  const accounting_time clock{&sampled, *+[](void const *context) noexcept {
                                const auto &clock =
                                    *static_cast<clock_sample const *>(context);
                                ++clock.reads;
                                return clock.now;
                              }};
  check(scalar.account.try_assess(left.probe, 2, clock, ready).status ==
        status::invalid_request);
  check(scalar.account.try_assess(left.probe, 0, clock, {}).status ==
        status::dependency);
  check(sampled.reads == 0);

  const auto compare = [&](records &left, records &right) {
    const auto now = at(sampled.now);
    ledger::assessment_session session{batched.account, clock};
    const auto candidate = [&](segment &first, segment &second,
                               std::size_t core, eligibility eligible) {
      check(session.assess(second, core, eligible) ==
            scalar.account.try_assess(first, core, now, eligible));
    };
    candidate(left.request, right.request, 1, ready);
    candidate(left.running, right.running, 0, ready);
    candidate(left.probe, right.probe, 0, ready);
    candidate(left.probe, right.probe, 1, ready);
    candidate(left.probe, right.probe, 2, ready);
    candidate(left.probe, right.probe, 0, {false, true, true});
    candidate(left.probe, right.probe, 0, {true, false, true});
    candidate(left.probe, right.probe, 0, {true, true, false});
    candidate(left.expired, right.expired, 0, ready);
    candidate(left.oversized, right.oversized, 0, ready);
    check(session.available(0)->core == scalar.account.try_available(0)->core);
    check(session.available(1)->global ==
          scalar.account.try_available(1)->global);
    traffic_projection projection;
    check(session.project_traffic(projection).has_value());
    auto scalar_projection = scalar.account.try_project_traffic(now);
    check(scalar_projection &&
          projection.assess(charge) == scalar_projection->assess(charge));
    check(projection.try_spend(empty));
    check(batched.account.try_assess(right.probe, 1, clock, ready).status ==
          status::contended);
  };

  compare(left, right);
  check(sampled.reads == 1);
  check(scalar.account.try_snapshot(at(sampled.now), 0) ==
        batched.account.try_snapshot(at(sampled.now), 0));
  check(scalar.account.try_settle(left.running) == status::settled);
  check(batched.account.try_settle(right.running) == status::settled);
  compare(left, right);
  check(sampled.reads == 2);

  config.classes[normal_index].burst = {1, 1, 1, 1};
  check(scalar.account.try_reconfigure(config, at(sampled.now)).has_value());
  check(batched.account.try_reconfigure(config, at(sampled.now)).has_value());
  compare(left, right);
  check(sampled.reads == 3);
  check(batched.account.try_commit(right.probe, 0, clock, ready).status ==
        status::committed);
  check(sampled.reads == 4);
  check(batched.account.try_settle(right.probe) == status::settled);
}

void boundaries() {
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  check(round_charge(129, 64) == 3);
  check(round_charge(max, max) == 1);
  check(round_charge(max, 2) == max / 2 + 1);
  check(!round_charge(max, 0).has_value());
  check(to_tick(std::chrono::nanoseconds{-1}) ==
        std::unexpected(error::overflow));
  check(to_tick(std::chrono::nanoseconds::max()) ==
        tick{static_cast<quantity>(std::chrono::nanoseconds::max().count())});

  auto config = policy();
  config.classes[normal_index].burst[0] = max;
  fixture setup{policy()};
  core_state core{1};
  ledger other;
  check(other.configure(config, {}, 1, std::span{&core, 1}, tick{0}) ==
        std::unexpected(error::overflow));
  config = policy();
  config.root.rate[0] = 9;
  check(other.configure(config, {}, 1, std::span{&core, 1}, tick{0}) ==
        std::unexpected(error::invalid_configuration));
  config.root.rate[0] = max;
  config.classes[normal_index].rate[0] = max;
  check(other.configure(config, {}, 1, std::span{&core, 1}, tick{0}) ==
        std::unexpected(error::invalid_configuration));
  config = policy();
  config.root.burst[0] = 11;
  check(other.configure(config, {}, 1, std::span{&core, 1}, tick{0}) ==
        std::unexpected(error::invalid_configuration));
  check(!setup.account.try_snapshot(at(), 2));

  config = policy();
  config.root.rate = {max, 0, 0, 0};
  config.classes[normal_index].rate = {max, 0, 0, 0};
  config.classes[rescue_index].rate = {};
  fixture fast{config};
  segment first{
      fast.account, reserve_work(fast.control), {normal, {8, 8, 0, 0}, {}}};
  check(fast.account.try_commit(first, 0, at(), ready).status ==
        status::committed);
  check(fast.account.try_settle(first) == status::settled);
  check(fast.account.try_settle(first) == status::inactive);
  segment no_rate{
      fast.account, reserve_work(fast.control), {normal, {1, 1, 0, 0}, {}}};
  check(fast.account.try_commit(no_rate, 0, at(), ready).status ==
        status::zero_rate);
  auto huge = fast.account.try_snapshot(at(tick{max}), 0).value();
  check(huge.classes[normal_index].balance[0] == 8 * scale);
  check(huge.classes[normal_index].balance[1] == 0);
  check(fast.account.try_snapshot(at(tick{max - 1}), 0) ==
        std::unexpected(error::stale_time));
  segment last{
      fast.account, reserve_work(fast.control), {normal, {8, 0, 0, 0}, {}}};
  check(fast.account.try_commit(last, 0, at(tick{max}), ready).status ==
        status::committed);
  check(fast.account.try_settle(last) == status::settled);
  segment no_time{
      fast.account, reserve_work(fast.control), {normal, {1, 0, 0, 0}, {}}};
  check(fast.account.try_commit(no_time, 0, at(tick{max}), ready).status ==
        status::clock_range);

  config = {};
  config.mode = mode::observe;
  check(other.configure(config, {max, 0, 0, 0}, 1, std::span{&core, 1}, tick{0})
            .has_value());
  segment huge_observation{
      other, reserve_work(fast.control), {normal, {max, 0, 0, 0}, {}}};
  segment another_observation{
      other, reserve_work(fast.control), {rescue, {1, 0, 0, 0}, {}}};
  check(other.try_commit(huge_observation, 0, at(), ready).status ==
        status::committed);
  check(other.try_commit(another_observation, 0, at(), ready).status ==
        status::global_permits);
  check(other.try_settle(huge_observation) == status::settled);
  check(other.try_commit(another_observation, 0, at(), ready).status ==
        status::committed);
  check(other.try_settle(another_observation) == status::settled);
  auto const observed = other.try_snapshot(at(), 0).value();
  check(observed.root.observed[0] == max);
  check(observed.classes[normal_index].observed[0] == max);
  check(observed.classes[rescue_index].observed[0] == 1);
}

void transactions() {
  fixture setup{policy()};
  auto &account = setup.account;
  auto &control = setup.control;
  segment first{account, reserve_work(control), {normal, {2, 3, 4, 5}, {}}};
  segment second{account, reserve_work(control), {rescue, {1, 2, 3, 4}, {}}};
  segment third{account, reserve_work(control), {normal, {1, 1, 1, 1}, {}}};
  segment too_large{account, reserve_work(control), {normal, {9, 0, 0, 0}, {}}};
  segment expired{account, reserve_work(control), {normal, {}, tick{0}}};
  auto const before = account.try_snapshot(at(), 0).value();
  check(account.try_commit(first, 0, at(), {false, true, true}).status ==
        status::dependency);
  check(account.try_commit(first, 0, at(), {true, false, true}).status ==
        status::lifetime);
  check(account.try_commit(first, 0, at(), {true, true, false}).status ==
        status::ineligible);
  check(account.try_commit(too_large, 0, at(), ready).status ==
        status::oversized);
  check(account.try_commit(expired, 0, at(), ready).status == status::expired);
  check(account.try_snapshot(at(), 0) == before);
  check(account.try_commit(first, 0, at(), ready).status == status::committed);
  auto const committed = account.try_snapshot(at(), 0).value();
  check(committed.root.balance ==
        traffic{10 * scale, 9 * scale, 8 * scale, 7 * scale});
  check(committed.classes[normal_index].balance ==
        traffic{6 * scale, 5 * scale, 4 * scale, 3 * scale});
  check(account.try_commit(second, 0, at(), ready).status ==
        status::core_permits);
  check(account.try_snapshot(at(), 0) == committed);
  check(account.try_commit(second, 1, at(), ready).status == status::committed);
  check(account.try_commit(third, 1, at(), ready).status ==
        status::global_permits);
  check(account.try_commit(first, 1, at(), ready).status == status::inactive);
  control.seal();
  check(account.try_settle(first) == status::settled);
  check(account.try_settle(second) == status::settled);
  check(account.try_commit(third, 1, at(), ready).status == status::sealed);
  auto const after = account.try_snapshot(at(), 1).value();
  check(after.active == 0 && after.core_active == 0);
  check(after.root.balance ==
        traffic{9 * scale, 7 * scale, 5 * scale, 3 * scale});
}

void reconfiguration() {
  auto config = policy();
  fixture setup{config};
  auto &account = setup.account;
  segment spend{
      account, reserve_work(setup.control), {normal, {8, 0, 0, 0}, {}}};
  check(account.try_commit(spend, 0, at(), ready).status == status::committed);
  check(account.try_settle(spend) == status::settled);
  segment wait{
      account, reserve_work(setup.control), {normal, {5, 0, 0, 0}, {}}};
  check(account.try_commit(wait, 0, at(tick{1}), ready) ==
        decision{status::refill, tick{625'000'000}});
  config.classes[normal_index].rate[0] = 4;
  config.classes[normal_index].burst[1] = 9;
  config.root.burst[1] = 13;
  config.root.burst[2] = 8;
  config.classes[normal_index].burst[2] = 4;
  auto const at_change = at(tick{250'000'000});
  check(account.try_reconfigure(config, at_change).has_value());
  auto const changed = account.try_snapshot(at_change, 0).value();
  check(changed.classes[normal_index].balance ==
        traffic{2 * scale, 8 * scale, 4 * scale, 8 * scale});
  check(changed.root.balance[2] == 8 * scale);
  check(account.try_commit(wait, 0, at_change, ready) ==
        decision{status::refill, tick{1'000'000'000}});
  check(account.try_reconfigure(config, at()) ==
        std::unexpected(error::stale_time));
  config.mode = mode::observe;
  check(account.try_reconfigure(config, at_change).has_value());
  segment shadow{
      account, reserve_work(setup.control), {normal, {10, 1, 0, 0}, {}}};
  check(account.try_commit(shadow, 0, at_change, ready).status ==
        status::committed);
  config.mode = mode::fixed;
  check(account.try_reconfigure(config, at_change) ==
        std::unexpected(error::drain_required));
  check(account.try_settle(shadow) == status::settled);
  check(account.try_reconfigure(config, at_change).has_value());
  auto const enforced = account.try_snapshot(at_change, 0).value();
  check(enforced.root.balance == traffic{} &&
        enforced.classes[normal_index].balance == traffic{});
  check(enforced.root.observed == traffic{10, 1, 0, 0} &&
        enforced.classes[normal_index].observed == enforced.root.observed);
  check(account.try_commit(wait, 0, at_change, ready) ==
        decision{status::refill, tick{1'500'000'000}});
}

void full_bucket_discards_fraction() {
  auto config = policy();
  fixture setup{config};
  auto &account = setup.account;
  segment spend{
      account, reserve_work(setup.control), {normal, {1, 0, 0, 0}, {}}};
  check(account.try_commit(spend, 0, at(), ready).status == status::committed);
  check(account.try_settle(spend) == status::settled);

  // The missing unit refills in 125 ms. Another 1 ns must not survive the cap.
  auto const change = tick{125'000'001};
  auto current = change;
  accounting_time const clock{&current, read_test_clock};
  ++config.classes[normal_index].burst[0];
  ++config.root.burst[0];
  check(account.try_reconfigure(config, clock).has_value());
  segment more{
      account, reserve_work(setup.control), {normal, {9, 0, 0, 0}, {}}};
  auto const due = change + tick{125'000'000};
  check(account.try_commit(more, 0, clock, ready) ==
        decision{status::refill, due});
  current = due - tick{1};
  check(account.try_commit(more, 0, clock, ready) ==
        decision{status::refill, due});
  current = due;
  check(account.try_commit(more, 0, clock, ready).status == status::committed);
  check(account.try_settle(more) == status::settled);
}

void exit_owns_control_reference() {
  fixture setup{policy()};
  {
    segment item{setup.account, reserve_work(setup.control), {normal, {}, {}}};
    check(setup.account.try_commit(item, 0, at(), ready).status ==
          status::committed);
    setup.control.seal();
    auto drain = setup.control.try_take_drain();
    if (!drain)
      std::abort();
    std::move(*drain).complete();
    check(!setup.control.try_take_finalizer());
    check(setup.account.try_settle(item) == status::settled);
    check(!setup.control.try_take_finalizer());
  } // Returning the record retires its outstanding control reference.
  auto terminal = setup.control.try_take_finalizer();
  if (!terminal)
    std::abort();
  std::move(*terminal).deliver();
}

void model() {
  // Scalar rational recurrence in a small range, independently evaluated
  // for every class and dimension. The trace mixes both classes and exits.
  auto const config = policy();
  fixture setup{config};
  std::array<traffic, class_count> balances{};
  traffic root{};
  struct sample {
    tick time;
    traffic prior_spend;
  };
  constexpr unsigned steps = 3000;
  std::array<sample, steps> history{};
  traffic total_spend{};
  for (std::size_t dim = 0; dim < root.size(); ++dim) {
    root[dim] = config.root.burst[dim] * scale;
    for (std::size_t cls = 0; cls < balances.size(); ++cls) {
      balances[cls][dim] = config.classes[cls].burst[dim] * scale;
    }
  }
  tick now{};
  std::uint32_t random = 0x4ab3'ce08;
  for (unsigned step = 0; step < steps; ++step) {
    random = random * 1'664'525U + 1'013'904'223U;
    auto const gap = (random >> 8U) % 310'000'000U;
    now += tick{gap};
    history[step] = {now, total_spend};
    auto const cls = (random & 8U) == 0 ? normal : rescue;
    auto const selected = static_cast<std::size_t>(cls);
    traffic charge{};
    bool fits = true;
    bool funded = true;
    std::uint64_t max_delay = 0;
    for (std::size_t dim = 0; dim < root.size(); ++dim) {
      charge[dim] = (random >> (16U + 4U * dim)) % 10U;
      root[dim] = std::min(config.root.burst[dim] * scale,
                           root[dim] + config.root.rate[dim] * gap);
      for (std::size_t index = 0; index < balances.size(); ++index) {
        auto const &bucket = config.classes[index];
        balances[index][dim] =
            std::min(bucket.burst[dim] * scale,
                     balances[index][dim] + bucket.rate[dim] * gap);
      }
      fits &= charge[dim] <= config.classes[selected].burst[dim];
      auto const amount = charge[dim] * scale;
      if (amount > balances[selected][dim]) {
        funded = false;
        auto const rate = config.classes[selected].rate[dim];
        auto const deficit = amount - balances[selected][dim];
        max_delay = std::max(max_delay, (deficit + rate - 1) / rate);
      }
    }
    segment item{setup.account, reserve_work(setup.control), {cls, charge, {}}};
    auto const result = setup.account.try_commit(item, 0, at(now), ready);
    if (!fits) {
      check(result.status == status::oversized);
    } else if (!funded) {
      check(result == decision{status::refill, now + tick{max_delay}});
    } else {
      check(result.status == status::committed);
      for (std::size_t dim = 0; dim < root.size(); ++dim) {
        root[dim] -= charge[dim] * scale;
        balances[selected][dim] -= charge[dim] * scale;
        total_spend[dim] += charge[dim] * scale;
      }
      check(setup.account.try_settle(item) == status::settled);
    }
    auto const actual = setup.account.try_snapshot(at(now), 0).value();
    check(actual.root.balance == root);
    for (std::size_t index = 0; index < balances.size(); ++index) {
      check(actual.classes[index].balance == balances[index]);
    }
    for (std::size_t dim = 0; dim < root.size(); ++dim) {
      check(balances[normal_index][dim] + balances[rescue_index][dim] <=
            root[dim]);
      for (auto index : {0U, step, random % (step + 1)}) {
        auto const &start = history[index];
        auto const committed = total_spend[dim] - start.prior_spend[dim];
        check(committed <=
              config.root.burst[dim] * scale +
                  config.root.rate[dim] * (now - start.time).count());
      }
    }
  }
}

void races() {
  fixture setup{policy()};
  std::array<status, 2> commits{};
  std::array<status, 2> exits{};
  segment item{
      setup.account, reserve_work(setup.control), {normal, {1, 0, 0, 0}, {}}};
  std::barrier start{2};
  std::barrier exit{2};
  auto run = [&](std::size_t index) {
    start.arrive_and_wait();
    do {
      commits[index] = setup.account.try_commit(item, 0, at(), ready).status;
    } while (commits[index] == status::contended);
    exit.arrive_and_wait();
    do {
      exits[index] = setup.account.try_settle(item);
    } while (exits[index] == status::contended);
  };
  std::jthread left{run, 0};
  std::jthread right{run, 1};
  left.join();
  right.join();
  check(std::ranges::count(commits, status::committed) == 1);
  check(std::ranges::count(commits, status::inactive) == 1);
  check(std::ranges::count(exits, status::settled) == 1);
  check(std::ranges::count(exits, status::inactive) == 1);
  check(setup.account.try_snapshot(at(), 0)->root.balance[0] == 11 * scale);

  for (unsigned iteration = 0; iteration < 64; ++iteration) {
    fixture fresh{policy()};
    segment racing{
        fresh.account, reserve_work(fresh.control), {normal, {1, 0, 0, 0}, {}}};
    std::barrier go{2};
    std::jthread seal{[&] {
      go.arrive_and_wait();
      fresh.control.seal();
    }};
    go.arrive_and_wait();
    auto const result = fresh.account.try_commit(racing, 0, at(), ready);
    seal.join();
    if (result.status == status::committed) {
      check(fresh.account.try_settle(racing) == status::settled);
      check(fresh.account.try_snapshot(at(), 0)->root.balance[0] == 11 * scale);
    } else {
      check(result.status == status::sealed);
      check(fresh.account.try_snapshot(at(), 0)->root.balance[0] == 12 * scale);
    }
  }
}

void reconfiguration_race() {
  auto config = policy();
  config.mode = mode::observe;
  fixture setup{config};
  config.mode = mode::fixed;
  segment item{
      setup.account, reserve_work(setup.control), {normal, {1, 0, 0, 0}, {}}};
  std::barrier start{2};
  decision result{};
  std::jthread worker{[&] {
    start.arrive_and_wait();
    do {
      result = setup.account.try_commit(item, 0, at(), ready);
    } while (result.status == status::contended);
  }};
  start.arrive_and_wait();
  auto changed = setup.account.try_reconfigure(config, at());
  while (changed == std::unexpected(error::contended)) {
    changed = setup.account.try_reconfigure(config, at());
  }
  worker.join();
  if (changed) {
    check(result == decision{status::refill, tick{125'000'000}});
    check(setup.account.try_snapshot(at(), 0)->root.observed == traffic{});
  } else {
    check(changed == std::unexpected(error::drain_required));
    check(result.status == status::committed);
    check(setup.account.try_settle(item) == status::settled);
    check(setup.account.try_reconfigure(config, at()).has_value());
    check(setup.account.try_snapshot(at(), 0)->root.observed[0] == 1);
  }
  check(setup.account.try_snapshot(at(), 0)->root.balance == traffic{});
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 2)
    return 1;
  if (std::string_view{argv[1]} == "model") {
    boundaries();
    speculative_traffic();
    prepared_assessment(mode::fixed);
    prepared_assessment(mode::observe);
    transactions();
    reconfiguration();
    full_bucket_discards_fraction();
    exit_owns_control_reference();
    model();
  } else if (std::string_view{argv[1]} == "races") {
    races();
    reconfiguration_race();
  } else {
    return 1;
  }
}

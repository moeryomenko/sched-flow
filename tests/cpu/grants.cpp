#include "ledger.hpp"

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <optional>
#include <source_location>
#include <string_view>
#include <thread>

namespace {
using namespace sched_flow::cpu;
using namespace admission;
using sched_flow::control::operation_control;
using sched_flow::control::progress;

constexpr auto normal = service_class::normal;
constexpr auto normal_index = static_cast<std::size_t>(normal);
constexpr auto bulk = service_class::bulk;
constexpr auto bulk_index = static_cast<std::size_t>(bulk);
constexpr auto scale = credit_per_unit;
constexpr auto amount(quantity read) -> traffic { return {read, 0, 0, 0}; }
constexpr eligibility ready{true, true, true};

void check(bool value,
           std::source_location where = std::source_location::current()) {
  if (!value) {
    std::cerr << where.file_name() << ':' << where.line() << '\n';
    std::abort();
  }
}

auto at(quantity now = 0) -> accounting_time {
  return accounting_time{tick{now}};
}

auto policy(quantity cap, quantity rate) -> configuration_policy {
  configuration_policy result{};
  result.root = {amount(rate), amount(cap)};
  result.classes[normal_index] = result.root;
  return result;
}

struct operation {
  operation_control control{{nullptr, [](void *, progress) noexcept {}},
                            {nullptr, [](void *) noexcept {}}};
  segment item;
  operation(ledger &account, plan chosen)
      : item(account, control.try_publish().take_work(), chosen) {}
};

void core_permit_reduction() {
  std::array cores{core_state{2}, core_state{2}};
  ledger account;
  check(account.configure(policy(10, 1), amount(10), 2, cores, {}).has_value());
  operation first(account, {normal, amount(1), {}});
  operation second(account, {normal, amount(1), {}});
  operation third(account, {normal, amount(1), {}});
  check(account.try_commit(first.item, 0, at(), ready).status ==
        status::committed);
  check(account.try_commit(second.item, 0, at(), ready).status ==
        status::committed);
  check(!account.try_set_core_limit(0, 0));
  check(!account.try_set_core_limit(0, 3));
  check(!account.try_set_core_limit(2, 1));
  check(account.try_set_core_limit(0, 1).has_value());
  check(account.try_available(0).value().core == 0);
  check(account.try_assess(third.item, 0, at(), ready).status ==
        status::core_permits);
  check(account.try_settle(first.item) == status::settled);
  check(account.try_available(0).value().core == 0);
  check(account.try_commit(third.item, 0, at(), ready).status ==
        status::core_permits);
  check(account.try_settle(second.item) == status::settled);
  check(account.try_commit(third.item, 0, at(), ready).status ==
        status::committed);
  check(account.try_set_core_limit(0, 2).has_value());
  check(account.try_available(0).value().core == 1);
  check(account.try_settle(third.item) == status::settled);
}

void prepared_grant_projection() {
  const auto initial = policy(10, 1);
  const auto reduced = policy(6, 1);
  const plan charge{normal, amount(4), {}};
  struct fixture {
    std::array<core_state, 1> cores{core_state{1}};
    std::array<grants::slot, 1> holders{};
    ledger account;
    explicit fixture(configuration_policy const &policy) {
      const grants::profile grants{holders, amount(1), amount(8)};
      check(account.configure(policy, amount(10), 1, cores, {}, grants)
                .has_value());
    }
  };
  fixture scalar{initial}, batch{initial};
  traffic_projection_view prepared, nested;
  std::optional<projected_grants> scratch, nested_scratch;
  {
    ledger::assessment_session session{batch.account, at()};
    check(session.project_traffic(prepared, &scratch).has_value());
    check(!scratch);
  }
  auto const first =
      scalar.account.try_issue_grant(0, normal, amount(7), at()).value();
  auto const second =
      batch.account.try_issue_grant(0, normal, amount(7), at()).value();
  operation left{scalar.account, charge}, right{batch.account, charge};
  const auto compare = [&](bool grant_funds, bool live) {
    const auto now = at(scale);
    auto projection = scalar.account.try_project_traffic(now).value();
    auto copy = projection;
    ledger::assessment_session session{batch.account, now};
    check(session.project_traffic(prepared, &scratch).has_value());
    check(session.project_traffic(nested, &nested_scratch).has_value());
    check(scratch.has_value() == live && nested_scratch.has_value() == live);
    check(prepared.grant_funds(charge, second) == grant_funds);
    check(prepared.assess(charge, second) == projection.assess(charge, first));
    check(prepared.try_spend(charge, second) ==
          projection.try_spend(charge, first));
    check(prepared.assess(charge, second) == projection.assess(charge, first));
    check(nested.assess(charge, second) == copy.assess(charge, first));
    check(nested.grant_funds(charge, second) == grant_funds);
    check(copy.grant_funds(charge, first) == grant_funds);
    check(session.assess(right.item, 0, ready) ==
          scalar.account.try_assess(left.item, 0, now, ready));
  };
  compare(true, true);
  for (auto *account : {&scalar.account, &batch.account})
    check(account->try_reconfigure(reduced, at(scale)) ==
          std::unexpected(error::drain_required));
  compare(false, true);
  const auto release = [](ledger &account, grants::token grant) {
    auto const report = account.try_prepare_grant_report(grant, true).value();
    check(account.try_settle_grant(report, at(scale)) ==
          grants::settlement::applied);
  };
  release(scalar.account, first);
  release(batch.account, second);
  compare(false, false);
  check(batch.account.try_snapshot(at(scale), 0) ==
        scalar.account.try_snapshot(at(scale), 0));
}

void sparse_holder_projection() {
  std::array<core_state, grants::max_holders> cores{};
  std::array<grants::slot, grants::max_holders> holders{};
  ledger account;
  check(account
            .configure(policy(32, 0), amount(32), 1, cores, {},
                       {holders, amount(1), amount(24)})
            .has_value());

  constexpr auto first_core = std::size_t{64};
  constexpr auto last_core = grants::max_holders - 1;
  constexpr plan charge{normal, amount(6), {}};
  constexpr plan central{normal, amount(24), {}};
  auto empty = account.try_project_traffic(at()).value();
  auto first =
      account.try_issue_grant(first_core, normal, amount(8), at()).value();
  check(!empty.grant_funds(charge, first));
  auto one = account.try_project_traffic(at()).value();
  check(one.grant_funds(charge, first));
  auto last =
      account.try_issue_grant(last_core, normal, amount(8), at()).value();
  check(!one.grant_funds(charge, last));

  auto both = account.try_project_traffic(at()).value();
  auto copy = both;
  empty = both;
  check(copy.try_spend(charge, last));
  check(!copy.grant_funds(charge, last) && copy.grant_funds(charge, first));
  check(both.grant_funds(charge, last) && empty.grant_funds(charge, last));

  operation delegate{account, charge};
  check(
      account.try_commit(delegate.item, last_core, at(), ready, last).status ==
      status::committed);
  check(account.try_settle(delegate.item) == status::settled);
  const auto partial = account.try_prepare_grant_report(last, false).value();
  check(account.try_settle_grant(partial, at()) == grants::settlement::applied);
  auto stopping = account.try_prepare_grant_report(first, true).value();

  traffic_projection_view view;
  std::optional<projected_grants> scratch;
  const auto rebuild = [&] {
    ledger::assessment_session session{account, at()};
    check(session.project_traffic(view, &scratch).has_value());
  };
  rebuild();
  check(!view.grant_funds(charge, first) && !view.grant_funds(charge, last));
  check(view.grant_funds({normal, amount(2), {}}, last));
  check(view.assess(central).status == status::grant_return);
  check(account.try_settle_grant(stopping, at()) ==
        grants::settlement::applied);
  const auto reused =
      account.try_issue_grant(first_core, normal, amount(8), at()).value();
  check(reused != first);
  rebuild();
  check(!view.grant_funds(charge, first) && view.grant_funds(charge, reused));
  check(both.grant_funds(charge, first) && !both.grant_funds(charge, reused));

  check(account.try_recall_grants().has_value());
  rebuild();
  check(scratch.has_value() && !view.grant_funds(charge, reused));
  check(view.assess(central).status == status::grant_return);
  for (auto grant : {reused, last}) {
    auto release = account.try_prepare_grant_report(grant, true).value();
    check(account.try_settle_grant(release, at()) ==
          grants::settlement::applied);
  }
  rebuild();
  check(!scratch && !view.grant_funds(charge, reused));
}

void no_retroactive_refill() {
  std::array cores{core_state{1}, core_state{1}};
  std::array<grants::slot, 2> backing{};
  ledger account;
  check(account
            .configure(policy(10, 1), amount(10), 1, cores, {},
                       {backing, amount(1), amount(9)})
            .has_value());
  auto const grant =
      account.try_issue_grant(0, normal, amount(8), at()).value();
  operation_control control{{nullptr, [](void *, progress) noexcept {}},
                            {nullptr, [](void *) noexcept {}}};
  auto publisher = control.try_publish();
  segment item(account, publisher.take_work(), {normal, amount(3), {}});
  check(account.try_commit(item, 1, at(), ready, grant).status ==
        status::invalid_request);
  check(account.try_commit(item, 0, at(), ready, grant).status ==
        status::committed);
  check(account.try_commit(item, 0, at(), ready, grant).status ==
        status::inactive);
  check(account.try_settle(item) == status::settled);
  auto const report = account.try_prepare_grant_report(grant, false).value();
  auto const late = 9 * scale;
  check(account.try_settle_grant(report, at(late)) ==
        grants::settlement::applied);
  check(account.try_settle_grant(report, at(late)) ==
        grants::settlement::duplicate);
  auto const snapshot = account.try_snapshot(at(late), 0).value();
  check(snapshot.root.balance == amount(2 * scale));
  check(snapshot.root.outstanding == amount(5 * scale));
  check(snapshot.classes[normal_index] == snapshot.root);

  auto const released = account.try_prepare_grant_report(grant, true).value();
  check(account.try_settle_grant(released, at(late + scale)) ==
        grants::settlement::applied);
  auto const final = account.try_snapshot(at(late + scale), 0).value();
  check(final.root.balance == amount(8 * scale));
  check(final.root.outstanding == amount(0));
}

void pending_shrink() {
  auto old = policy(20, 2);
  old.classes[normal_index] = {amount(1), amount(10)};
  old.classes[bulk_index] = old.classes[normal_index];
  auto target = policy(8, 7);
  target.classes[normal_index] = {amount(3), amount(3)};
  target.classes[bulk_index] = {amount(4), amount(5)};
  std::array cores{core_state{1}, core_state{1}};
  std::array<grants::slot, 2> backing{};
  ledger account;
  check(account
            .configure(old, amount(10), 1, cores, {},
                       {backing, amount(1), amount(16)})
            .has_value());
  auto first = account.try_issue_grant(0, normal, amount(8), at()).value();
  auto second = account.try_issue_grant(1, bulk, amount(6), at()).value();
  operation work(account, {normal, amount(3), {}});
  operation other(account, {bulk, amount(2), {}});
  check(account.try_commit(work.item, 0, at(), ready, first).status ==
        status::committed);
  check(account.try_commit(other.item, 1, at(), ready, second).status ==
        status::global_permits);
  check(account.try_settle(work.item) == status::settled);
  check(account.try_commit(other.item, 1, at(), ready, second).status ==
        status::committed);
  check(account.try_settle(other.item) == status::settled);

  auto const report = account.try_prepare_grant_report(first, false).value();
  check(account.try_reconfigure(target, at(scale)) ==
        std::unexpected(error::drain_required));
  check(account.try_reconfigure(target, at(scale)) ==
        std::unexpected(error::drain_required));
  check(account.try_reconfigure(old, at(scale)) ==
        std::unexpected(error::grant_busy));
  check(account.try_recalled_grant(0).value() == first);
  check(account.try_recalled_grant(1).value() == second);
  check(account.try_prepare_grant_report(first, true) ==
        std::unexpected(error::grant_busy));

  operation denied(account, {normal, amount(1), {}});
  check(account.try_commit(denied.item, 0, at(scale), ready, first).status ==
        status::invalid_request);
  check(account.try_commit(denied.item, 0, at(scale), ready).status ==
        status::grant_return);
  operation too_large_for_target(account, {normal, amount(4), {}});
  check(account.try_assess(too_large_for_target.item, 0, at(scale), ready)
            .status == status::grant_return);

  struct bucket_totals {
    quantity balance;
    quantity outstanding;
  };
  struct paired_totals {
    bucket_totals root;
    bucket_totals normal;
    bucket_totals bulk;
  };
  auto read = [&](quantity seconds, paired_totals totals, bool pending) {
    auto const current = account.try_snapshot(at(seconds * scale), 0).value();
    check(current.policy == (pending ? old : target));
    check(current.pending == (pending ? std::optional{target} : std::nullopt));
    auto const compare = [](bucket_snapshot const &bucket,
                            bucket_totals expected) {
      check(bucket.balance == amount(expected.balance * scale));
      check(bucket.outstanding == amount(expected.outstanding * scale));
    };
    compare(current.root, totals.root);
    compare(current.classes[normal_index], totals.normal);
    compare(current.classes[bulk_index], totals.bulk);
  };
  read(40, {.root = {0, 14}, .normal = {0, 8}, .bulk = {0, 6}}, true);
  check(account.try_settle_grant(report, at(39 * scale)) ==
        grants::settlement::stale_time);
  check(account.try_prepare_grant_report(first, false) == report);
  check(account.try_settle_grant(report, at(40 * scale)) ==
        grants::settlement::applied);
  read(40, {.root = {0, 11}, .normal = {0, 5}, .bulk = {0, 6}}, true);
  auto const first_return =
      account.try_prepare_grant_report(first, true).value();
  check(account.try_settle_grant(first_return, at(41 * scale)) ==
        grants::settlement::applied);
  check(account.try_settle_grant(report, at()) ==
        grants::settlement::duplicate);
  check(account.try_issue_grant(0, normal, amount(1), at(41 * scale)) ==
        std::unexpected(error::grant_blocked));
  read(100, {.root = {2, 6}, .normal = {2, 0}, .bulk = {0, 6}}, true);
  auto const final = account.try_prepare_grant_report(second, true).value();
  check(final.spent == amount(2 * scale) && final.unused == amount(4 * scale));
  check(account.try_settle_grant(final, at(100 * scale)) ==
        grants::settlement::applied);
  read(100, {.root = {6, 0}, .normal = {2, 0}, .bulk = {4, 0}}, false);
  check(account.try_assess(too_large_for_target.item, 0, at(100 * scale), ready)
            .status == status::oversized);
  auto const after_change =
      account.try_snapshot(at(100 * scale + scale / 10), 0).value();
  check(after_change.root.balance == amount(67 * (scale / 10)));
  check(after_change.classes[normal_index].balance ==
        amount(23 * (scale / 10)));
  check(after_change.classes[bulk_index].balance == amount(44 * (scale / 10)));
  read(101, {.root = {8, 0}, .normal = {3, 0}, .bulk = {5, 0}}, false);
}

void paired_refill_window_during_recall() {
  constexpr auto critical = service_class::critical;
  constexpr auto critical_index = static_cast<std::size_t>(critical);
  configuration_policy old{};
  old.root = {{4, 1, 0, 0}, {12, 2, 0, 0}};
  old.classes[critical_index] = {amount(1), amount(4)};
  old.classes[normal_index] = {{1, 1, 0, 0}, {4, 2, 0, 0}};
  old.classes[bulk_index] = old.classes[critical_index];
  auto target = old;
  target.root.burst[0] = 5;
  target.classes[critical_index].burst[0] = 2;
  target.classes[normal_index].burst[0] = 3;
  target.classes[bulk_index].burst[0] = 0;
  std::array cores{core_state{1}};
  std::array<grants::slot, 1> backing{};
  ledger account;
  check(account
            .configure(old, {4, 2, 0, 0}, 1, cores, {},
                       {backing, amount(1), amount(3)})
            .has_value());
  auto const grant = account.try_issue_grant(0, bulk, amount(3), at()).value();
  plan const critical_read{critical, amount(1), {}};
  plan const mixed{normal, {1, 2, 0, 0}, {}};
  operation drain_critical(account, {critical, amount(4), {}});
  operation drain_normal(account, {normal, {4, 2, 0, 0}, {}});
  for (auto *item : {&drain_critical.item, &drain_normal.item}) {
    check(account.try_commit(*item, 0, at(), ready).status ==
          status::committed);
    check(account.try_settle(*item) == status::settled);
  }
  check(account.try_reconfigure(target, at()) ==
        std::unexpected(error::drain_required));

  operation read_only(account, {normal, amount(1), {}});
  operation both(account, mixed);
  check(account.try_assess(read_only.item, 0, at(), ready) ==
        (decision{status::refill, tick{scale}}));
  // Reads are available at 1s. By the time writes are ready at 2s,
  // critical has filled the two read units of effective root headroom.
  check(account.try_assess(both.item, 0, at(), ready) ==
        decision{status::grant_return});
  check(account.try_assess(read_only.item, 0, at(scale), ready).status ==
        status::committed);
  check(account.try_assess(both.item, 0, at(scale), ready) ==
        decision{status::grant_return});
  auto projection = account.try_project_traffic(at(scale)).value();
  check(projection.assess(mixed) == decision{status::grant_return});
  check(projection.try_spend(critical_read));
  check(projection.assess(mixed) ==
        (decision{status::refill, tick{2 * scale}}));

  check(account.try_assess(both.item, 0, at(2 * scale), ready) ==
        decision{status::grant_return});
  auto const release = account.try_prepare_grant_report(grant, true).value();
  check(account.try_settle_grant(release, at(2 * scale)) ==
        grants::settlement::applied);
  check(account.try_assess(both.item, 0, at(2 * scale), ready) ==
        (decision{status::refill, tick{3 * scale}}));
  check(account.try_commit(both.item, 0, at(3 * scale), ready).status ==
        status::committed);
  check(account.try_settle(both.item) == status::settled);
}

void malformed_and_bounds() {
  using enum grants::settlement;
  constexpr auto max = std::numeric_limits<quantity>::max();
  constexpr auto cap = max / scale;
  auto config = policy(cap, max);
  config.root.burst[1] = 4;
  config.classes[normal_index].burst[1] = 4;
  config.root.rate[1] = max;
  config.classes[normal_index].rate[1] = max;
  std::array cores{core_state{1}, core_state{1}};
  std::array<grants::slot, 2> backing{};
  ledger account;
  check(account.configure(config, {cap, 4, 0, 0}, 1, cores, {},
                          {backing, {}, amount(cap)}) ==
        std::unexpected(error::invalid_configuration));
  check(account
            .configure(config, {cap, 4, 0, 0}, 1, cores, {},
                       {backing, {1, 1, 0, 0}, {cap - 2, 3, 0, 0}})
            .has_value());
  check(account.try_issue_grant(0, normal, amount(max), at()) ==
        std::unexpected(error::overflow));
  check(account.try_issue_grant(0, normal, amount(cap - 1), at()) ==
        std::unexpected(error::grant_blocked));
  check(account.try_issue_grant(0, normal, {1, 4, 0, 0}, at()) ==
        std::unexpected(error::grant_blocked));
  auto grant =
      account.try_issue_grant(0, normal, {cap - 2, 3, 0, 0}, at()).value();
  check(account.try_issue_grant(1, normal, amount(1), at()) ==
        std::unexpected(error::grant_blocked));
  check(account.try_issue_grant(0, normal, amount(1), at()) ==
        std::unexpected(error::grant_busy));
  check(account.try_prepare_grant_report(grant, false) ==
        std::unexpected(error::no_report));
  operation item(account, {normal, {cap - 2, 3, 0, 0}, tick{1}});
  check(account.try_commit(item.item, 0, at(), {true, false, true}, grant)
            .status == status::lifetime);
  check(account.try_commit(item.item, 0, at(), {true, true, false}, grant)
            .status == status::ineligible);
  item.control.seal();
  check(account.try_commit(item.item, 0, at(), ready, grant).status ==
        status::sealed);
  check(account.try_commit(item.item, 0, at(1), ready, grant).status ==
        status::expired);
  operation valid(account, {normal, {cap - 2, 3, 0, 0}, {}});
  check(account.try_commit(valid.item, 0, at(), ready, grant).status ==
        status::committed);
  check(account.try_settle(valid.item) == status::settled);
  auto const report = account.try_prepare_grant_report(grant, true).value();
  check(report.unused == traffic{} && report.spent[0] == (cap - 2) * scale);
  auto bad = report;
  ++bad.sequence;
  check(account.try_settle_grant(bad, at()) == invalid);
  bad = report;
  bad.unused[1] = max;
  check(account.try_settle_grant(bad, at()) == invalid);
  ledger other;
  check(other.try_settle_grant(report, at()) == invalid);
  check(account.try_settle_grant(report, at(max)) == applied);
  check(account.try_settle_grant(report, at()) == duplicate);
  check(account.try_snapshot(at(max), 0)->root.balance ==
        traffic{2 * scale, scale, 0, 0});

  auto const fresh =
      account.try_issue_grant(0, normal, amount(1), at(max)).value();
  check(fresh != grant);
  check(account.try_settle_grant(report, at(max)) == invalid);
  check(account.try_prepare_grant_report(grant, true) ==
        std::unexpected(error::invalid_request));
  operation can_use_return(account, {normal, amount(2), {}});
  check(account.try_assess(can_use_return.item, 0, at(max), ready).status ==
        status::grant_return);
  check(account.try_settle_grant(
            account.try_prepare_grant_report(fresh, true).value(), at(max)) ==
        applied);
}

void reference_oracle() {
  // The model uses tiny integer units and exact-second timestamps, independent
  // of the ledger's fixed-point saturation and report storage.
  struct bucket {
    quantity balance;
    quantity outstanding{};
    quantity rate;
    quantity cap;
  };
  struct holder {
    std::optional<grants::token> grant;
    std::optional<grants::report> pending;
    std::optional<grants::report> last;
    quantity usable{};
    quantity spent{};
    quantity reported{};
  };
  auto conf = policy(19, 3);
  conf.classes[normal_index] = {amount(2), amount(11)};
  conf.classes[bulk_index] = {amount(1), amount(8)};
  bucket root{19, 0, 3, 19};
  std::array services{bucket{11, 0, 2, 11}, bucket{8, 0, 1, 8}};
  std::array holders{holder{}, holder{}};
  std::array cores{core_state{1}, core_state{1}};
  std::array<grants::slot, 2> backing{};
  ledger account;
  check(account
            .configure(conf, amount(11), 1, cores, {},
                       {backing, amount(1), amount(12)})
            .has_value());
  constexpr std::array classes{normal, bulk};
  quantity seed = 0x540a83b1;
  auto random = [&] {
    seed ^= seed << 13U;
    seed ^= seed >> 7U;
    seed ^= seed << 17U;
    return seed;
  };
  quantity now{};
  for (int step = 0; step != 4096; ++step) {
    auto const elapsed = random() % 3;
    now += elapsed;
    auto const time = at(now * scale);
    auto const i = random() % holders.size();
    auto &service = services[i];
    auto &holder = holders[i];
    auto const service_id = classes[i];
    auto const units = 1 + random() % 7;
    auto const refill = [elapsed](bucket &model) {
      model.balance = std::min(model.balance + elapsed * model.rate,
                               model.cap - model.outstanding);
    };
    refill(root);
    for (auto &model : services)
      refill(model);
    switch (random() % 7) {
    case 0:
      if (!holder.grant) {
        auto grant =
            account.try_issue_grant(i, service_id, amount(units), time);
        auto const room =
            std::min({root.balance == 0 ? 0 : root.balance - 1,
                      service.balance == 0 ? 0 : service.balance - 1,
                      12 - root.outstanding});
        auto const fits = units <= room;
        check(grant.has_value() == fits);
        if (fits) {
          root.balance -= units;
          service.balance -= units;
          root.outstanding += units;
          service.outstanding += units;
          holder = {
              .grant = *grant, .pending = {}, .last = {}, .usable = units};
        }
      }
      break;
    case 1:
    case 2: {
      auto const local = holder.grant &&
                         (!holder.pending || !holder.pending->release) &&
                         holder.usable >= units;
      operation work(account, {service_id, amount(units), {}});
      auto const result = account.try_commit(
          work.item, i, time, ready, local ? holder.grant : std::nullopt);
      auto const fits =
          local || units <= std::min(root.balance, service.balance);
      check((result.status == status::committed) == fits);
      if (fits) {
        check(account.try_settle(work.item) == status::settled);
        if (local) {
          holder.usable -= units;
          holder.spent += units;
        } else {
          root.balance -= units;
          service.balance -= units;
        }
      }
      break;
    }
    case 3:
    case 4:
      if (holder.grant && !holder.pending) {
        auto const release = random() % 2 == 0;
        auto const report =
            account.try_prepare_grant_report(*holder.grant, release);
        check(report.has_value() == (release || holder.spent != 0));
        if (report) {
          check(report->spent == amount(holder.spent * scale));
          check(report->unused == amount(release ? holder.usable * scale : 0));
          holder.pending = *report;
          holder.reported = holder.spent;
        }
      }
      break;
    case 5:
      if (holder.pending) {
        auto const returned = holder.pending->release ? holder.usable : 0;
        check(account.try_settle_grant(*holder.pending, time) ==
              grants::settlement::applied);
        for (auto *model : {&root, &service}) {
          model->outstanding -= holder.reported + returned;
          model->balance += returned;
        }
        holder.spent -= holder.reported;
        if (holder.pending->release)
          holder.grant.reset();
        holder.last = holder.pending;
        holder.pending.reset();
      }
      break;
    case 6:
      if (holder.last)
        check(account.try_settle_grant(*holder.last, time) ==
              grants::settlement::duplicate);
      break;
    default:
      std::abort();
    }
    auto const actual = account.try_snapshot(time, i).value();
    check(actual.root.balance == amount(root.balance * scale));
    check(actual.root.outstanding == amount(root.outstanding * scale));
    for (std::size_t j = 0; j != services.size(); ++j) {
      auto const &actual_class =
          actual.classes[static_cast<std::size_t>(classes[j])];
      check(actual_class.balance == amount(services[j].balance * scale));
      check(actual_class.outstanding ==
            amount(services[j].outstanding * scale));
    }
  }
  for (auto &holder : holders) {
    if (holder.pending)
      check(account.try_settle_grant(*holder.pending, at(now * scale)) ==
            grants::settlement::applied);
    if (holder.grant && (!holder.pending || !holder.pending->release))
      check(account.try_settle_grant(
                account.try_prepare_grant_report(*holder.grant, true).value(),
                at(now * scale)) == grants::settlement::applied);
  }
}

void concurrent_recall_and_report() {
  using enum grants::settlement;
  std::array cores{core_state{1}};
  std::array<grants::slot, 1> backing{};
  ledger account;
  check(account
            .configure(policy(2, 1), amount(2), 1, cores, {},
                       {backing, amount(1), amount(1)})
            .has_value());
  for (quantity iteration = 0; iteration != 64; ++iteration) {
    auto const time = at(iteration * scale);
    auto const grant =
        account.try_issue_grant(0, normal, amount(1), time).value();
    operation item(account, {normal, amount(1), {}});
    std::barrier start(2);
    decision spent{status::contended};
    std::thread worker([&] {
      start.arrive_and_wait();
      while (spent.status == status::contended) {
        spent = account.try_commit(item.item, 0, time, ready, grant);
        std::this_thread::yield();
      }
    });
    start.arrive_and_wait();
    while (true) {
      auto result = account.try_recall_grants();
      if (result)
        break;
      check(result.error() == error::contended);
      std::this_thread::yield();
    }
    worker.join();
    check(spent.status == status::committed ||
          spent.status == status::invalid_request);
    if (spent.status == status::committed)
      check(account.try_settle(item.item) == status::settled);
    auto const report = account.try_prepare_grant_report(grant, true).value();
    check(report.spent ==
          amount(spent.status == status::committed ? scale : 0));
    check(report.spent[0] + report.unused[0] == scale);
    auto apply = [&] {
      start.arrive_and_wait();
      for (auto result = account.try_settle_grant(report, time);;
           result = account.try_settle_grant(report, time)) {
        if (result != contended)
          return result;
        std::this_thread::yield();
      }
    };
    auto remote = invalid;
    std::thread reporter([&] { remote = apply(); });
    auto const here = apply();
    reporter.join();
    check((here == applied && remote == duplicate) ||
          (here == duplicate && remote == applied));
    auto const after = account.try_snapshot(time, 0).value();
    check(after.root.outstanding == traffic{});
    check(after.root == after.classes[normal_index]);
    check(after.root.balance == amount(2 * scale - report.spent[0]));
  }
}
} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  if (std::string_view{argv[1]} == "model") {
    core_permit_reduction();
    prepared_grant_projection();
    sparse_holder_projection();
    no_retroactive_refill();
    pending_shrink();
    paired_refill_window_during_recall();
    malformed_and_bounds();
    reference_oracle();
  } else {
    check(std::string_view{argv[1]} == "races");
    concurrent_recall_and_report();
  }
}

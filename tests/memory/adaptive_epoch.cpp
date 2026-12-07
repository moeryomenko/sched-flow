#include "../../src/memory/adaptive_epoch.hpp"

#include <array>
#include <cstdlib>
#include <sched-flow/hosted.hpp>
#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/sync_wait.hpp>
#include <thread>

namespace {
using namespace sched_flow::memory::detail;

void check(bool value) {
  if (!value)
    std::abort();
}

void test_epochs() {
  auto domain = std::make_shared<adaptive_credit_domain>(2, 12);
  auto const a = domain->attach(0).value();
  auto const b = domain->attach(1).value();
  adaptive_heap_credit first{domain, a};
  adaptive_heap_credit second{domain, b};
  std::array<adaptive_epoch_owner, 2> owners{{{a, 4, 12}, {b, 4, 12}}};
  adaptive_epoch_controller controller{domain, owners, {true, 12, 2, 0}, 2};

  std::array<adaptive_epoch_sample, 2> samples{};
  for (auto &sample : samples)
    sample.counters.emplace();

  auto epoch = [&](std::uint64_t topology, std::size_t budget, bool pressure) {
    for (auto &sample : samples) {
      if (sample.counters) {
        sample.counters->attempts += 4;
        sample.counters->misses += 4;
      }
    }

    check(controller.run(samples, topology, budget, pressure));
  };
  epoch(1, 12, false);

  check(domain->snapshot(a)->committed == 4);

  for (int i = 0; i < 10; ++i)
    epoch(1, 12, false);

  check(domain->snapshot(a)->committed == 6);
  check(domain->snapshot(b)->committed == 6);

  check(first.admit(1, 6) == 6);

  epoch(1, 12, true);

  check(controller.state() == adaptive_pressure::pressure);

  check(domain->debt() == 12);

  check(first.admit(1, 1) == 0);

  second.reconcile();

  check(domain->debt() == 6);

  first.reconcile();

  check(domain->debt() == 6);

  first.consume(6);
  first.reconcile();

  check(domain->debt() == 0);

  epoch(1, 12, false);

  check(controller.state() == adaptive_pressure::recovery);

  samples[1].counters.reset();

  epoch(1, 12, false);

  check(controller.state() == adaptive_pressure::recovery);

  samples[1].counters.emplace();

  epoch(2, 12, false);
  epoch(1, 12, false); // Stale topology must not advance recovery.
  epoch(2, 12, false);

  check(controller.state() == adaptive_pressure::recovery);

  epoch(2, 12, false);

  check(controller.state() == adaptive_pressure::normal);

  check(domain->snapshot(a)->committed >= 4);
}

#if defined(__linux__)
void test_profile() {
  using namespace sched_flow::memory;

  std::shared_ptr<scheduler_resource> retained;
  {
    adaptive_cache profile{{.workers = 1,
                            .budget = 128,
                            .minimum = 64,
                            .maximum = 128,
                            .shared = {65536, 0},
                            .statistics = adaptive_statistics::detailed}};
    retained = profile.shared_resource();
    auto worker = profile.workers().front();

    std::array<std::optional<std::uint64_t>, 1> cores{42};
    check(profile.set_worker_cores(cores));
    check(!profile.set_worker_cores({}));
    check(profile.usage().committed == 128);

    check(worker->bind());
    auto *p = worker->try_allocate(32, 16);
    check(p);

    auto *shared = retained->try_allocate(32, 16);
    check(shared && retained->origin(shared) == allocation_origin::slab);

    check(profile.usage().cached_or_reserved <= 128);
    profile.update(128, true);
    check(profile.usage().committed == 0 && profile.usage().debt == 0);
    auto const live = profile.usage().metrics;

    check(live.allocations == 2 && live.requested_live == 64 &&
          live.usable_live == 64 && live.mapped > 0 && live.refills == 2);

    worker->deallocate(p, 32, 16);
    worker->retire();

    retained->deallocate(shared, 32, 16);

    profile.update(128, true);
    auto const freed = profile.usage().metrics;

    check(freed.deallocations == 2 && freed.requested_live == 0 &&
          freed.usable_live == 0);
  }

  auto *p = retained->try_allocate(32, 16);
  check(p);
  retained->deallocate(p, 32, 16);
}

void test_disabled_statistics() {
  using namespace sched_flow::memory;

  adaptive_cache_options options;

  options.statistics = adaptive_statistics::disabled;

  adaptive_cache profile{options};
  auto const shared = profile.shared_resource();
  auto *p = shared->try_allocate(32, 16);
  check(p && profile.usage().cached_or_reserved > 0);
  auto const metrics = profile.usage().metrics;

  check(metrics.allocations == 0 && metrics.mapped == 0);

  shared->deallocate(p, 32, 16);
}

void test_hosted_service() {
  using namespace sched_flow::memory;

  namespace ex = sched_flow::execution;

  using clock = std::chrono::steady_clock;

  using namespace std::chrono_literals;

  adaptive_cache_options options;

  options.workers = 1;
  options.budget = 128;
  options.minimum = 64;
  options.maximum = 128;
  options.interval = 1ms;

  adaptive_cache profile{options};
  profile.update(128, true);
  check(profile.usage().committed == 0);
  profile.update(128, false);
  ex::fixed_thread_pool pool{1, 16, ex::fixed_pool_placement::portable,
                             profile.workers()};

  auto const deadline = clock::now() + 5s;
  while (profile.usage().committed == 0 && clock::now() < deadline) {
    try {
      check(
          sched_flow::this_thread::sync_wait(ex::schedule(pool.get_scheduler()))
              .has_value());
    } catch (ex::fixed_pool_error error) {
      check(error == ex::fixed_pool_error::busy);

      std::this_thread::yield();
    }
  }

  check(profile.usage().committed == 128);
}
#endif
} // namespace

int main() {
  test_epochs();
#if defined(__linux__)
  test_profile();

  test_disabled_statistics();

  test_hosted_service();
#endif
}

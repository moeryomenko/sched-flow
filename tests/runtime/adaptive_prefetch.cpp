#include "policy/prefetch.hpp"

#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <string_view>

namespace sf = sched_flow;
using sf::runtime_detail::prefetch_controller;
using namespace std::chrono_literals;
using reason = sf::runtime_prefetch_reason;

namespace {
void check(bool good,
           std::source_location where = std::source_location::current()) {
  if (!good) {
    std::fprintf(stderr, "%s:%u adaptive prefetch assertion failed\n",
                 where.file_name(), where.line());
    std::abort();
  }
}

struct fixture {
  sf::runtime_prefetch_config config{.window = 10ms,
                                     .dwell = 25ms,
                                     .trial_limit = 50ms,
                                     .service_regression = 20us,
                                     .service_improvement = 10us,
                                     .queue_growth = 20us,
                                     .minimum_samples = 3};
  std::chrono::steady_clock::time_point now{};
  prefetch_controller control{config, now};
  sf::runtime_offer_metrics offers;

  struct timings {
    std::chrono::nanoseconds service;
    std::chrono::nanoseconds queue;
  };
  void samples(timings typical) {
    for (auto sample :
         {typical.service, typical.service, typical.service + 1ms})
      control.record(
          {control.epoch(), now, now + 2ms, now + 2ms, sample, typical.queue});
  }
  void advance(std::chrono::nanoseconds elapsed) {
    now += elapsed;
    control.advance(now, offers);
  }
  void window(timings typical) {
    samples(typical);
    advance(10ms);
  }

  auto status() const -> sf::runtime_prefetch_status {
    const auto sample = control.snapshot();
    if (!sample)
      std::abort();
    return *sample;
  }
};

void queue_only() {
  fixture test;
  test.window({30us, 10us});
  test.window({30us, 120us});
  test.window({30us, 120us});
  test.window({30us, 200us});
  auto const result = test.status();
  check(!result.demand_only && result.changes == 0);
  check(result.last_decision == reason::service_stable);
  check(result.service_median == 30us && result.queue_median == 200us);
}

void changed_service() {
  fixture test;
  test.window({30us, 10us});
  test.window({50us, 10us});
  check(!test.control.demand_only());
  test.window({49us, 10us});
  check(!test.control.demand_only()); // The first increase was transient.
  test.window({60us, 10us});
  check(!test.control.demand_only());
  test.window({60us, 10us});
  check(test.control.demand_only());
  auto result = test.status();
  check(result.trial && result.last_change == reason::service_regressed);
  test.window({58us, 10us});
  test.window({58us, 10us});
  check(test.control.demand_only()); // Evidence cannot shorten the dwell.
  test.window({58us, 10us});
  result = test.status();
  check(!result.demand_only && result.changes == 2);
  check(result.last_change == reason::insufficient_improvement);
  test.advance(30ms);
  test.window({60us, 10us});
  check(!test.control.demand_only()); // Rearm only after healthy service.
  test.window({30us, 10us});
  test.window({60us, 10us});
  test.window({60us, 10us});
  check(test.control.demand_only());
  test.advance(20ms);
  test.window({40us, 10us});
  result = test.status();
  check(result.demand_only && !result.trial);
  check(result.last_decision == reason::service_improved);
  ++test.offers.expired;
  test.window({40us, 10us});
  check(!test.control.demand_only());
  check(test.status().last_change == reason::expirations_increased);
}

void inconclusive_trial() {
  fixture test;
  test.window({30us, 10us});
  test.window({60us, 10us});
  test.window({60us, 10us});
  check(test.control.demand_only());
  auto const old_epoch = test.control.epoch() - 1;
  for (int i = 0; i != 3; ++i)
    test.control.record({old_epoch, test.now, test.now, test.now, 1us, 1us});
  test.advance(10ms);
  check(test.status().samples == 0 && test.control.demand_only());
  test.advance(30ms);
  check(test.control.demand_only());
  test.advance(10ms);
  auto const result = test.status();
  check(!result.demand_only && !result.service_median);
  check(result.last_change == reason::insufficient_samples);
}

void guard_regression() {
  for (auto guard : {reason::queue_regressed, reason::unfinished_age_regressed,
                     reason::rejections_increased}) {
    fixture test;
    test.window({30us, 10us});
    test.window({60us, 10us});
    test.window({60us, 10us});
    check(test.control.demand_only());
    if (guard == reason::unfinished_age_regressed)
      test.offers.unfinished = sf::runtime_unfinished_offer{7, 100us};
    else if (guard == reason::rejections_increased)
      ++test.offers.rejected;
    test.advance(20ms);
    test.window({20us, guard == reason::queue_regressed ? 100us : 10us});
    check(!test.control.demand_only());
    check(test.status().last_change == guard);
  }
}

void window_boundaries() {
  fixture test;
  test.samples({30us, 10us});
  test.advance(10ms - 1ns);
  check(test.status().windows == 0);
  test.advance(1ns);
  check(test.status().windows == 1 && test.status().samples == 3);
  test.window({60us, 10us});
  test.samples({60us, 10us});
  test.control.record_deadline(test.now, true);
  test.advance(30ms);
  check(test.status().windows == 5 && test.status().samples == 0 &&
        test.status().deadline_eligible == 0 && !test.control.demand_only());

  // Finishing at the exact boundary or consuming later cannot refresh the
  // old window's evidence, even when the policy generation did not change.
  const auto epoch = test.control.epoch();
  for (int i = 0; i != 3; ++i) {
    test.control.record(
        {epoch, test.now - 1ns, test.now, test.now, 60us, 10us});
    test.control.record(
        {epoch, test.now, test.now + 1ns, test.now + 10ms, 60us, 10us});
  }
  test.control.record_deadline(test.now + 10ms, true);
  test.advance(10ms);
  check(test.status().samples == 0 && test.status().deadline_eligible == 0);
  test.window({60us, 10us});
  check(test.status().last_decision == reason::awaiting_confirmation);
  test.window({60us, 10us});
  check(test.control.demand_only());
  test.samples({10us, 10us});
  test.advance(30ms);
  check(test.control.demand_only() && test.status().trial &&
        test.status().samples == 0);
  test.window({10us, 10us});
  check(test.status().last_decision == reason::service_improved);
}

void deadline_rates() {
  fixture test;
  test.window({30us, 10us});
  test.window({60us, 10us});
  test.control.record_deadline(test.now, false);
  test.control.record_deadline(test.now, true);
  test.window({60us, 10us});
  check(test.status().deadline_misses == 1 &&
        test.status().deadline_eligible == 2 && test.status().trial);
  test.advance(20ms);
  check(test.status().deadline_eligible == 0 && test.status().trial);
  for (int i = 0; i != 4; ++i)
    test.control.record_deadline(test.now, i == 0);
  test.window({30us, 10us});
  check(test.status().deadline_misses == 1 &&
        test.status().deadline_eligible == 4 && test.status().demand_only &&
        !test.status().trial);
  test.control.record_deadline(test.now, true);
  test.window({30us, 10us});
  check(test.status().deadline_misses == 1 &&
        test.status().deadline_eligible == 1 && !test.status().demand_only &&
        test.status().last_change == reason::deadline_rate_increased);

  fixture unknown;
  unknown.window({30us, 10us});
  unknown.window({60us, 10us});
  unknown.window({60us, 10us});
  unknown.advance(20ms);
  unknown.control.record_deadline(unknown.now, true);
  unknown.window({30us, 10us});
  check(unknown.status().last_change ==
        reason::deadline_miss_without_reference);
}
} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  const std::string_view scenario{argv[1]};
  if (scenario == "backlog")
    queue_only();
  else if (scenario == "service")
    changed_service();
  else if (scenario == "inconclusive")
    inconclusive_trial();
  else if (scenario == "guard-regression")
    guard_regression();
  else if (scenario == "boundaries")
    window_boundaries();
  else if (scenario == "deadline-rates")
    deadline_rates();
  else
    check(false);
}

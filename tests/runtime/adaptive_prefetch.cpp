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
  void window(timings typical, std::chrono::milliseconds elapsed = 10ms) {
    for (auto sample :
         {typical.service, typical.service, typical.service + 1ms})
      control.record(control.epoch(), sample, typical.queue);
    now += elapsed;
    control.advance(now, offers);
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
  test.window({60us, 10us}, 30ms);
  test.window({60us, 10us});
  check(!test.control.demand_only()); // Rearm only after healthy service.
  test.window({30us, 10us});
  test.window({60us, 10us});
  test.window({60us, 10us});
  check(test.control.demand_only());
  test.window({40us, 10us}, 30ms);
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
    test.control.record(old_epoch, 1us, 1us);
  test.now += 50ms;
  test.control.advance(test.now, test.offers);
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
    test.window({20us, guard == reason::queue_regressed ? 100us : 10us}, 30ms);
    check(!test.control.demand_only());
    check(test.status().last_change == guard);
  }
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
  else
    check(false);
}

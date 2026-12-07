#include <array>
#include <sched-flow/memory/cache_budget.hpp>
#include <stdexcept>

using namespace sched_flow::memory;
int main() {
  const std::array slots{cache_budget_slot{8, 4, 10},
                         cache_budget_slot{8, 4, 10}};
  cache_budget_domain normal(10, slots);
  cache_budget_domain zero(0, slots);
  cache_budget_domain empty(0, {});
  try {
    const std::array bad{cache_budget_slot{0, 3, 2}};
    cache_budget_domain invalid(10, bad);
    return 1;
  } catch (const std::invalid_argument &) {
  }
  try {
    const std::array bad{cache_budget_slot{3, 0, 2}};
    cache_budget_domain invalid(10, bad);
    return 2;
  } catch (const std::invalid_argument &) {
  }
  return 0;
}

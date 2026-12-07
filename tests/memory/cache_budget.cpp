#include <array>
#include <sched-flow/memory/cache_budget.hpp>
#include <span>
#include <stdexcept>

using namespace sched_flow::memory;
namespace {

bool rejects(cache_budget_slot slot) {
  try {
    cache_budget_domain invalid(10, std::span{&slot, 1});
  } catch (std::invalid_argument const &) {
    return true;
  }

  return false;
}

} // namespace

int main() {
  const std::array slots{cache_budget_slot{8, 4, 10},
                         cache_budget_slot{8, 4, 10}};
  cache_budget_domain normal(10, slots);
  cache_budget_domain zero(0, slots);

  cache_budget_domain empty(0, {});

  return rejects({0, 3, 2}) && rejects({3, 0, 2}) ? 0 : 1;
}

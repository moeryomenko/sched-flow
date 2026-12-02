#include <sched-flow/runtime.hpp>

#include <cstdlib>
#include <type_traits>

namespace sf = sched_flow;

int main() {
  static_assert(noexcept(std::declval<sf::runtime &>().try_submit(
      sf::flow::description{}, {}, {}, {})));
  static_assert(noexcept(sf::make_runtime(sf::runtime_config{})));
  static_assert(sf::execution::scheduler<sf::cpu::task_scheduler>);
  static_assert(sf::execution::scheduler<sf::cpu::vector_scheduler>);
  static_assert(sf::execution::scheduler<sf::io::scheduler>);
  const auto invalid = sf::runtime_requirements({});
  if (invalid || invalid.error().field != sf::runtime_field::agent_mode)
    std::abort();
}

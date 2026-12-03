#include <sched-flow/runtime.hpp>

#include <cstdlib>
#include <type_traits>

namespace sf = sched_flow;

int main() {
  static_assert(noexcept(std::declval<sf::runtime &>().try_submit(
      sf::flow::description{}, {}, {}, {})));
  static_assert(noexcept(sf::make_runtime(sf::runtime_config{})));
  static_assert(
      noexcept(std::declval<sf::runtime const &>().shutdown_status()));
  static_assert(sf::execution::scheduler<sf::cpu::task_scheduler>);
  static_assert(sf::execution::scheduler<sf::cpu::vector_scheduler>);
  static_assert(sf::execution::scheduler<sf::io::scheduler>);
  const auto invalid = sf::runtime_requirements({});
  if (invalid || invalid.error().field != sf::runtime_field::agent_mode)
    std::abort();
  using namespace std::chrono_literals;
  sf::runtime_config config{.agent_mode = sf::runtime_agent_mode::caller_driven,
                            .cpu = 0,
                            .adaptive_prefetch = sf::runtime_prefetch_config{
                                2ms, 4ms, 5ms, 1us, 1us, 1us, 3}};
  const auto invalid_policy = sf::runtime_requirements(config);
  if (invalid_policy ||
      invalid_policy.error().field != sf::runtime_field::adaptive_prefetch)
    std::abort();
  config.adaptive_prefetch->trial_limit = 6ms;
  if (!sf::runtime_requirements(config))
    std::abort();
  config.kernel_release = "example release";
  auto mismatch = sf::runtime_requirements(config);
  if (mismatch || mismatch.error().field != sf::runtime_field::provider)
    std::abort();
  config.kernel_build = "example build";
  if (!sf::runtime_requirements(config))
    std::abort();
  config.development_probe = true;
  mismatch = sf::runtime_requirements(config);
  if (mismatch || mismatch.error().field != sf::runtime_field::provider)
    std::abort();
}

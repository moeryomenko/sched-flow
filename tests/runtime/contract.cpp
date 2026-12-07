#include "development_smt.hpp"

#include <sched-flow/runtime.hpp>

#include <array>
#include <cstdlib>
#include <limits>
#include <sched.h>
#include <type_traits>

namespace sf = sched_flow;
namespace dev = sf::runtime_detail;

int main() {
  static_assert(noexcept(std::declval<sf::runtime &>().try_submit(
      sf::flow::description{}, {}, {}, {})));

  static_assert(noexcept(sf::make_runtime(sf::runtime_config{})));

  constexpr auto make_observing = &sf::make_runtime;

  constexpr auto requirements_observing = &sf::runtime_requirements;

  static_assert(
      noexcept(std::declval<sf::runtime const &>().shutdown_status()));

  static_assert(sf::execution::scheduler<sf::cpu::task_scheduler>);

  static_assert(sf::execution::scheduler<sf::cpu::vector_scheduler>);

  static_assert(sf::execution::scheduler<sf::io::scheduler>);

  const auto invalid = requirements_observing({});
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

  auto resource = std::make_shared<sf::memory::worker_resource>();
  std::array resources{resource};
  config.worker_resources = resources;

  const auto caller_resources = sf::runtime_requirements(config);
  if (caller_resources ||
      caller_resources.error().field != sf::runtime_field::worker_resources)
    std::abort();

  config.worker_resources = {};

  const sf::runtime_fixed_cpu_profile fixed{.rate = {1, 1, 1, 1},
                                            .burst = {514, 257, 64, 64}};

  const auto layout = sf::runtime_requirements_fixed_cpu(config, fixed);
  if (!layout || layout->bytes != requirements_observing(config)->bytes)
    std::abort();

  const auto unbound = make_observing(config);
  if (unbound || unbound.error().field != sf::runtime_field::control)
    std::abort();

  for (auto profile : {
           sf::runtime_fixed_cpu_profile{{1, 1, 0, 1}, fixed.burst},
           sf::runtime_fixed_cpu_profile{fixed.rate, {514, 257, 64, 63}},
           sf::runtime_fixed_cpu_profile{
               fixed.rate,
               {std::numeric_limits<std::uint64_t>::max(), 257, 64, 64}},
       }) {
    const auto plan = sf::runtime_requirements_fixed_cpu(config, profile);

    const auto owner = sf::make_runtime_fixed_cpu(config, profile);
    if (plan || owner || plan.error().field != sf::runtime_field::cpu ||
        owner.error().field != sf::runtime_field::cpu ||
        plan.error().cause !=
            sf::initialization_failure::invalid_configuration ||
        owner.error().cause != plan.error().cause)
      std::abort();
  }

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

  sf::runtime_config smt{.agent_mode = sf::runtime_agent_mode::runtime_owned,
                         .cpu = 0,
                         .authorized_threads = 4,
                         .development_probe = true};
  if (sf::runtime_requirements(smt) ||
      dev::development_smt_requirements(smt, {0, 1}) ||
      dev::development_smt_requirements(smt, {1, 0}) ||
      dev::development_smt_requirements(smt, {1, 3}) ||
      dev::development_smt_requirements(smt, {-1, 1}))
    std::abort();

  auto ordinary_config = smt;

  ordinary_config.authorized_threads = 3;
  ordinary_config.worker_resources = resources;

  if (!sf::runtime_requirements(ordinary_config))
    std::abort();

  resources[0].reset();

  if (sf::runtime_requirements(ordinary_config))
    std::abort();

  ordinary_config.worker_resources = {};

  const auto ordinary = sf::runtime_requirements(ordinary_config);
  if (!ordinary)
    std::abort();
  for (int peer = 1; peer != CPU_SETSIZE; ++peer) {
    if (const auto one = dev::development_smt_requirements(smt, {peer, 1})) {
      const auto two = dev::development_smt_requirements(smt, {peer, 2});
      if (!two || one->bytes != two->bytes || one->bytes <= ordinary->bytes ||
          one->threads != 4)
        std::abort();

      break;
    }
  }
  cpu_set_t allowed{};
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    std::abort();
  for (int primary = 0; primary != CPU_SETSIZE; ++primary) {
    if (!CPU_ISSET(primary, &allowed))
      continue;
    const std::array one_cpu{primary};
    sf::runtime_config topology{
        .agent_mode = sf::runtime_agent_mode::runtime_owned,
        .cpu = primary,
        .authorized_threads = 3,
        .cpu_policy = sf::runtime_cpu_policy::one_worker_per_core,
        .allowed_worker_cpus = one_cpu};

    const auto single = sf::runtime_requirements(topology);
    if (!single &&
        single.error().cause == sf::initialization_failure::unsupported)
      break;
    if (!single || single->threads != 3 || single->eligible_worker_cpus != 1 ||
        single->worker_cache_groups != 1)
      std::abort();

    topology.cpu_policy = sf::runtime_cpu_policy::one_worker_per_logical_cpu;

    if (!sf::runtime_requirements_fixed_cpu(topology, fixed))
      std::abort();
    topology.io_cpu = CPU_SETSIZE;
    auto io_rejected = sf::runtime_requirements(topology);
    if (io_rejected ||
        io_rejected.error().field != sf::runtime_field::native_io)
      std::abort();

    topology.io_cpu.reset();

    topology.retirement_cpu = -1;

    auto retirement_rejected = sf::runtime_requirements(topology);
    if (retirement_rejected ||
        retirement_rejected.error().field != sf::runtime_field::retirement)
      std::abort();

    topology.retirement_cpu.reset();

    const std::array repeated{primary, primary};
    topology.allowed_worker_cpus = repeated;

    if (sf::runtime_requirements(topology))
      std::abort();
    const std::array invalid_cpus{primary, CPU_SETSIZE};
    topology.allowed_worker_cpus = invalid_cpus;

    if (sf::runtime_requirements(topology))
      std::abort();
    for (int denied = 0; denied != CPU_SETSIZE; ++denied) {
      if (CPU_ISSET(denied, &allowed))
        continue;
      const std::array outside_affinity{primary, denied};
      topology.allowed_worker_cpus = outside_affinity;

      const auto rejected = sf::runtime_requirements(topology);
      if (rejected || rejected.error().field != sf::runtime_field::cpu)
        std::abort();

      break;
    }
    topology.allowed_worker_cpus = one_cpu;
    topology.agent_mode = sf::runtime_agent_mode::caller_driven;
    topology.authorized_threads = 0;

    if (sf::runtime_requirements(topology))
      std::abort();

    break;
  }
}

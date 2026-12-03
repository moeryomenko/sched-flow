#pragma once

#include <sched-flow/runtime.hpp>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <sched.h>
#include <source_location>

namespace provider_test {
namespace sf = sched_flow;
namespace fl = sf::flow;
using namespace std::chrono_literals;

inline void
check(bool value,
      std::source_location where = std::source_location::current()) {
  if (!value) {
    std::fprintf(stderr, "%s:%u: check failed\n", where.file_name(),
                 where.line());
    std::abort();
  }
}

template <class T, class Error>
void check_error(std::expected<T, Error> const &result, Error error,
                 std::source_location where = std::source_location::current()) {
  check(!result && result.error() == error, where);
}

inline constexpr std::array nodes{fl::node{{fl::domain::cpu, 0, 0}, {}}};
inline constexpr fl::description plan{nodes, {}, {}, {}};
inline constexpr std::array lanes{sf::runtime_lane::io, sf::runtime_lane::cpu,
                                  sf::runtime_lane::retirement};

struct completion {
  sf::provider_control &control;
  unsigned deliveries{};
  fl::outcome outcome{};

  auto receiver() noexcept -> sf::runtime_flow_completion {
    return {this, +[](void *context, sf::runtime_flow_result result) noexcept {
              auto &self = *static_cast<completion *>(context);
              check(++self.deliveries == 1);
              check(result.nodes.size() == 1 && result.future.empty() &&
                    result.file_close_errors.empty());
              self.outcome = result.nodes.front().outcome;
              check(self.control.try_close() == sf::provider_close::busy);
            }};
  }

  void drive(sf::runtime &runtime) {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (deliveries == 0) {
      for (const auto lane : lanes)
        check(runtime.drive(lane, 1) != sf::runtime_progress::wrong_agent);
      check(std::chrono::steady_clock::now() < deadline);
    }
  }
};

template <class Test> void with_runtime(Test test) {
  const int cpu = ::sched_getcpu();
  check(cpu >= 0);
  cpu_set_t allowed{};
  CPU_SET(cpu, &allowed);
  check(::sched_setaffinity(0, sizeof(allowed), &allowed) == 0);
  sf::runtime_control control;
  sf::memory::root_account root;
  sf::memory::reclamation_domain reclamation;
  check(root.configure(64, 64, 1).has_value());
  check(reclamation.start({64, 1}).has_value());
  sf::runtime_config config{.agent_mode = sf::runtime_agent_mode::caller_driven,
                            .cpu = cpu,
                            .storage = {&root, &reclamation},
                            .control = &control};
  const auto layout = sf::runtime_requirements(config);
  check(layout.has_value());
  void *backing{};
  check(::posix_memalign(&backing, layout->alignment, layout->bytes) == 0);
  config.backing = {static_cast<std::byte *>(backing), layout->bytes};
  {
    auto owner = sf::make_runtime(config);
    if (!owner) {
      const auto error = owner.error();
      std::fprintf(stderr,
                   "runtime startup: cause=%u field=%u status=%d "
                   "stage=%d\n",
                   static_cast<unsigned>(error.cause),
                   static_cast<unsigned>(error.field), error.native_status,
                   error.provider_stage);
    }
    check(owner.has_value());
    auto &runtime = **owner;
    test(runtime);

    runtime.request_shutdown(sf::shutdown_mode::drain);
    std::array<bool, lanes.size()> retired{};
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!retired[0] || !retired[1] || !retired[2]) {
      for (std::size_t i = 0; i != lanes.size(); ++i)
        if (!retired[i])
          retired[i] =
              runtime.drive(lanes[i], 4) == sf::runtime_progress::retired;
      check(std::chrono::steady_clock::now() < deadline);
    }
    check(runtime.join() == sf::runtime_join::joined);
  }
  std::free(backing);
  check(reclamation.finish().has_value());
}
} // namespace provider_test

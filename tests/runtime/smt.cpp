#include "state.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <sched.h>
#include <string_view>
#include <thread>

namespace sf = sched_flow;
namespace dev = sf::runtime_detail;
namespace workers = sf::cpu::workers;
using namespace std::chrono_literals;

namespace {
unsigned create_calls{};
unsigned join_calls{};
bool fail_second_create{};
std::array<pthread_t, 2> control_agents{};
} // namespace

int actual_pthread_create(pthread_t *, pthread_attr_t const *,
                          void *(*)(void *),
                          void *) asm("__real_pthread_create");
int wrapped_pthread_create(pthread_t *, pthread_attr_t const *,
                           void *(*)(void *),
                           void *) asm("__wrap_pthread_create");
int wrapped_pthread_create(pthread_t *thread, pthread_attr_t const *attr,
                           void *(*entry)(void *), void *context) {
  ++create_calls;
  if (fail_second_create && create_calls == 2)
    return EAGAIN;
  const auto status = actual_pthread_create(thread, attr, entry, context);
  if (!status && create_calls >= 3 && create_calls <= 4)
    control_agents[create_calls - 3] = *thread;

  return status;
}

int actual_pthread_join(pthread_t, void **) asm("__real_pthread_join");
int wrapped_pthread_join(pthread_t, void **) asm("__wrap_pthread_join");
int wrapped_pthread_join(pthread_t thread, void **result) {
  ++join_calls;
  return actual_pthread_join(thread, result);
}

namespace {
void require(bool condition) {
  if (!condition)
    std::abort();
}

int owner_results() {
  namespace native = sf::io::uring;

  std::atomic<bool> cpu_done{};

  std::atomic<unsigned> vector_result{};
  dev::turn work{cpu_done, vector_result};
  require(work.pending()); // Caller-driven turns never wait.
  work.may_wait = true;

  require(!work.pending() && !work.deadline()); // Notification-only wait.
  work.wait_until = native::clock::now();

  require(!work.pending());

  native::ring_owner ring{{.entries = 8, .commands = 1, .budgets = {}}};
  const auto started = ring.start_development_probe();
  if (!started) {
    const auto error = started.error().native_error;
    require(error == EPERM || error == EACCES || error == ENOSYS ||
            error == EOPNOTSUPP);
    return 77;
  }
  for (bool task : {true, false}) {
    // The managed scan happened before the producer published its result.
    // An expired wait makes an unintended park decision observable.
    const auto wakes = ring.wake_events();

    require(!work.pending());

    std::jthread producer{[&] {
      if (task)
        cpu_done.store(true, std::memory_order_release);
      else
        vector_result.store(2, std::memory_order_release);

      require(ring.notify());
    }};
    producer.join();

    for (unsigned i = 0; i != 256 && ring.wake_events() == wakes; ++i)
      require(ring.run_one(work) == native::turn_result::active);

    require(ring.wake_events() > wakes);
    require(ring.run_one(work) == native::turn_result::active);

    cpu_done.store(false, std::memory_order_relaxed);
    vector_result.store(0, std::memory_order_relaxed);

    require(!work.pending());
    require(ring.run_one(work) == native::turn_result::deadline);
  }

  auto closing = ring.try_close();
  for (unsigned i = 0;
       i != 256 && closing == native::close_result::native_pending; ++i)
    closing = ring.try_close();

  require(closing == native::close_result::closed && !ring.notify());

  return 0;
}

void wait_for(auto predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!predicate()) {
    require(std::chrono::steady_clock::now() < deadline);

    std::this_thread::yield();
  }
}

struct work {
  std::atomic<int> cpu{-1};
  std::atomic<bool> release{};
  std::atomic<bool> completed{};

  bool started() const noexcept { return cpu.load() >= 0; }

  void publish(sf::runtime_control &control) noexcept {
    const workers::work item{
        {sf::cpu::admission::service_class::normal, {}, {}},
        workers::placement::vector,
        this,
        +[](void *context) noexcept {
          auto &self = *static_cast<work *>(context);

          const auto cpu = ::sched_getcpu();
          require(cpu >= 0);
          self.cpu.store(cpu);
          self.release.wait(false);
        },
        +[](void *context, workers::outcome outcome) noexcept {
          require(outcome == workers::outcome::value);

          static_cast<work *>(context)->completed.store(true);
        }};
    wait_for([&] {
      const auto status = dev::state::publish_pool(&control, item);
      require(status == workers::publication::accepted ||
              status == workers::publication::busy);

      return status == workers::publication::accepted;
    });
  }

  void resume() noexcept {
    release.store(true);
    release.notify_one();
  }
};

auto run_sibling_trial(sf::runtime_config config,
                       dev::development_smt_config trial,
                       bool production = false, bool distinct = false) -> int {
  const std::array cpus{config.cpu, trial.sibling_cpu};

  if (production) {
    config.development_probe = false;
    config.cpu_policy =
        distinct ? sf::runtime_cpu_policy::one_worker_per_core
                 : sf::runtime_cpu_policy::one_worker_per_logical_cpu;
    config.allowed_worker_cpus = cpus;
    config.io_cpu = trial.sibling_cpu;
    config.retirement_cpu = config.cpu;
  }
  if (production && !distinct) {
    auto per_core = config;

    per_core.cpu_policy = sf::runtime_cpu_policy::one_worker_per_core;
    --per_core.authorized_threads;

    const auto one = sf::runtime_requirements(per_core);
    require(one && one->threads == 3);

    --per_core.authorized_threads;

    require(!sf::runtime_requirements(per_core));
  }

  std::array resources{std::make_shared<sf::memory::worker_resource>(),
                       std::make_shared<sf::memory::worker_resource>()};
  config.worker_resources = resources;
  auto duplicate = resources;
  duplicate[1] = duplicate[0];

  auto invalid_resources = config;

  invalid_resources.worker_resources = duplicate;

  require(!(production
                ? sf::runtime_requirements(invalid_resources)
                : dev::development_smt_requirements(invalid_resources, trial)));
  const auto make = [&] {
    return production ? sf::make_runtime(config)
                      : dev::make_development_smt_runtime(config, trial);
  };

  sf::memory::root_account root;

  sf::memory::reclamation_domain reclamation;

  sf::runtime_control control;

  require(root.configure(4096, 64, 1).has_value());

  require(reclamation.start({4096, 1}).has_value());

  const auto layout = production
                          ? sf::runtime_requirements(config)
                          : dev::development_smt_requirements(config, trial);

  require(layout.has_value());
  if (production)
    require(
        layout->eligible_worker_cpus == 2 && layout->worker_cache_groups >= 1 &&
        layout->worker_cache_groups <= 2 && layout->io_cpu == config.io_cpu &&
        layout->retirement_cpu == config.retirement_cpu);

  void *bytes{};
  require(::posix_memalign(&bytes, layout->alignment, layout->bytes) == 0);
  const std::unique_ptr<void, decltype([](void *p) { std::free(p); })> memory{
      bytes};
  config.backing = {static_cast<std::byte *>(bytes), layout->bytes};
  config.storage = {&root, &reclamation};
  config.control = &control;

  // Refuse the sibling's create call and verify that the primary is joined.
  create_calls = 0;
  join_calls = 0;
  fail_second_create = true;

  auto failed_sibling = make();

  fail_second_create = false;

  require(!failed_sibling && control.idle() && join_calls == 1);
  if (failed_sibling.error().cause == sf::initialization_failure::unsupported &&
      failed_sibling.error().field == sf::runtime_field::cpu) {
    require(create_calls == 1 && reclamation.finish().has_value());

    std::puts("Primary SMT worker does not support the required vector domain");

    return 77;
  }
  require(create_calls == 2 && failed_sibling.error().native_status == EAGAIN &&
          failed_sibling.error().field == sf::runtime_field::cpu);

  // A checkpoint after both CPU threads have started exercises their common
  // rollback before publishing the runtime and without requiring a ring.
  create_calls = 0;
  join_calls = 0;
  config.checkpoint = +[](void *, sf::runtime_startup_step step) noexcept {
    return step == sf::runtime_startup_step::start_retirement ? EAGAIN : 0;
  };
  auto unwound = make();

  require(!unwound && control.idle());
  if (unwound.error().cause == sf::initialization_failure::unsupported &&
      unwound.error().field == sf::runtime_field::cpu) {
    require(create_calls == 2 && join_calls == 2 &&
            reclamation.finish().has_value());

    std::puts("Sibling SMT worker does not support the required vector domain");

    return 77;
  }
  require(create_calls == 3 && join_calls == 3 &&
          unwound.error().native_status == EAGAIN &&
          unwound.error().field == sf::runtime_field::retirement);
  config.checkpoint = nullptr;

  {
    create_calls = 0;
    control_agents = {};

    auto owner = make();
    if (!owner) {
      const auto error = owner.error();

      require(control.idle());

      require(reclamation.finish().has_value());
      if (error.field == sf::runtime_field::native_io &&
          (error.cause == sf::initialization_failure::unsupported ||
           error.native_status == EPERM || error.native_status == EACCES ||
           error.native_status == ENOSYS ||
           error.native_status == EOPNOTSUPP)) {
        std::puts("SMT development provider is unavailable");
        return 77;
      }
      std::abort();
    }

    for (auto const &resource : resources)
      require(!resource->bind());

    if (production) {
      for (std::size_t index = 0; index != cpus.size(); ++index) {
        cpu_set_t effective{};
        require(::pthread_getaffinity_np(control_agents[index],
                                         sizeof(effective), &effective) == 0 &&
                CPU_COUNT(&effective) == 1 &&
                CPU_ISSET(cpus[index], &effective));
      }
    }
    work first;

    work second;

    first.publish(control);
    wait_for([&] { return first.started(); });

    second.publish(control);
    if (trial.permits == 2)
      wait_for([&] { return second.started(); });

    const auto sample = dev::observe_development_smt(*owner);
    if (production) {
      require(!sample);
    } else {
      require(sample && sample->primary_cpu == config.cpu &&
              sample->sibling_cpu == trial.sibling_cpu &&
              sample->active_permits == trial.permits &&
              sample->permit_limit == trial.permits);
    }

    (*owner)->request_shutdown(sf::shutdown_mode::drain);
    require(!(*owner)->shutdown_status().execution_quiescent);

    if (trial.permits == 1)
      require(!second.started());

    first.resume();

    wait_for([&] { return second.started(); });

    require(first.cpu == config.cpu || first.cpu == trial.sibling_cpu);

    require(second.cpu == config.cpu || second.cpu == trial.sibling_cpu);
    if (trial.permits == 2)
      require(first.cpu != second.cpu);

    second.resume();

    require((*owner)->join() == sf::runtime_join::joined);

    for (auto const &resource : resources) {
      require(resource->bind());

      resource->retire();
    }

    require(first.completed && second.completed);

    const auto drained = dev::observe_development_smt(*owner);
    require(production ? !drained : drained && drained->active_permits == 0);
  }
  require(control.idle());

  require(reclamation.finish().has_value());

  return 0;
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view{argv[1]} == "owner-results")
    return owner_results();

  cpu_set_t allowed{};
  require(::sched_getaffinity(0, sizeof(allowed), &allowed) == 0);

  sf::runtime_config config{.agent_mode = sf::runtime_agent_mode::runtime_owned,
                            .authorized_threads = 4,
                            .development_probe = true};

  const bool distinct = argc > 1 && std::string_view{argv[1]} == "distinct";
  for (int primary = 0; primary != CPU_SETSIZE; ++primary) {
    if (!CPU_ISSET(primary, &allowed))
      continue;
    config.cpu = primary;
    for (int peer = primary + 1; peer != CPU_SETSIZE; ++peer) {
      if (!CPU_ISSET(peer, &allowed))
        continue;
      if (distinct) {
        const std::array cpus{primary, peer};

        auto selection = config;

        selection.cpu_policy = sf::runtime_cpu_policy::one_worker_per_core;
        selection.allowed_worker_cpus = cpus;

        if (sf::runtime_requirements(selection))
          return run_sibling_trial(config, {peer, 2}, true, true);

        continue;
      }

      if (!dev::development_smt_requirements(config, {peer, 1}))
        continue;
      if (argc > 1)
        return run_sibling_trial(config, {peer, 1}, true);

      const auto first = run_sibling_trial(config, {peer, 1});

      return first ? first : run_sibling_trial(config, {peer, 2});
    }
  }
  std::puts(distinct
                ? "No supported distinct-core pair in the effective CPU set"
                : "No supported SMT sibling pair in the effective CPU set");

  return 77;
}

#include "../memory/adaptive_resource.hpp"
#include "state.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sched.h>
#include <string_view>
#include <unistd.h>

namespace sched_flow {
namespace {
using namespace runtime_detail;

static_assert(alignof(state) >= alignof(topology_backing));

template <std::size_t Size>
auto read_line(char const *path, std::array<char, Size> &line) noexcept
    -> std::string_view {
  const auto descriptor = ::open(path, O_RDONLY | O_CLOEXEC);
  if (descriptor == -1)
    return {};

  std::size_t length{};
  while (length < line.size()) {
    const auto count =
        ::read(descriptor, line.data() + length, line.size() - length);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      break;

    length += static_cast<std::size_t>(count);
  }
  ::close(descriptor);
  if (length == 0 || line[length - 1] != '\n')
    return {};

  return {line.data(), length - 1};
}

auto read_cpu_list(char const *path) noexcept -> std::optional<cpu_set_t> {
  std::array<char, CPU_SETSIZE * 6U> line{};
  const auto input = read_line(path, line);
  if (input.empty())
    return {};

  cpu_set_t result{};

  const auto end = input.data() + input.size();
  for (auto cursor = input.data(); cursor != end;) {
    int first{};
    const auto start = std::from_chars(cursor, end, first);
    if (start.ec != std::errc{} || first < 0 || first >= CPU_SETSIZE)
      return {};
    cursor = start.ptr;

    auto last = first;
    if (cursor != end && *cursor == '-') {
      const auto finish = std::from_chars(cursor + 1, end, last);
      if (finish.ec != std::errc{} || last < first || last >= CPU_SETSIZE)
        return {};
      cursor = finish.ptr;
    }
    for (auto item = first; item <= last; ++item)
      CPU_SET(item, &result);
    if (cursor != end) {
      if (*cursor != ',' || cursor + 1 == end)
        return {};

      ++cursor;
    }
  }
  return result;
}

auto read_siblings(int cpu) noexcept -> std::optional<cpu_set_t> {
  std::array<char, 80> path{};
  std::snprintf(path.data(), path.size(),
                "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                cpu);

  return read_cpu_list(path.data());
}

auto read_last_level_cache(int cpu) noexcept -> std::optional<cpu_set_t> {
  std::array<char, 96> path{};

  unsigned highest{};

  bool ambiguous{};

  std::optional<cpu_set_t> sharing;
  // Linux assigns consecutive index directories to cache leaves.
  for (unsigned index = 0; index != 32; ++index) {
    constexpr auto pattern = "/sys/devices/system/cpu/cpu%d/cache/index%u/%s";
    std::snprintf(path.data(), path.size(), pattern, cpu, index, "level");

    std::array<char, 16> line{};

    const auto text = read_line(path.data(), line);
    if (text.empty())
      break;

    unsigned level{};

    const auto end = text.data() + text.size();

    const auto parsed = std::from_chars(text.data(), end, level);
    if (parsed.ec != std::errc{} || parsed.ptr != end || level == 0)
      return {};
    if (level < highest)
      continue;

    std::snprintf(path.data(), path.size(), pattern, cpu, index,
                  "shared_cpu_list");
    const auto group = read_cpu_list(path.data());
    if (!group || !CPU_ISSET(cpu, &*group))
      return {};
    if (level == highest) {
      ambiguous = ambiguous || !CPU_EQUAL(&*sharing, &*group);
      continue;
    }
    highest = level;
    sharing = group;
    ambiguous = false;
  }
  return ambiguous ? std::nullopt : sharing;
}

auto online_affinity() noexcept
    -> std::expected<cpu_set_t, initialization_error> {
  cpu_set_t allowed{};
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    return std::unexpected(initialization_error{
        initialization_failure::native_failure, runtime_field::cpu, errno});
  const auto online = read_cpu_list("/sys/devices/system/cpu/online");
  if (!online)
    return std::unexpected(initialization_error{
        initialization_failure::unsupported, runtime_field::cpu});
  CPU_AND(&allowed, &allowed, &*online);
  return allowed;
}

std::optional<std::uint64_t> effective_core(int cpu) noexcept {
  cpu_set_t allowed{};
  if (cpu < 0 || cpu >= CPU_SETSIZE ||
      ::sched_getaffinity(0, sizeof(allowed), &allowed) != 0 ||
      CPU_COUNT(&allowed) != 1 || !CPU_ISSET(cpu, &allowed))
    return {};
  auto const siblings = read_siblings(cpu);
  if (!siblings || !CPU_ISSET(cpu, &*siblings))
    return {};
  for (int id = 0; id < CPU_SETSIZE; ++id)
    if (CPU_ISSET(id, &*siblings))
      return static_cast<std::uint64_t>(id);
  return {};
}

bool certified_siblings(int primary, int peer) noexcept {
  cpu_set_t allowed{};
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0 ||
      !CPU_ISSET(primary, &allowed) || !CPU_ISSET(peer, &allowed))
    return false;
  const auto left = read_siblings(primary);

  const auto right = read_siblings(peer);
  return left && right && CPU_EQUAL(&*left, &*right) &&
         CPU_ISSET(primary, &*left) && CPU_ISSET(peer, &*left);
}

auto discover_placement(runtime_config const &config) noexcept
    -> std::expected<cpu_placement, initialization_error> {
  using fail = initialization_failure;

  constexpr initialization_error invalid{fail::invalid_configuration,
                                         runtime_field::cpu};
  if (config.cpu_policy != runtime_cpu_policy::one_worker_per_core &&
      config.cpu_policy != runtime_cpu_policy::one_worker_per_logical_cpu)
    return std::unexpected(invalid);
  if (config.agent_mode != runtime_agent_mode::runtime_owned ||
      config.cpu < 0 || config.cpu >= CPU_SETSIZE)
    return std::unexpected(invalid);

  const auto allowed = online_affinity();
  if (!allowed)
    return std::unexpected(allowed.error());

  cpu_set_t selected = *allowed;
  if (!config.allowed_worker_cpus.empty()) {
    CPU_ZERO(&selected);
    for (const int cpu : config.allowed_worker_cpus) {
      if (cpu < 0 || cpu >= CPU_SETSIZE || !CPU_ISSET(cpu, &*allowed) ||
          CPU_ISSET(cpu, &selected))
        return std::unexpected(invalid);
      CPU_SET(cpu, &selected);
    }
  }
  if (!CPU_ISSET(config.cpu, &selected))
    return std::unexpected(invalid);

  cpu_placement placement;
  placement.eligible_cpus = static_cast<std::size_t>(CPU_COUNT(&selected));
  std::array<cpu_set_t, workers::fabric::max_lanes> groups{};

  std::array<cpu_set_t, workers::fabric::max_lanes> cache_groups{};
  const auto add = [&](int cpu) -> std::expected<void, initialization_error> {
    const auto siblings = read_siblings(cpu);
    if (!siblings || !CPU_ISSET(cpu, &*siblings))
      return std::unexpected(
          initialization_error{fail::unsupported, runtime_field::cpu});

    std::size_t core{};
    for (; core != placement.cores; ++core) {
      if (CPU_EQUAL(&groups[core], &*siblings))
        break;
      cpu_set_t intersection{};
      CPU_AND(&intersection, &groups[core], &*siblings);
      if (CPU_COUNT(&intersection) != 0)
        return std::unexpected(
            initialization_error{fail::unsupported, runtime_field::cpu});
    }
    const bool new_core = core == placement.cores;
    if (!new_core &&
        config.cpu_policy == runtime_cpu_policy::one_worker_per_core)
      return {};

    if (placement.count == placement.cpus.size())
      return std::unexpected(invalid);

    if (new_core)
      groups[placement.cores++] = *siblings;

    const auto cache = read_last_level_cache(cpu);
    if (!cache)
      return std::unexpected(
          initialization_error{fail::unsupported, runtime_field::cpu});

    auto known_caches = std::span{cache_groups}.first(placement.cache_groups);
    if (std::ranges::none_of(known_caches, [&](cpu_set_t const &known) {
          return CPU_EQUAL(&known, &*cache);
        }))
      cache_groups[placement.cache_groups++] = *cache;
    placement.cpus[placement.count] = cpu;
    placement.lanes[placement.count++] = {core, true};

    return {};
  };
  if (const auto status = add(config.cpu); !status)
    return std::unexpected(status.error());
  for (int cpu = 0; cpu != CPU_SETSIZE; ++cpu) {
    if (cpu == config.cpu || !CPU_ISSET(cpu, &selected))
      continue;
    if (const auto status = add(cpu); !status)
      return std::unexpected(status.error());
  }
  return placement;
}

struct agent_context {
  explicit agent_context(runtime_control &control) noexcept
      : previous(std::exchange(active_runtime, &control)) {}
  ~agent_context() { active_runtime = previous; }
  runtime_control *previous;
};

bool overlaps(std::span<std::byte> backing, void const *address,
              std::size_t extent) noexcept {
  if (backing.empty() || !extent)
    return false;

  auto const left = reinterpret_cast<std::uintptr_t>(backing.data());

  auto const right = reinterpret_cast<std::uintptr_t>(address);

  return left <= right ? right - left < backing.size() : left - right < extent;
}

void idle_pause() noexcept {
  constexpr timespec delay{0, 250'000};
  static_cast<void>(::nanosleep(&delay, nullptr));
}

auto field_for(runtime_lane lane) noexcept -> runtime_field {
  switch (lane) {
  case runtime_lane::cpu:
    return runtime_field::cpu;
  case runtime_lane::retirement:
    return runtime_field::retirement;
  case runtime_lane::io:
    return runtime_field::native_io;
  }

  std::terminate();
}

auto pin_agent(int cpu) noexcept -> int {
  cpu_set_t affinity{};
  CPU_SET(cpu, &affinity);
  if (::sched_setaffinity(0, sizeof(affinity), &affinity) != 0)
    return errno;
  if (::sched_getaffinity(0, sizeof(affinity), &affinity) != 0)
    return errno;
  return CPU_COUNT(&affinity) == 1 && CPU_ISSET(cpu, &affinity) ? 0 : EINVAL;
}

auto fixed_policy(runtime_fixed_cpu_profile profile) noexcept
    -> std::expected<admission::configuration_policy, initialization_error> {
  const auto traffic = [](runtime_cpu_charge charge) -> admission::traffic {
    return {charge.read_lines, charge.write_work, charge.irregular_accesses,
            charge.prefetch_requests};
  };
  const admission::bucket_policy bucket{traffic(profile.rate),
                                        traffic(profile.burst)};

  constexpr auto max_burst = std::numeric_limits<admission::quantity>::max() /
                             admission::credit_per_unit;
  for (std::size_t dim = 0; dim != bucket.burst.size(); ++dim) {
    if (bucket.rate[dim] == 0 || bucket.burst[dim] > max_burst ||
        bucket.burst[dim] < kernels::maximum_charge[dim])
      return std::unexpected(initialization_error{
          initialization_failure::invalid_configuration, runtime_field::cpu});
  }

  admission::configuration_policy policy{admission::mode::fixed, bucket, {}};
  policy.classes[static_cast<std::size_t>(admission::service_class::normal)] =
      bucket;

  return policy;
}
} // namespace

namespace runtime_detail {
thread_local runtime_control *active_runtime{};

provider::provider(native::native_callback_retirement &callbacks,
                   std::uint64_t generation,
                   native::device_group::account &account,
                   state const &runtime) noexcept
    : device({1, std::uint64_t{64} * 1024}, ring, account),
      service(ring, device,
              {.operations = 1,
               .native_requests = 1,
               .resources = 2,
               .payloads = 1,
               .timers = 1,
               .deliveries = 1,
               .close_waiters = 2,
               .stop_callbacks = 1,
               .context_generation = generation},
              records, callbacks),
      work(runtime.graph.cpu_done, runtime.work.vector_result) {}

topology_backing::topology_backing(cpu_placement const &plan) noexcept
    : placement(plan), development_limit(plan.permits_per_core) {
  // Production initializes each account with its default single permit.
  if (plan.permits_per_core != 1) {
    std::destroy_at(&cores.front());
    std::construct_at(&cores.front(), plan.permits_per_core);
  }

  for (std::size_t index = 1; index < plan.count; ++index) {
    auto &worker = extra[index - 1];
    worker.cpu = plan.cpus[index];
    worker.lane = index;
  }
}

state::state(runtime_config const &cfg, runtime_control &identity,
             admission::configuration_policy const &policy,
             topology_backing *placement,
             std::span<workers::slot> development_slots) noexcept
    : topology(placement), control(identity), facade(control), config(cfg),
      generation(native::next_context_generation()),
      fabric(
          workers::fabric::checked{},
          development_slots.empty() ? std::span<workers::slot>{cpu_slots}
                                    : development_slots,
          topology ? std::span{topology->cores}.first(topology->placement.cores)
                   : std::span<admission::core_state>{cores},
          topology
              ? std::span<workers::lane const>{topology->placement.lanes}.first(
                    topology->placement.count)
              : std::span<workers::lane const>{lanes},
          policy, kernels::maximum_charge,
          !development_slots.empty() ? 2
          : topology ? static_cast<unsigned>(topology->placement.cores) *
                           topology->placement.permits_per_core
                     : 1,
          {}, {}, {}, development_slots.empty() ? managed_parallelism : 1,
          true),
      graph(roots, control.gate_, *this,
            development_slots.empty() ? managed_parallelism : 1) {
  std::copy(cfg.worker_resources.begin(), cfg.worker_resources.end(),
            worker_resources.begin());

  config.worker_resources = {};
  config.allowed_worker_cpus = {};
  control.offers_.generation = generation;
}

void state::destroy(state *self) noexcept {
  auto *placement = self->topology;
  std::destroy_at(self);

  if (placement)
    std::destroy_at(placement);
}

auto state::inspect_smt(runtime_owner const &owner) noexcept
    -> std::optional<development_smt_usage> {
  if (!owner.state_)
    return {};

  auto const &self = *owner.state_;

  const auto *placement = self.topology;
  if (!placement || !self.config.development_probe ||
      self.config.cpu_policy != runtime_cpu_policy::single_cpu)
    return {};

  const auto usage = self.fabric.try_usage();
  if (!usage)
    return {};

  return development_smt_usage{
      self.config.cpu, placement->placement.cpus[1],
      placement->development_limit.load(std::memory_order_relaxed),
      usage->permits_and_tokens.active, self.config.io_cpu.value_or(-1)};
}

auto state::publish_pool(void *context, workers::work const &command) noexcept
    -> workers::publication {
  auto &identity = *static_cast<runtime_control *>(context);

  if (!identity.enter())
    return workers::publication::closed;

  auto const result = identity.state_->fabric.publish(command, true);
  identity.leave();

  return result;
}

auto state::submit_pool(void *context, ex::detail::fixed_pool_work &work,
                        bool vector) noexcept -> ex::detail::pool_publication {
  using result = ex::detail::pool_publication;

  switch (publish_pool(
      context,
      {{admission::service_class::normal, {}, {}},
       vector ? workers::placement::vector : workers::placement::task,
       &work,
       nullptr,
       +[](void *item, workers::outcome outcome) noexcept {
         if (outcome != workers::outcome::value &&
             outcome != workers::outcome::stopped)
           std::terminate();

         auto &scheduled = *static_cast<ex::detail::fixed_pool_work *>(item);

         scheduled.complete(scheduled, outcome == workers::outcome::stopped);
       }})) {
  case workers::publication::accepted:
    return result::accepted;
  case workers::publication::closed:
    return result::closed;
  case workers::publication::full:
    return result::full;
  case workers::publication::busy:
    return result::busy;
  case workers::publication::invalid:
    std::terminate();
  }

  std::terminate();
}

auto state::capabilities(void *context) noexcept -> kernels::capabilities {
  auto &identity = *static_cast<runtime_control *>(context);

  if (!identity.enter())
    return {};

  auto const domain = identity.state_->cpu_domain;
  identity.leave();

  return domain;
}

auto state::check_storage(runtime_config const &config,
                          std::span<std::byte> backing) noexcept
    -> std::expected<void, initialization_error> {
  const auto &storage = config.storage;

  if (auto usage = storage.account->try_usage(); !usage)
    return std::unexpected(initialization_error{
        usage.error() == memory::memory_error::contention
            ? initialization_failure::busy
            : initialization_failure::invalid_configuration,
        runtime_field::storage});

  const auto bound = storage.reclamation->validate_runtime_binding(
      *storage.account, storage.input, storage.output, backing,
      std::as_bytes(std::span{config.control, 1}));
  if (!bound)
    return std::unexpected(initialization_error{
        bound.error() == memory::memory_error::overlapping_backing
            ? initialization_failure::overlapping_backing
            : initialization_failure::invalid_configuration,
        runtime_field::storage});

  return {};
}

auto state::init_provider() noexcept -> std::optional<initialization_error> {
  io.emplace(callback_lane, generation, device_account, *this);

  auto const result =
      config.development_probe ? io->ring.start_development_probe()
      : config.kernel_release.empty()
          ? io->ring.start()
          : io->ring.start({config.kernel_release, config.kernel_build});
  if (result)
    return {};

  io.reset();

  return initialization_error{
      result.error().native_error ? initialization_failure::native_failure
                                  : initialization_failure::unsupported,
      runtime_field::native_io, result.error().native_error,
      static_cast<int>(result.error().stage)};
}

auto state::initialize() noexcept -> std::expected<void, initialization_error> {
  using fail = initialization_failure;

  const auto checkpoint =
      [this](runtime_startup_step step,
             runtime_field field) -> std::optional<initialization_error> {
    if (config.checkpoint) {
      if (auto const status =
              config.checkpoint(config.checkpoint_context, step))
        return initialization_error{fail::native_failure, field, status};
    }

    return {};
  };

  if (!fabric.valid())
    return std::unexpected(
        initialization_error{fail::invalid_configuration, runtime_field::cpu});

  cpu_set_t allowed{};
  if (::sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
    return std::unexpected(
        initialization_error{fail::native_failure, runtime_field::cpu, errno});
  if (!CPU_ISSET(config.cpu, &allowed))
    return std::unexpected(
        initialization_error{fail::invalid_configuration, runtime_field::cpu});
  if (auto const error = checkpoint(runtime_startup_step::bind_control,
                                    runtime_field::control))
    return std::unexpected(*error);

  if (config.agent_mode == runtime_agent_mode::runtime_owned) {
    constexpr std::array steps{runtime_startup_step::start_cpu,
                               runtime_startup_step::start_retirement,
                               runtime_startup_step::start_io};

    for (std::size_t index = 0; index != agents.size(); ++index) {
      auto &agent = agents[index];

      const auto requested_cpu = agent.role == runtime_lane::io ? config.io_cpu
                                 : agent.role == runtime_lane::retirement
                                     ? config.retirement_cpu
                                     : std::nullopt;

      const auto status =
          ::pthread_create(&agent.handle, nullptr, entry, &agent);
      if (status)
        return std::unexpected(initialization_error{
            fail::native_failure, field_for(agent.role), status});

      agent.started = true;

      if (requested_cpu) {
        agent.pin_status.wait(-1, std::memory_order_acquire);

        if (const auto result =
                agent.pin_status.load(std::memory_order_relaxed))
          return std::unexpected(initialization_error{
              fail::native_failure, field_for(agent.role), result});
      }

      if (auto const error = checkpoint(steps[index], field_for(agent.role)))
        return std::unexpected(*error);

      if (agent.role == runtime_lane::cpu) {
        cpu_ready.wait(false, std::memory_order_acquire);
        if (worker_resources[0] && !cpu_bound.load(std::memory_order_acquire))
          return std::unexpected(initialization_error{
              fail::invalid_configuration, runtime_field::worker_resources});

        if (!cpu_domain.avx2)
          return std::unexpected(
              initialization_error{fail::unsupported, runtime_field::cpu});

        if (topology) {
          for (auto &worker : std::span{topology->extra}.first(
                   topology->placement.count - 1)) {
            auto &extra = worker.thread;

            extra.owner = this;

            const auto status =
                ::pthread_create(&extra.handle, nullptr, cpu_entry, &worker);
            if (status)
              return std::unexpected(initialization_error{
                  fail::native_failure, runtime_field::cpu, status});

            extra.started = true;

            worker.ready.wait(false, std::memory_order_acquire);
            if (worker_resources[worker.lane] &&
                !worker.bound.load(std::memory_order_acquire))
              return std::unexpected(
                  initialization_error{fail::invalid_configuration,
                                       runtime_field::worker_resources});

            cpu_domain = kernels::intersect(cpu_domain, worker.capabilities);

            if (!cpu_domain.avx2)
              return std::unexpected(
                  initialization_error{fail::unsupported, runtime_field::cpu});
          }
        }
      }
    }

    prepared.wait(false, std::memory_order_acquire);
  } else {
    cpu_domain = kernels::inspect_pinned_worker(config.cpu)
                     .value_or(kernels::capabilities{});

    if (!cpu_domain.avx2)
      return std::unexpected(
          initialization_error{fail::unsupported, runtime_field::cpu});

    if (auto const error =
            checkpoint(runtime_startup_step::start_cpu, runtime_field::cpu))
      return std::unexpected(*error);
    if (auto const error = checkpoint(runtime_startup_step::start_retirement,
                                      runtime_field::retirement))
      return std::unexpected(*error);
    if (auto const error = checkpoint(runtime_startup_step::start_io,
                                      runtime_field::native_io))
      return std::unexpected(*error);

    startup_error = init_provider();
  }

  if (startup_error)
    return std::unexpected(*startup_error);

  if (auto const error =
          checkpoint(runtime_startup_step::ready_io, runtime_field::native_io))
    return std::unexpected(*error);

  auto certificate = cpu::register_kernel(facade.vector_scheduler(), {});
  if (!certificate)
    return std::unexpected(
        initialization_error{fail::unsupported, runtime_field::cpu});

  affine.emplace(std::move(*certificate));

  if (config.adaptive_prefetch)
    prefetch.emplace(*config.adaptive_prefetch, metrics_clock::now());

  launch.store(1, std::memory_order_release);
  launch.notify_all();

  return {};
}

void state::collect_worker(void *context, std::size_t lane,
                           std::uint32_t free) noexcept {
  auto &self = *static_cast<state *>(context);

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(1);

  for (unsigned i = 0; i != (free ? 16U : 4U); ++i) {
    (void)self.worker_resources[lane]->collect(free ? 4U : 2U, 1);

    if (std::chrono::steady_clock::now() >= deadline)
      break;
  }

  memory::detail::adaptive_resource_access::service(
      *self.worker_resources[lane]);
}

void *state::entry(void *argument) noexcept {
  auto &thread = *static_cast<agent *>(argument);

  auto &self = *thread.owner;

  agent_context execution{self.control};

  const auto requested_cpu =
      thread.role == runtime_lane::io           ? self.config.io_cpu
      : thread.role == runtime_lane::retirement ? self.config.retirement_cpu
                                                : std::nullopt;
  if (requested_cpu) {
    const auto status = pin_agent(*requested_cpu);
    thread.pin_status.store(status, std::memory_order_release);
    thread.pin_status.notify_one();

    if (status)
      return nullptr;
  }

  if (thread.role == runtime_lane::cpu) {
    self.cpu_domain =
        kernels::pin_worker(self.config.cpu).value_or(kernels::capabilities{});

    if (self.worker_resources[0]) {
      auto const bound = self.worker_resources[0]->bind();
      if (bound && memory::detail::adaptive_resource_access::enabled(
                       *self.worker_resources[0]))
        memory::detail::adaptive_resource_access::observe_core(
            *self.worker_resources[0], effective_core(self.config.cpu));

      self.cpu_bound.store(bound, std::memory_order_release);
    }

    self.cpu_ready.store(true, std::memory_order_release);
    self.cpu_ready.notify_one();
  } else if (thread.role == runtime_lane::io) {
    self.startup_error = self.init_provider();
    self.prepared.store(true, std::memory_order_release);
    self.prepared.notify_one();
  }

  self.launch.wait(0, std::memory_order_acquire);

  if (self.launch.load(std::memory_order_relaxed) == 2) {
    if (thread.role == runtime_lane::io)
      self.close_provider();

    if (thread.role == runtime_lane::cpu &&
        self.cpu_bound.load(std::memory_order_acquire))
      self.worker_resources[0]->retire();

    return nullptr;
  }

  if (thread.role == runtime_lane::cpu) {
    if (self.worker_resources[0]) {
      self.fabric.run(0, {&self, state::collect_worker});
      self.worker_resources[0]->retire();
    } else
      self.fabric.run(0);

    self.cpu_retired.store(true, std::memory_order_release);
  } else {
    for (;;) {
      auto const result = thread.role == runtime_lane::io
                              ? self.io_turn()
                              : self.retirement_turn();
      if (result == runtime_progress::retired) {
        if (thread.role == runtime_lane::io) {
          self.control.detached_.store(true, std::memory_order_release);
          self.control.detached_.notify_all();
        }

        break;
      }
      // The live ring owns the I/O wait. Sleeping here would lose the
      // eventfd's ability to interrupt a completion racing with this turn.
      if (result == runtime_progress::idle) {
        if (thread.role == runtime_lane::retirement)
          self.callback_lane.wait_for_work();
        else if (self.execution_sealed)
          idle_pause();
      }
    }
  }

  return nullptr;
}

void *state::cpu_entry(void *argument) noexcept {
  auto &worker = *static_cast<cpu_worker *>(argument);

  auto &self = *worker.thread.owner;

  agent_context execution{self.control};

  worker.capabilities =
      kernels::pin_worker(worker.cpu).value_or(kernels::capabilities{});

  if (self.worker_resources[worker.lane]) {
    auto const bound = self.worker_resources[worker.lane]->bind();
    if (bound && memory::detail::adaptive_resource_access::enabled(
                     *self.worker_resources[worker.lane]))
      memory::detail::adaptive_resource_access::observe_core(
          *self.worker_resources[worker.lane], effective_core(worker.cpu));

    worker.bound.store(bound, std::memory_order_release);
  }

  worker.ready.store(true, std::memory_order_release);
  worker.ready.notify_one();

  self.launch.wait(0, std::memory_order_acquire);

  if (self.launch.load(std::memory_order_relaxed) == 1) {
    if (self.worker_resources[worker.lane]) {
      self.fabric.run(worker.lane, {&self, state::collect_worker});
      self.worker_resources[worker.lane]->retire();
    } else
      self.fabric.run(worker.lane);

    worker.retired.store(true, std::memory_order_release);
  } else if (worker.bound.load(std::memory_order_acquire)) {
    self.worker_resources[worker.lane]->retire();
  }

  return nullptr;
}

void state::join_agents() noexcept {
  const auto join = [](agent &worker) {
    if (worker.started) {
      if (::pthread_join(worker.handle, nullptr) != 0)
        std::terminate();

      worker.started = false;
    }
  };
  for (auto iter = agents.rbegin(); iter != agents.rend(); ++iter)
    join(*iter);

  if (topology) {
    for (auto &worker :
         std::span{topology->extra}.first(topology->placement.count - 1))
      join(worker.thread);
  }
}

void state::close_provider() noexcept {
  if (!io)
    return;
  while (io->ring.try_close() != native::close_result::closed)
    idle_pause();

  io.reset();
}

void state::wake_io() noexcept {
  if (notifier_users.try_acquire()) {
    static_cast<void>(active_provider().ring.notify());
    notifier_users.release();
  }
}

void state::unwind() noexcept {
  launch.store(2, std::memory_order_release);
  launch.notify_all();

  join_agents();
  if (config.agent_mode == runtime_agent_mode::caller_driven)
    close_provider();
}

auto state::cpu_turn() noexcept -> runtime_progress {
  if (cpu_retired.load(std::memory_order_acquire))
    return runtime_progress::retired;

  auto const result = fabric.drive_steady(0);

  if (result.retired) {
    cpu_retired.store(true, std::memory_order_release);
    return runtime_progress::retired;
  }

  return result.progressed ? runtime_progress::progress
                           : runtime_progress::idle;
}

auto state::retirement_turn() noexcept -> runtime_progress {
  if (retirement_retired.load(std::memory_order_relaxed))
    return runtime_progress::retired;
  if (no_more_callbacks.load(std::memory_order_acquire)) {
    retirement_retired.store(true, std::memory_order_release);
    return runtime_progress::retired;
  }

  return callback_lane.drive_one() ? runtime_progress::progress
                                   : runtime_progress::idle;
}

bool state::service_io_queue(
    unsigned mode, std::optional<native::clock::time_point> &next) noexcept {
  io_work selected{};
  {
    const std::lock_guard lock(io_mutex);

    const auto now = io::scheduler::clock::now();

    for (auto &entry : io_queue) {
      if (!entry.complete)
        continue;

      if (!(mode & cancel_bit) && entry.deadline > now) {
        if (!next || entry.deadline < *next)
          next = entry.deadline;

        continue;
      }

      if (!selected.complete || entry.deadline < selected.deadline)
        selected = entry;
    }

    if (!selected.complete)
      return false;

    for (auto &entry : io_queue) {
      if (entry.context == selected.context) {
        entry = {};
        break;
      }
    }
  }

  last_io_obligation.store(runtime_io_shutdown_obligation::application_callback,
                           std::memory_order_release);

  selected.complete(selected.context, {},
                    (mode & cancel_bit) || selected.stopping(selected.context));

  last_io_obligation.store(runtime_io_shutdown_obligation::none,
                           std::memory_order_release);

  return true;
}

void state::service_prefetch(metrics_time now,
                             std::optional<bool> deadline_missed) noexcept {
  if (!prefetch)
    return;
  if (prefetch->due(now)) {
    const auto previous = prefetch->epoch();

    prefetch->advance(now, observation.sample_offers());
    if (prefetch->epoch() != previous)
      observation.record(runtime_trace_lane::io,
                         {.time = now,
                          .transition = runtime_transition::prefetch_changed,
                          .route = {flow::domain::cpu, 0, 0},
                          .prefetch = prefetch->status()});
  }
  if (deadline_missed)
    prefetch->record_deadline(now, *deadline_missed);
}

auto state::io_turn() noexcept -> runtime_progress {
  using enum runtime_io_shutdown_obligation;

  if (io_retired)
    return runtime_progress::retired;

  const auto gate = control.gate_.load(std::memory_order_acquire);
  const auto mode = gate & close_mask;

  bool progress = false;

  if (mode && !(gate & count_mask) && !sealed) {
    roots.seal_roots();
    scope.close();

    sealed = true;
    progress = true;
  }
  if ((mode & cancel_bit) && !cancel_applied) {
    fabric.cancel_application();

    cancel_applied = true;
  }

  if (!execution_sealed) {
    auto &provider = active_provider();
    if (!mode && prefetch)
      service_prefetch(metrics_clock::now());

    const bool managed_work = flow_turn(mode) || managed_turn(mode);

    auto &work = provider.work;

    work.wait_until.reset();
    const bool scheduled_work = service_io_queue(mode, work.wait_until);
    work.may_wait = config.agent_mode == runtime_agent_mode::runtime_owned &&
                    !managed_work && !scheduled_work;

    if (work.may_wait &&
        (mode || prefetch || managed_occupied.load(std::memory_order_acquire) ||
         config.storage.input || config.storage.output)) {
      // These obligations can depend on external stop, returns, policy
      // sampling, or a shutdown publisher leaving the root gate.
      const auto fallback =
          native::clock::now() + std::chrono::microseconds(250);
      if (!work.wait_until || fallback < *work.wait_until)
        work.wait_until = fallback;
    }

    bool native_work = false;
    auto const native_turn = provider.ring.run_one(provider.work, &native_work);

    // A successful wait has not consumed its CQE yet. A retry or an active
    // turn with no serviced work still gets another bounded service cycle.
    progress = progress || native_work || managed_work || scheduled_work ||
               native_turn == native::turn_result::wake;
    if (!sealed || managed_occupied.load(std::memory_order_acquire))
      return progress ? runtime_progress::progress : runtime_progress::idle;

    if (std::ranges::any_of(io_queue,
                            [](auto const &item) { return item.complete; })) {
      last_io_obligation.store(scheduled_io, std::memory_order_release);
      return progress ? runtime_progress::progress : runtime_progress::idle;
    }

    // No publisher can access io_queue after the root count was drained.
    if (!scope.begin_join({nullptr, nullptr}))
      std::terminate();

    fabric.finish();

    execution_sealed = true;
    progress = true;
  }

  if (io) {
    const bool input_detached =
        !config.storage.input || config.storage.input->detach_returns();

    const bool output_detached =
        !config.storage.output || config.storage.output->detach_returns();
    if (!input_detached || !output_detached) {
      last_io_obligation.store(arena_returns, std::memory_order_release);
      return runtime_progress::idle;
    }

    notifier_users.seal();
    if (!notifier_users.drained()) {
      last_io_obligation.store(notifier_publishers, std::memory_order_release);
      return runtime_progress::idle;
    }

    last_io_obligation.store(ring_close, std::memory_order_release);

    auto obligation = none;
    switch (io->ring.try_close()) {
    case native::close_result::commands_pending:
      obligation = ring_commands;

      break;
    case native::close_result::service_pending:
      obligation = ring_service;

      break;
    case native::close_result::publishers_pending:
      obligation = ring_publishers;

      break;
    case native::close_result::native_pending:
      obligation = ring_native;

      break;
    case native::close_result::closed:
      break;
    }

    if (obligation != none) {
      last_io_obligation.store(obligation, std::memory_order_release);
      return runtime_progress::idle;
    }

    io.reset();
    no_more_callbacks.store(true, std::memory_order_release);
    callback_lane.wake_driver();

    progress = true;
  }

  const bool extra_pending =
      topology &&
      std::ranges::any_of(
          std::span{topology->extra}.first(topology->placement.count - 1),
          [](cpu_worker const &worker) {
            return !worker.retired.load(std::memory_order_acquire);
          });
  if (!cpu_retired.load(std::memory_order_acquire) || extra_pending ||
      !retirement_retired.load(std::memory_order_acquire)) {
    last_io_obligation.store(lane_retirement, std::memory_order_release);
    return progress ? runtime_progress::progress : runtime_progress::idle;
  }

  affine.reset();
  last_io_obligation.store(none, std::memory_order_release);
  publish_quiescence();

  io_retired = true;

  return runtime_progress::retired;
}

void state::publish_quiescence() noexcept {
  decltype(control.observers_) observers;
  {
    const std::lock_guard lock(control.observers_mutex_);
    observers = std::exchange(control.observers_, {});
    control.quiescent_.store(true, std::memory_order_release);
  }

  for (auto const &item : observers) {
    if (item.complete)
      item.complete(item.context, {});
  }
}
} // namespace runtime_detail

runtime_control::~runtime_control() {
  if (!idle())
    std::terminate();
}

bool runtime_control::idle() const noexcept {
  return references_.load(std::memory_order_acquire) == 0;
}

void runtime_control::retain() noexcept {
  auto const old = references_.fetch_add(1, std::memory_order_relaxed);
  if (!old || old == std::numeric_limits<unsigned>::max())
    std::terminate();
}

void runtime_control::release() noexcept {
  if (references_.fetch_sub(1, std::memory_order_acq_rel) == 0)
    std::terminate();
}

bool runtime_control::enter() noexcept {
  auto value = gate_.load(std::memory_order_relaxed);
  while (!(value & close_mask) && (value & count_mask) != count_mask) {
    if (gate_.compare_exchange_weak(value, value + 1, std::memory_order_acquire,
                                    std::memory_order_relaxed))
      return true;
  }

  return false;
}

void runtime_control::leave() noexcept {
  gate_.fetch_sub(1, std::memory_order_acq_rel);
}

void runtime_control::observe(runtime_detail::observer item) noexcept {
  std::optional<runtime_error> error;
  {
    const std::lock_guard lock(observers_mutex_);

    if (!quiescent_.load(std::memory_order_acquire)) {
      if (active_runtime == this) {
        error = runtime_error::self_dependency;
      } else {
        auto found =
            std::ranges::find(observers_, nullptr, &observer::complete);
        if (found != observers_.end()) {
          *found = item;
          return;
        }

        error = runtime_error::capacity;
      }
    }
  }

  item.complete(item.context, error);
}

auto runtime_control::submit(runtime_detail::io_work const &item) noexcept
    -> std::optional<runtime_error> {
  if (!enter())
    return runtime_error::closed;

  std::optional<runtime_error> error;
  {
    const std::unique_lock lock(state_->io_mutex, std::try_to_lock);
    if (!lock.owns_lock())
      error = runtime_error::busy;
    else {
      auto found =
          std::ranges::find(state_->io_queue, nullptr, &io_work::complete);
      if (found != state_->io_queue.end())
        *found = item;
      else
        error = runtime_error::capacity;
    }
  }

  if (!error)
    state_->wake_io();

  leave();

  return error;
}

auto runtime::task_scheduler() const noexcept -> cpu::task_scheduler {
  return cpu::detail::kernel_access::bind<false>(ref_.control_->cpu_);
}

auto runtime::vector_scheduler() const noexcept -> cpu::vector_scheduler {
  return cpu::detail::kernel_access::bind<true>(ref_.control_->cpu_);
}

void runtime::request_shutdown(shutdown_mode mode) noexcept {
  const auto bit = mode == shutdown_mode::cancel ? cancel_bit : drain_bit;
  ref_.control_->gate_.fetch_or(bit, std::memory_order_acq_rel);
  ref_.control_->state_->wake_io();
}

auto runtime::shutdown_status() const noexcept -> runtime_shutdown_status {
  auto const &control = *ref_.control_;

  const auto gate = control.gate_.load(std::memory_order_acquire);
  if (!(gate & close_mask))
    return {};

  auto const &state = *control.state_;

  runtime_shutdown_status status{
      .requested = true,
      .root_publications_pending = (gate & count_mask) != 0,
      .managed_slot_occupied =
          state.managed_occupied.load(std::memory_order_acquire),
      .callback_retirement_pending =
          state.callback_lane.has_queued_destruction(),
      .last_io_obligation =
          state.last_io_obligation.load(std::memory_order_acquire),
  };

  if (const auto cpu = state.fabric.try_usage())
    status.cpu_work_pending = cpu->occupied != 0 || cpu->delivering != 0;

  if (control.quiescent_.load(std::memory_order_acquire))
    return {.requested = true,
            .execution_quiescent = true,
            .cpu_work_pending = false};

  return status;
}

auto runtime::drive(runtime_lane lane, std::size_t limit) noexcept
    -> runtime_progress {
  auto keep = ref_;

  auto &control = *keep.control_;

  auto &state = *control.state_;

  if (state.config.agent_mode != runtime_agent_mode::caller_driven ||
      state.coordinator != std::this_thread::get_id() || active_runtime)
    return runtime_progress::wrong_agent;

  agent_context execution{state.control};

  bool progress = false;

  for (std::size_t count = 0; count != limit; ++count) {
    runtime_progress result;
    switch (lane) {
    case runtime_lane::cpu:
      result = state.cpu_turn();

      break;
    case runtime_lane::retirement:
      result = state.retirement_turn();

      break;
    case runtime_lane::io:
      result = state.io_turn();

      break;
    default:
      return runtime_progress::wrong_agent;
    }
    if (result == runtime_progress::retired) {
      if (lane == runtime_lane::io) {
        control.detached_.store(true, std::memory_order_release);
        control.detached_.notify_all();
      }

      return result;
    }
    if (result == runtime_progress::idle)
      break;

    progress = true;
  }

  return progress ? runtime_progress::progress : runtime_progress::idle;
}

auto runtime::join() noexcept -> runtime_join {
  auto &state = *ref_.control_->state_;

  if (active_runtime == &state.control ||
      (state.config.agent_mode == runtime_agent_mode::caller_driven &&
       state.coordinator == std::this_thread::get_id() &&
       !state.control.detached_.load(std::memory_order_acquire)))
    return runtime_join::would_deadlock;

  state.control.detached_.wait(false, std::memory_order_acquire);
  state.join_agents();
  state.joined = true;

  return runtime_join::joined;
}

runtime_owner::runtime_owner(runtime_owner &&other) noexcept
    : state_(std::exchange(other.state_, nullptr)) {}

auto runtime_owner::operator=(runtime_owner &&other) noexcept
    -> runtime_owner & {
  if (this != &other) {
    runtime_owner previous{
        std::exchange(state_, std::exchange(other.state_, nullptr))};
  }

  return *this;
}

runtime_owner::~runtime_owner() {
  if (!state_)
    return;
  if (!state_->joined)
    std::terminate();

  auto &control = state_->control;

  control.state_ = nullptr;

  state::destroy(state_);

  control.release();
}

auto runtime_owner::operator->() const noexcept -> runtime * {
  return &state_->facade;
}

namespace {
auto layout_for(runtime_config const &config,
                cpu_placement const *placement = nullptr) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  using fail = initialization_failure;

  const auto topology_workers = placement ? placement->count : 0;

  const bool owned = config.agent_mode == runtime_agent_mode::runtime_owned;

  const auto threads =
      owned ? agent_count + (topology_workers ? topology_workers - 1 : 0) : 0U;
  if ((!owned && (topology_workers ||
                  config.agent_mode != runtime_agent_mode::caller_driven)) ||
      config.authorized_threads != threads)
    return std::unexpected(initialization_error{fail::invalid_configuration,
                                                runtime_field::agent_mode});
  if (!config.worker_resources.empty()) {
    if (!owned || config.worker_resources.size() !=
                      (topology_workers ? topology_workers : 1))
      return std::unexpected(initialization_error{
          fail::invalid_configuration, runtime_field::worker_resources});

    for (std::size_t i = 0; i != config.worker_resources.size(); ++i) {
      if (!config.worker_resources[i])
        return std::unexpected(initialization_error{
            fail::invalid_configuration, runtime_field::worker_resources});
      for (std::size_t j = 0; j != i; ++j)
        if (config.worker_resources[i] == config.worker_resources[j])
          return std::unexpected(initialization_error{
              fail::invalid_configuration, runtime_field::worker_resources});
    }
  }
  if (config.cpu < 0 || config.cpu >= CPU_SETSIZE)
    return std::unexpected(
        initialization_error{fail::invalid_configuration, runtime_field::cpu});
  if ((config.development_probe && !config.kernel_release.empty()) ||
      config.kernel_release.empty() != config.kernel_build.empty())
    return std::unexpected(initialization_error{fail::invalid_configuration,
                                                runtime_field::provider});

  if (config.adaptive_prefetch &&
      !prefetch_controller::valid(*config.adaptive_prefetch))
    return std::unexpected(initialization_error{
        fail::invalid_configuration, runtime_field::adaptive_prefetch});
  if (config.io_cpu || config.retirement_cpu) {
    if (!owned)
      return std::unexpected(initialization_error{fail::invalid_configuration,
                                                  runtime_field::agent_mode});

    const auto allowed = online_affinity();
    if (!allowed)
      return std::unexpected(allowed.error());
    for (const auto lane : {runtime_lane::io, runtime_lane::retirement}) {
      const auto cpu =
          lane == runtime_lane::io ? config.io_cpu : config.retirement_cpu;
      if (cpu &&
          (*cpu < 0 || *cpu >= CPU_SETSIZE || !CPU_ISSET(*cpu, &*allowed)))
        return std::unexpected(
            initialization_error{fail::invalid_configuration, field_for(lane)});
    }
  }
  return runtime_layout{
      .bytes =
          sizeof(state) + (topology_workers ? sizeof(topology_backing) : 0),
      .alignment = alignof(state),
      .control_bytes = sizeof(runtime_control),
      .control_alignment = alignof(runtime_control),
      .threads = config.authorized_threads,
      .ring_entries = ring_entries,
      .notifier_descriptors = 1,
      .file_descriptors = 2,
      .cpu_application_slots = queue_capacity,
      .io_application_slots = queue_capacity,
      .quiescence_slots = 8,
      .managed_frontier = managed_limits,
      .eligible_worker_cpus = placement ? placement->eligible_cpus : 0,
      .worker_cache_groups = placement ? placement->cache_groups : 0,
      .io_cpu = config.io_cpu,
      .retirement_cpu = config.retirement_cpu};
}
} // namespace

auto runtime_requirements(runtime_config const &config) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  if (config.cpu_policy == runtime_cpu_policy::single_cpu) {
    if (!config.allowed_worker_cpus.empty())
      return std::unexpected(initialization_error{
          initialization_failure::invalid_configuration, runtime_field::cpu});

    return layout_for(config);
  }

  const auto placement = discover_placement(config);
  if (!placement)
    return std::unexpected(placement.error());

  return layout_for(config, &*placement);
}

auto runtime_detail::development_smt_requirements(
    runtime_config const &config, development_smt_config smt) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  using fail = initialization_failure;

  cpu_placement placement;

  placement.count = 2;

  auto layout = layout_for(config, &placement);
  if (!layout)
    return layout;
  if (!config.development_probe ||
      config.cpu_policy != runtime_cpu_policy::single_cpu ||
      !config.allowed_worker_cpus.empty() || smt.sibling_cpu < 0 ||
      smt.sibling_cpu >= CPU_SETSIZE || smt.sibling_cpu == config.cpu ||
      (smt.permits != 1 && smt.permits != 2) || smt.auxiliary_cpu < -1 ||
      smt.auxiliary_cpu >= CPU_SETSIZE)
    return std::unexpected(
        initialization_error{fail::invalid_configuration, runtime_field::cpu});
  if (!smt.slots.empty()) {
    if (smt.slots.size() < queue_capacity + 1 ||
        smt.slots.size() > workers::fabric::max_slots)
      return std::unexpected(initialization_error{fail::invalid_configuration,
                                                  runtime_field::backing});

    layout->cpu_application_slots = smt.slots.size() - 1;
  }

  if (!certified_siblings(config.cpu, smt.sibling_cpu))
    return std::unexpected(
        initialization_error{fail::unsupported, runtime_field::cpu});

  return layout;
}

auto runtime_detail::make_development_smt_runtime(
    runtime_config const &config, development_smt_config smt) noexcept
    -> std::expected<runtime_owner, initialization_error> {
  auto configured = config;

  if (smt.auxiliary_cpu >= 0) {
    configured.io_cpu = smt.auxiliary_cpu;
    configured.retirement_cpu = smt.auxiliary_cpu;
  }

  return state::make(configured, {admission::mode::observe, {}, {}}, smt);
}

bool state::set_smt_limit(runtime_owner const &owner, unsigned limit,
                          void *context,
                          void (*applied)(void *, unsigned) noexcept) noexcept {
  if (!owner.state_ || limit < 1 || limit > 2 || !applied)
    return false;

  auto &self = *owner.state_;

  if (!self.topology || !self.config.development_probe ||
      self.config.cpu_policy != runtime_cpu_policy::single_cpu)
    return false;

  struct adjustment {
    topology_backing &development;
    void *context;
    void (*applied)(void *, unsigned) noexcept;
  } change{*self.topology, context, applied};

  return self.fabric
      .set_core_limit(
          0, limit, &change,
          +[](void *raw, unsigned new_limit) noexcept {
            auto &change = *static_cast<adjustment *>(raw);

            change.development.development_limit.store(
                new_limit, std::memory_order_relaxed);
            change.applied(change.context, new_limit);
          })
      .has_value();
}

bool runtime_detail::set_development_smt_limit(
    runtime_owner const &owner, unsigned limit, void *context,
    void (*applied)(void *, unsigned) noexcept) noexcept {
  return state::set_smt_limit(owner, limit, context, applied);
}

auto runtime_detail::observe_development_smt(
    runtime_owner const &owner) noexcept
    -> std::optional<development_smt_usage> {
  return state::inspect_smt(owner);
}

auto make_runtime(runtime_config const &config) noexcept
    -> std::expected<runtime_owner, initialization_error> {
  return state::make(config, {admission::mode::observe, {}, {}});
}

auto runtime_requirements_fixed_cpu(runtime_config const &config,
                                    runtime_fixed_cpu_profile profile) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  if (const auto policy = fixed_policy(profile); !policy)
    return std::unexpected(policy.error());

  return runtime_requirements(config);
}

auto make_runtime_fixed_cpu(runtime_config const &config,
                            runtime_fixed_cpu_profile profile) noexcept
    -> std::expected<runtime_owner, initialization_error> {
  const auto policy = fixed_policy(profile);
  if (!policy)
    return std::unexpected(policy.error());

  return state::make(config, *policy);
}

auto runtime_detail::state::make(
    runtime_config const &config, admission::configuration_policy const &policy,
    std::optional<development_smt_config> development) noexcept
    -> std::expected<runtime_owner, initialization_error> {
  using fail = initialization_failure;

  cpu_placement placement;

  if (development) {
    placement.cpus[0] = config.cpu;
    placement.cpus[1] = development->sibling_cpu;
    placement.lanes[0] = {0, true};
    placement.lanes[1] = {0, true};
    placement.count = 2;
    placement.cores = 1;
    placement.permits_per_core = development->permits;
  } else if (config.cpu_policy != runtime_cpu_policy::single_cpu) {
    auto discovered = discover_placement(config);
    if (!discovered)
      return std::unexpected(discovered.error());

    placement = *discovered;
  }

  auto const layout = development
                          ? development_smt_requirements(config, *development)
                      : placement.count ? layout_for(config, &placement)
                                        : runtime_requirements(config);
  if (!layout)
    return std::unexpected(layout.error());

  if (!config.control)
    return std::unexpected(initialization_error{fail::invalid_configuration,
                                                runtime_field::control});

  auto const &storage = config.storage;

  if (!storage.account || !storage.reclamation)
    return std::unexpected(initialization_error{fail::invalid_configuration,
                                                runtime_field::storage});

  if (config.backing.size() < layout->bytes)
    return std::unexpected(
        initialization_error{fail::short_backing, runtime_field::backing});

  const auto backing = config.backing.first(layout->bytes);
  for (auto const &resource : config.worker_resources)
    if (overlaps(backing, resource.get(), sizeof(*resource)))
      return std::unexpected(initialization_error{
          fail::overlapping_backing, runtime_field::worker_resources});

  auto const address = reinterpret_cast<std::uintptr_t>(backing.data());
  if (address % layout->alignment != 0)
    return std::unexpected(
        initialization_error{fail::misaligned_backing, runtime_field::backing});
  if (address > std::numeric_limits<std::uintptr_t>::max() - backing.size())
    return std::unexpected(
        initialization_error{fail::overflow, runtime_field::backing});
  if (overlaps(backing, &config, sizeof(config)) ||
      overlaps(backing, config.control, sizeof(*config.control)) ||
      overlaps(backing, config.worker_resources.data(),
               config.worker_resources.size_bytes()) ||
      overlaps(backing, config.allowed_worker_cpus.data(),
               config.allowed_worker_cpus.size_bytes()) ||
      overlaps(backing, config.kernel_release.data(),
               config.kernel_release.size()) ||
      overlaps(backing, config.kernel_build.data(),
               config.kernel_build.size()) ||
      (config.hardware_sampler && overlaps(backing, config.hardware_sampler,
                                           sizeof(*config.hardware_sampler))) ||
      overlaps(backing, storage.account, sizeof(*storage.account)) ||
      overlaps(backing, storage.reclamation, sizeof(*storage.reclamation)) ||
      (storage.input &&
       overlaps(backing, storage.input, sizeof(*storage.input))) ||
      (storage.output &&
       overlaps(backing, storage.output, sizeof(*storage.output))))
    return std::unexpected(initialization_error{fail::overlapping_backing,
                                                runtime_field::backing});
  if (const auto status = state::check_storage(config, backing); !status)
    return std::unexpected(status.error());

  auto &control = *config.control;

  unsigned empty = 0;
  if (!control.references_.compare_exchange_strong(empty, 1,
                                                   std::memory_order_acquire))
    return std::unexpected(
        initialization_error{fail::busy, runtime_field::control});

  control.gate_.store(0, std::memory_order_relaxed);
  control.quiescent_.store(false, std::memory_order_relaxed);
  control.detached_.store(false, std::memory_order_relaxed);
  std::destroy_at(&control.offers_);
  std::construct_at(&control.offers_);
  control.cpu_ = {
      &control,
      +[](void *p) noexcept { static_cast<runtime_control *>(p)->retain(); },
      +[](void *p) noexcept { static_cast<runtime_control *>(p)->release(); },
      state::submit_pool,
      state::capabilities,
      state::publish_pool};

  topology_backing *worker_storage = nullptr;
  if (placement.count)
    worker_storage = std::construct_at(
        reinterpret_cast<topology_backing *>(backing.data() + sizeof(state)),
        placement);

  control.state_ = std::construct_at(reinterpret_cast<state *>(backing.data()),
                                     config, control, policy, worker_storage,
                                     development ? development->slots
                                                 : std::span<workers::slot>{});

  auto const status = control.state_->initialize();
  if (!status) {
    control.state_->unwind();
    destroy(std::exchange(control.state_, nullptr));
    control.release();

    return std::unexpected(status.error());
  }

  return runtime_owner{control.state_};
}
} // namespace sched_flow

#include "state.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <limits>
#include <memory>
#include <sched.h>
#include <string_view>

namespace sched_flow {
namespace {
using namespace runtime_detail;

constexpr auto development_thread_count = agent_count + 1;
static_assert(alignof(state) >= alignof(development_smt_backing));

auto read_siblings(int cpu) noexcept -> std::optional<cpu_set_t> {
  std::array<char, 80> path{};
  const auto length = std::snprintf(
      path.data(), path.size(),
      "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
  if (length <= 0 || static_cast<std::size_t>(length) >= path.size())
    return {};
  const auto close = [](std::FILE *file) { std::fclose(file); };
  const std::unique_ptr<std::FILE, decltype(close)> source{
      std::fopen(path.data(), "r"), close};
  std::array<char, CPU_SETSIZE * 6U> line{};
  if (!source || !std::fgets(line.data(), line.size(), source.get()))
    return {};
  const std::string_view input{line.data()};
  if (input.empty() || input.back() != '\n')
    return {};

  cpu_set_t result{};
  const auto end = input.data() + input.size() - 1;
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
                   native::device_group::account &account) noexcept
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
              records, callbacks) {}

state::state(runtime_config const &cfg, runtime_control &identity,
             admission::configuration_policy const &policy,
             development_smt_backing *development) noexcept
    : control(identity), facade(control), config(cfg),
      generation(native::next_context_generation()),
      cores{admission::core_state{development ? development->permit_limit : 1}},
      fabric(workers::fabric::checked{}, cpu_slots, cores,
             development ? std::span<workers::lane const>{development->lanes}
                         : std::span<workers::lane const>{lanes},
             policy, kernels::maximum_charge, development ? 2 : 1, {}, {}, {},
             1, true) {
  control.offers_.generation = generation;
}

auto state::smt() const noexcept -> development_smt_backing * {
  if (config.authorized_threads != development_thread_count)
    return nullptr;
  return std::launder(reinterpret_cast<development_smt_backing *>(
      config.backing.data() + sizeof(state)));
}

void state::destroy(state *self) noexcept {
  auto *development = self->smt();
  std::destroy_at(self);
  if (development)
    std::destroy_at(development);
}

auto state::inspect_smt(runtime_owner const &owner) noexcept
    -> std::optional<development_smt_usage> {
  if (!owner.state_)
    return {};
  auto const &self = *owner.state_;
  const auto *development = self.smt();
  if (!development)
    return {};
  const auto usage = self.fabric.try_usage();
  if (!usage)
    return {};
  return development_smt_usage{self.config.cpu, development->sibling_cpu,
                               development->permit_limit,
                               usage->permits_and_tokens.active};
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
  io.emplace(callback_lane, generation, device_account);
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
      auto const status =
          ::pthread_create(&agent.handle, nullptr, entry, &agent);
      if (status)
        return std::unexpected(initialization_error{
            fail::native_failure, field_for(agent.role), status});
      agent.started = true;
      if (auto const error = checkpoint(steps[index], field_for(agent.role)))
        return std::unexpected(*error);
      if (agent.role == runtime_lane::cpu) {
        cpu_ready.wait(false, std::memory_order_acquire);
        if (!cpu_domain.avx2)
          return std::unexpected(
              initialization_error{fail::unsupported, runtime_field::cpu});
        if (auto *development = smt()) {
          auto &sibling = development->sibling;
          sibling.owner = this;
          const auto sibling_status =
              ::pthread_create(&sibling.handle, nullptr, entry, &sibling);
          if (sibling_status)
            return std::unexpected(initialization_error{
                fail::native_failure, runtime_field::cpu, sibling_status});
          sibling.started = true;
          development->ready.wait(false, std::memory_order_acquire);
          cpu_domain =
              kernels::intersect(cpu_domain, development->capabilities);
          if (!cpu_domain.avx2)
            return std::unexpected(
                initialization_error{fail::unsupported, runtime_field::cpu});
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

void *state::entry(void *argument) noexcept {
  auto &thread = *static_cast<agent *>(argument);
  auto &self = *thread.owner;
  agent_context execution{self.control};
  auto *development = self.smt();
  const bool sibling = development && &thread == &development->sibling;
  if (sibling) {
    development->capabilities = kernels::pin_worker(development->sibling_cpu)
                                    .value_or(kernels::capabilities{});
    development->ready.store(true, std::memory_order_release);
    development->ready.notify_one();
  } else if (thread.role == runtime_lane::cpu) {
    self.cpu_domain =
        kernels::pin_worker(self.config.cpu).value_or(kernels::capabilities{});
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
    return nullptr;
  }
  if (thread.role == runtime_lane::cpu) {
    self.fabric.run(sibling ? 1 : 0);
    auto &retired = sibling ? development->retired : self.cpu_retired;
    retired.store(true, std::memory_order_release);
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
      if (result == runtime_progress::idle)
        idle_pause();
    }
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
  if (auto *development = smt())
    join(development->sibling);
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

bool state::service_io_queue(unsigned mode) noexcept {
  io_work selected{};
  {
    const std::lock_guard lock(io_mutex);
    const auto now = io::scheduler::clock::now();
    for (auto &entry : io_queue) {
      if (!entry.complete || (!(mode & cancel_bit) && entry.deadline > now))
        continue;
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
    const bool scheduled_work = service_io_queue(mode);
    if (config.agent_mode == runtime_agent_mode::runtime_owned &&
        !managed_work && !scheduled_work)
      provider.work.wait_until =
          native::clock::now() + std::chrono::microseconds(250);
    else
      provider.work.wait_until.reset();
    bool native_work = false;
    static_cast<void>(provider.ring.run_one(provider.work, &native_work));
    progress = progress || native_work || managed_work || scheduled_work;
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
    progress = true;
  }
  const auto *development = smt();
  if (!cpu_retired.load(std::memory_order_acquire) ||
      (development && !development->retired.load(std::memory_order_acquire)) ||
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
auto layout_for(runtime_config const &config, bool development = false) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  using fail = initialization_failure;
  const bool owned = config.agent_mode == runtime_agent_mode::runtime_owned;
  const auto threads = development ? development_thread_count
                       : owned     ? agent_count
                                   : 0U;
  if ((!owned && (development ||
                  config.agent_mode != runtime_agent_mode::caller_driven)) ||
      config.authorized_threads != threads)
    return std::unexpected(initialization_error{fail::invalid_configuration,
                                                runtime_field::agent_mode});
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
  return runtime_layout{.bytes =
                            sizeof(state) +
                            (development ? sizeof(development_smt_backing) : 0),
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
                        .managed_frontier = managed_limits};
}
} // namespace

auto runtime_requirements(runtime_config const &config) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  return layout_for(config);
}

auto runtime_detail::development_smt_requirements(
    runtime_config const &config, development_smt_config smt) noexcept
    -> std::expected<runtime_layout, initialization_error> {
  using fail = initialization_failure;
  auto layout = layout_for(config, true);
  if (!layout)
    return layout;
  if (!config.development_probe || smt.sibling_cpu < 0 ||
      smt.sibling_cpu >= CPU_SETSIZE || smt.sibling_cpu == config.cpu ||
      (smt.permits != 1 && smt.permits != 2))
    return std::unexpected(
        initialization_error{fail::invalid_configuration, runtime_field::cpu});
  if (!certified_siblings(config.cpu, smt.sibling_cpu))
    return std::unexpected(
        initialization_error{fail::unsupported, runtime_field::cpu});
  return layout;
}

auto runtime_detail::make_development_smt_runtime(
    runtime_config const &config, development_smt_config smt) noexcept
    -> std::expected<runtime_owner, initialization_error> {
  return state::make(config, {admission::mode::observe, {}, {}}, smt);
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
  auto const layout = development
                          ? development_smt_requirements(config, *development)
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
  auto const address = reinterpret_cast<std::uintptr_t>(backing.data());
  if (address % layout->alignment != 0)
    return std::unexpected(
        initialization_error{fail::misaligned_backing, runtime_field::backing});
  if (address > std::numeric_limits<std::uintptr_t>::max() - backing.size())
    return std::unexpected(
        initialization_error{fail::overflow, runtime_field::backing});
  if (overlaps(backing, &config, sizeof(config)) ||
      overlaps(backing, config.control, sizeof(*config.control)) ||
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
  development_smt_backing *smt = nullptr;
  if (development) {
    smt = std::construct_at(reinterpret_cast<development_smt_backing *>(
                                backing.data() + sizeof(state)),
                            development->permits, development->sibling_cpu);
  }
  control.state_ = std::construct_at(reinterpret_cast<state *>(backing.data()),
                                     config, control, policy, smt);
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

#include "fixture.hpp"
#include "platform.hpp"
#include "saturated_controller.hpp"
#include "saturated_kernels.hpp"
#include "state.hpp"

#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/resource.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace sf = sched_flow;
namespace dev = sf::runtime_detail;
namespace workers = sf::cpu::workers;
using cpu_fixture::require;
using cpu_fixture::tick;
using clock_type = cpu_fixture::clock;
using namespace std::chrono_literals;

namespace {
constexpr unsigned queue_depth = 32;
constexpr unsigned slot_count = queue_depth + 4;
constexpr std::size_t trace_capacity = 1'000'000;
constexpr unsigned root_bytes = 4096;

bool monotonic_mode = false;

auto now() noexcept -> tick {
  if (!monotonic_mode)
    return cpu_fixture::since(clock_type::time_point{});

  timespec stamp{};
  if (::clock_gettime(CLOCK_MONOTONIC, &stamp) != 0 || stamp.tv_sec < 0 ||
      stamp.tv_nsec < 0 || stamp.tv_nsec >= 1'000'000'000 ||
      stamp.tv_sec >
          (std::numeric_limits<tick>::max() - stamp.tv_nsec) / 1'000'000'000)
    std::_Exit(1);
  return static_cast<tick>(stamp.tv_sec) * 1'000'000'000 + stamp.tv_nsec;
}

auto integer(std::string_view text) -> unsigned {
  unsigned value{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  require(error == std::errc{} && end == text.data() + text.size(),
          "expected unsigned integer");

  return value;
}

struct core {
  int first;
  int second;
};

auto siblings() -> std::vector<core> {
  cpu_set_t allowed{};
  require(::sched_getaffinity(0, sizeof(allowed), &allowed) == 0,
          "cannot read effective affinity");

  std::vector<core> result;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (!CPU_ISSET(cpu, &allowed))
      continue;
    std::ifstream input("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                        "/topology/thread_siblings_list");

    std::string topology;
    if (!(input >> topology))
      continue;

    const auto comma = topology.find(',');
    const auto dash = topology.find('-');

    const auto separator = comma != std::string::npos ? comma : dash;
    if (separator == std::string::npos)
      continue;

    const auto first = integer(std::string_view(topology).substr(0, separator));
    const auto second =
        integer(std::string_view(topology).substr(separator + 1));
    if (first == static_cast<unsigned>(cpu) && second < CPU_SETSIZE &&
        second > first && (separator == comma || second == first + 1) &&
        CPU_ISSET(second, &allowed))
      result.push_back({cpu, static_cast<int>(second)});
  }
  return result;
}

constexpr tick legacy_offer_deadline = 10'000'000;
constexpr tick successor_offer_deadline = 4'000'000;
enum class drop_reason {
  publication_rejected,
  backlog_rejected,
  admission_timeout,
  cutoff
};

struct dropped_offer {
  std::uint64_t id;
  tick decided, attempted;
  drop_reason reason;
};

auto arrival(tick origin, std::uint64_t id, unsigned rate) noexcept -> tick {
  return origin + static_cast<tick>(id - 1) * 1'000'000'000 / rate;
}

bool vector_offer(std::uint64_t id, unsigned percent) noexcept {
  return (((id - 1) % 100) * percent) % 100 + percent >= 100;
}

struct event {
  std::uint64_t generation{}, offer{};
  std::uint64_t grant_sequence{}, settlement_sequence{};
  tick scheduled{}, settled{}, policy_sample{};
  tick submitted{}, accepted{}, dispatched{}, started{}, ended{}, retired{};
  int entry_cpu{-1}, exit_cpu{-1};
  int process_id{}, thread_id{}, thread_exit_id{};
  bool vector{}, valid{};
  unsigned phase{};
  std::size_t policy_observation_index{};
  std::uint64_t units{}, payload_input{}, payload_output{};
};

constexpr auto step(std::uint64_t input) noexcept -> std::uint64_t {
  return input * 6364136223846793005ULL + 1442695040888963407ULL;
}

// Exponentiate the affine recurrence modulo 2^64 independently of the loop.
auto expected(std::uint64_t seed, unsigned steps) noexcept -> std::uint64_t {
  std::uint64_t factor = 6364136223846793005ULL;

  std::uint64_t increment = 1442695040888963407ULL;

  while (steps != 0) {
    if (steps & 1U)
      seed = factor * seed + increment;

    increment *= factor + 1;
    factor *= factor;
    steps >>= 1;
  }

  return seed;
}

enum class workload {
  scalar,
  branch,
  avx2,
  avx512,
  chase,
  stream,
  mixed,
  phase,
  allocate_system,
  allocate_fixed,
  allocate_adaptive
};
constexpr std::array<std::string_view, 11> names{"scalar-integer",
                                                 "branch",
                                                 "avx2-fma",
                                                 "avx512-fma",
                                                 "pointer-chase",
                                                 "vector-stream",
                                                 "mixed",
                                                 "phase-switch",
                                                 "allocation-system",
                                                 "allocation-fixed-fallback",
                                                 "allocation-adaptive-local"};

auto parse_workload(std::string_view name) -> workload {
  const auto found = std::ranges::find(names, name);
  require(found != names.end(), "unknown workload");

  return static_cast<workload>(found - names.begin());
}

bool needs_memory(workload kind) noexcept {
  return kind == workload::chase || kind == workload::stream ||
         kind == workload::mixed || kind == workload::phase;
}

[[gnu::noinline]] auto branch_low(std::uint64_t input) noexcept
    -> std::uint64_t {
  return (input << 7U) ^ (input >> 3U) ^ 0xD6E8FEB86659FD93ULL;
}

[[gnu::noinline]] auto branch_high(std::uint64_t input) noexcept
    -> std::uint64_t {
  return (input >> 11U) ^ (input << 5U) ^ 0xA0761D6478BD642FULL;
}

auto branch_work(std::uint64_t input, unsigned steps) noexcept
    -> std::uint64_t {
  for (unsigned index = 0; index != steps; ++index) {
    if (input & 1U)
      input = branch_high(input);
    else
      input = branch_low(input);
  }

  return input;
}

auto branch_reference(std::uint64_t input, unsigned steps) noexcept
    -> std::uint64_t {
  for (unsigned index = 0; index != steps; ++index)
    input = input % 2 ? ((input / 2048) ^ (input * 32) ^ 0xA0761D6478BD642FULL)
                      : ((input * 128) ^ (input / 8) ^ 0xD6E8FEB86659FD93ULL);

  return input;
}

struct memory_work {
  std::unique_ptr<std::uint32_t, decltype([](void *p) { std::free(p); })> data;
  std::size_t elements{};
  std::uint32_t chase_expected{};

  memory_work(workload kind, std::size_t bytes, unsigned steps, unsigned seed) {
    if (!needs_memory(kind))
      return;

    void *base{};
    require(::posix_memalign(&base, 64, bytes) == 0,
            "cannot allocate aligned workload");
    data.reset(static_cast<std::uint32_t *>(base));

    elements = bytes / sizeof(std::uint32_t);
    if (kind == workload::stream) {
      for (std::size_t index = 0; index != elements; ++index)
        data.get()[index] = static_cast<std::uint32_t>(index % 256);

      return;
    }

    std::vector<std::uint32_t> shuffled(elements);
    std::iota(shuffled.begin(), shuffled.end(), 0U);

    std::mt19937 generator(seed);
    // Keep index zero as the start of the dependent walk.
    std::shuffle(shuffled.begin() + 1, shuffled.end(), generator);
    for (std::size_t index = 0; index + 1 < elements; ++index)
      data.get()[shuffled[index]] = shuffled[index + 1];

    data.get()[shuffled.back()] = 0;
    chase_expected = shuffled[steps % elements];
  }
};

auto stream_reference(std::size_t offset, std::size_t length) noexcept
    -> std::uint64_t {
  const auto prefix = [](std::uint64_t n) {
    const auto remainder = n % 256;
    return (n / 256) * 32640 + remainder * (remainder - 1) / 2;
  };

  return prefix(offset + length) - prefix(offset);
}

struct allocation_payload {
  std::uint64_t first, second;
};
static_assert(sizeof(allocation_payload) == 16);

struct slot {
  event item{};
  unsigned steps{};
  workload kind{};
  memory_work const *memory{};
  sf::memory::memory_resource *resource{};
  sf::memory::scheduler_resource *provenance_resource{};
  std::uint64_t slab{}, extent{}, system{}, allocation_failures{};
  saturated::vector_data const *input_vector{};
  saturated::vector_data output_vector{};
  std::size_t offset{};
  std::uint64_t input{}, output{};
  std::atomic<bool> done{}, dispatch_seen{};
  bool in_use{}, allocation_ok{}, thread_link{};
  std::uint64_t *permit_sequence{};

  auto publish(sf::runtime_control &control, tick open_loop_cutoff,
               tick offer_deadline) noexcept
      -> std::optional<workers::publication> {
    workers::work work{
        {sf::cpu::admission::service_class::normal,
         sf::cpu::kernels::maximum_charge,
         {}},
        item.vector ? workers::placement::vector : workers::placement::task,
        this,
        +[](void *context) noexcept {
          auto &self = *static_cast<slot *>(context);

          self.item.entry_cpu = ::sched_getcpu();
          if (self.thread_link) {
            self.item.process_id = ::getpid();
            self.item.thread_id = static_cast<int>(::syscall(SYS_gettid));
            if (self.item.process_id <= 0 || self.item.thread_id <= 0)
              std::_Exit(1);
          }
          self.item.started = now();

          switch (self.kind) {
          case workload::scalar: {
            auto value = self.input;
            for (unsigned index = 0; index != self.steps; ++index)
              value = step(value);

            self.output = value;

            break;
          }
          case workload::branch:
            self.output = branch_work(self.input, self.steps);

            break;
          case workload::avx2:
            saturated::fma256(*self.input_vector, self.output_vector,
                              self.steps);

            break;
          case workload::avx512:
            saturated::fma512(*self.input_vector, self.output_vector,
                              self.steps);

            break;
          case workload::chase: {
            std::uint32_t index{};

            const auto *const links = self.memory->data.get();
            for (unsigned visit = 0; visit != self.steps; ++visit)
              index = links[index];

            self.output = index;

            break;
          }
          case workload::stream: {
            const auto *const data = self.memory->data.get() + self.offset;
            self.output = saturated::stream256(data, self.steps);

            break;
          }
          case workload::allocate_system:
          case workload::allocate_adaptive:
          case workload::allocate_fixed: {
            auto value = self.input;

            for (unsigned index = 0; index != self.steps; ++index) {
              auto *p =
                  static_cast<allocation_payload *>(self.resource->try_allocate(
                      sizeof(allocation_payload), alignof(allocation_payload)));
              if (!p) {
                ++self.allocation_failures;
                self.allocation_ok = false;

                break;
              }

              const auto origin = self.provenance_resource
                                      ? self.provenance_resource->origin(p)
                                      : sf::memory::allocation_origin::system;
              switch (origin) {
              case sf::memory::allocation_origin::slab:
                ++self.slab;

                break;
              case sf::memory::allocation_origin::extent:
                ++self.extent;

                break;
              case sf::memory::allocation_origin::system:
                ++self.system;

                break;
              case sf::memory::allocation_origin::null:
                std::terminate();
              }

              const auto first = step(value);
              const auto second = step(first);
              p->first = first;
              p->second = second;
              self.allocation_ok &= p->first == first && p->second == second;
              value = p->second;
              self.resource->deallocate(p, sizeof(allocation_payload),
                                        alignof(allocation_payload));
              self.output = value;
            }

            break;
          }
          case workload::mixed:
          case workload::phase:
            std::terminate();
          }

          self.item.ended = now();
          if (self.thread_link) {
            self.item.thread_exit_id = static_cast<int>(::syscall(SYS_gettid));
            if (self.item.thread_exit_id != self.item.thread_id)
              std::_Exit(1);
          }
          self.item.exit_cpu = ::sched_getcpu();
        },
        +[](void *context, workers::outcome outcome) noexcept {
          auto &self = *static_cast<slot *>(context);

          self.item.valid = outcome == workers::outcome::value;
          self.item.retired = now();
          // fabric::turn drops the runtime slot before calling completion.
          self.done.store(true, std::memory_order_release);
        }};
    work.observer = {this,
                     +[](void *context, workers::work_transition transition,
                         sf::cpu::admission::traffic const &, std::size_t,
                         sf::cpu::admission::tick) noexcept {
                       auto &self = *static_cast<slot *>(context);

                       if (transition == workers::work_transition::dispatched) {
                         self.item.dispatched = now();
                         self.item.grant_sequence = ++*self.permit_sequence;
                         self.dispatch_seen.store(true,
                                                  std::memory_order_release);
                       }
                     },
                     +[](void *context) noexcept {
                       auto &self = *static_cast<slot *>(context);

                       self.item.settled = now();
                       self.item.settlement_sequence = ++*self.permit_sequence;
                     }};

    if (open_loop_cutoff) {
      // Timestamp the admission attempt after constructing its descriptor.
      item.submitted = now();
      if (item.submitted >= open_loop_cutoff ||
          item.submitted >= item.scheduled + offer_deadline)
        return {};
    }

    return dev::state::publish_pool(&control, work);
  }
};

struct cleanup_reclamation {
  void operator()(sf::memory::reclamation_domain *domain) const noexcept {
    if (!domain->finish())
      std::terminate();
  }
};

using controller = saturated::permit_controller;

struct limit_change {
  std::uint64_t sequence{};
  tick timestamp{};
  unsigned limit{};
  controller::reason reason{};
};

struct run_core {
  core pair;
  int auxiliary_cpu;
  workload kind;
  std::optional<workload> vector_kind;
  bool mixed_witness;
  bool thread_link;
  memory_work memory;
  memory_work vector_memory;
  sf::memory::system_resource system_resource;
  std::unique_ptr<sf::memory::adaptive_cache> adaptive_cache;
  std::shared_ptr<sf::memory::scheduler_resource> fixed_resource;
  std::uint64_t branch_expected{};
  saturated::vector_data input_vector{}, reference_vector{};
  sf::memory::root_account root;
  sf::memory::reclamation_domain reclamation;
  std::unique_ptr<sf::memory::reclamation_domain, cleanup_reclamation> reclaim;
  sf::runtime_control control;
  std::array<workers::slot, slot_count + 1> runtime_slots;
  std::uint64_t permit_sequence{};
  std::optional<controller> adaptive;
  std::array<limit_change, 300> changes{};
  std::size_t change_count{};
  std::array<controller::observation, 1200> windows{};
  std::size_t window_count{};
  unsigned vector_percent{};
  std::array<slot, slot_count> slots;
  std::unique_ptr<void, decltype([](void *p) { std::free(p); })> backing;
  std::optional<sf::runtime_owner> owner;
  std::vector<event> events;
  std::vector<dropped_offer> drops;
  std::uint64_t accepted{}, completed{}, failed{}, rejected{}, busy{},
      trace_loss{};
  std::uint64_t open_offers{}, overload{}, missed{};
  std::uint64_t slab{}, extent{}, system{}, allocation_failures{};
  std::uint64_t occupancy_checks{}, observed_limit{}, occupancy_violations{};
  unsigned next_slot{};
  tick next_occupancy_sample{};

  run_core(core selected, int helper_cpu, unsigned permits,
           workload selected_kind, std::size_t bytes, unsigned steps,
           unsigned seed, bool use_adaptive, unsigned ves_percent,
           bool witness_mixed, bool witness_thread,
           std::optional<workload> selected_vector)
      : pair(selected), auxiliary_cpu(helper_cpu), kind(selected_kind),
        vector_kind(selected_vector), mixed_witness(witness_mixed),
        thread_link(witness_thread),
        memory(vector_kind && ves_percent == 100 ? workload::scalar : kind,
               bytes, steps, seed),
        vector_memory(ves_percent ? vector_kind.value_or(workload::scalar)
                                  : workload::scalar,
                      bytes, steps, seed ^ 0x80000000U),
        vector_percent(ves_percent) {
    if (kind == workload::allocate_fixed) {
      fixed_resource = sf::memory::make_scheduler_resource();
      if (!fixed_resource->fixed_available())
        throw cpu_fixture::unsupported("fixed allocation resource unavailable");
    }
    if (kind == workload::allocate_adaptive) {
      sf::memory::adaptive_cache_options options;

      options.workers = 2;
      adaptive_cache = std::make_unique<sf::memory::adaptive_cache>(options);
      fixed_resource = adaptive_cache->shared_resource();
    }

    if (use_adaptive)
      adaptive.emplace(ves_percent);

    if (kind == workload::branch)
      branch_expected = branch_reference(step(seed), steps);
    if (kind == workload::avx2 || kind == workload::avx512 ||
        vector_kind == workload::avx2 || vector_kind == workload::avx512) {
      for (unsigned lane = 0; lane != saturated::lanes; ++lane) {
        input_vector[lane] = static_cast<float>(lane + 1) / 64.0f;

        auto value = input_vector[lane];
        for (unsigned repeat = 0; repeat != steps; ++repeat)
          value = std::fma(value, 0.999f, 0.002f);

        reference_vector[lane] = value;
      }
    }

    require(root.configure(root_bytes, 64, 1).has_value(),
            "cannot create root");
    require(reclamation.start({root_bytes, 1}).has_value(),
            "cannot start reclaim");
    reclaim.reset(&reclamation);
    events.reserve(trace_capacity);

    sf::runtime_config config{.agent_mode =
                                  sf::runtime_agent_mode::runtime_owned,
                              .cpu = pair.first,
                              .authorized_threads = 4,
                              .development_probe = true};

    const dev::development_smt_config trial{pair.second, permits, runtime_slots,
                                            helper_cpu};

    const auto layout = dev::development_smt_requirements(config, trial);
    if (!layout)
      throw cpu_fixture::unsupported("cannot certify runtime sibling pair");

    void *runtime_bytes{};
    require(
        ::posix_memalign(&runtime_bytes, layout->alignment, layout->bytes) == 0,
        "cannot allocate runtime backing");
    backing.reset(runtime_bytes);
    config.backing = {static_cast<std::byte *>(runtime_bytes), layout->bytes};
    config.storage = {&root, &reclamation};
    config.control = &control;

    if (adaptive_cache)
      config.worker_resources = adaptive_cache->workers();

    auto runtime = dev::make_development_smt_runtime(config, trial);
    if (!runtime) {
      const auto error = runtime.error();
      if (error.cause == sf::initialization_failure::unsupported ||
          (error.field == sf::runtime_field::native_io &&
           (error.native_status == EPERM || error.native_status == EACCES ||
            error.native_status == ENOSYS ||
            error.native_status == EOPNOTSUPP)))
        throw cpu_fixture::unsupported(
            "development runtime provider unavailable");
      throw std::runtime_error("cannot initialize the SMT runtime");
    }
    owner.emplace(std::move(*runtime));
  }

  ~run_core() {
    if (owner) {
      auto &runtime = **owner;

      runtime.request_shutdown(sf::shutdown_mode::drain);

      if (runtime.join() != sf::runtime_join::joined)
        std::_Exit(1);
    }
  }

  bool correct(slot const &task) const noexcept {
    switch (task.kind) {
    case workload::allocate_system:
    case workload::allocate_adaptive:
    case workload::allocate_fixed:
      return task.allocation_ok &&
             task.output == expected(task.input, task.steps * 2);
    case workload::scalar:
      return task.output == expected(task.input, task.steps);
    case workload::branch:
      return task.output == branch_expected;
    case workload::avx2:
    case workload::avx512:
      for (unsigned lane = 0; lane != saturated::lanes; ++lane)
        if (!std::isfinite(task.output_vector[lane]) ||
            std::abs(task.output_vector[lane] - reference_vector[lane]) > 1e-6f)
          return false;

      return true;
    case workload::chase:
      return task.output == task.memory->chase_expected;
    case workload::stream:
      return task.output == stream_reference(task.offset, task.steps);
    case workload::mixed:
    case workload::phase:
      return false;
    }

    return false;
  }

  void collect(slot &task) {
    if (!task.in_use || !task.done.load(std::memory_order_acquire))
      return;

    auto &item = task.item;

    const bool placement =
        (item.entry_cpu == pair.first || item.entry_cpu == pair.second) &&
        item.entry_cpu == item.exit_cpu;
    item.valid = item.valid && placement && correct(task);

    if (kind == workload::scalar || mixed_witness) {
      item.payload_input = task.kind == workload::chase ? 0 : task.input;
      item.payload_output = task.output;
    }

    ++completed;
    failed += !item.valid;
    slab += task.slab;
    extent += task.extent;
    system += task.system;
    allocation_failures += task.allocation_failures;

    if (adaptive && item.valid) {
      item.policy_observation_index = window_count;
      const auto phase = kind == workload::phase ? item.phase : 0U;
      item.policy_sample = adaptive
                               ->record(item.vector, phase, item.submitted,
                                        item.retired, item.units)
                               .value_or(0);
    }

    if (events.size() == trace_capacity)
      ++trace_loss;
    else
      events.push_back(item);

    task.in_use = false;
  }

  void drop(tick decided, drop_reason reason, tick attempted = 0) {
    drops.push_back({open_offers, decided, attempted, reason});
    rejected += reason == drop_reason::publication_rejected;
    overload += reason == drop_reason::backlog_rejected;
    missed += reason == drop_reason::admission_timeout ||
              reason == drop_reason::cutoff;
  }

  void refill(unsigned vector_percent, unsigned steps, tick origin, tick start,
              tick cutoff, unsigned seed, unsigned offered_rate,
              tick offer_deadline) {
    unsigned pending{};

    for (auto &task : slots) {
      collect(task);

      pending += task.in_use;
    }

    const auto scheduled =
        offered_rate ? arrival(origin, open_offers + 1, offered_rate) : 0;
    if (offered_rate) {
      const auto current = now();
      if (current < scheduled || current >= cutoff || scheduled >= cutoff)
        return;

      ++open_offers;

      if (current >= scheduled + offer_deadline) {
        drop(current, drop_reason::admission_timeout);
        return;
      }
      if (pending == queue_depth) {
        drop(current, drop_reason::backlog_rejected);
        return;
      }
    }

    while (pending < queue_depth) {
      auto &task = slots[next_slot];
      next_slot = (next_slot + 1) % slots.size();

      if (task.in_use)
        continue;

      const auto submitted = now();
      if (submitted >= cutoff) {
        if (offered_rate)
          drop(cutoff, drop_reason::cutoff);

        return;
      }
      if (offered_rate && submitted >= scheduled + offer_deadline) {
        drop(submitted, drop_reason::admission_timeout);
        return;
      }

      const auto id = accepted + 1;
      const auto offer = offered_rate ? open_offers : id;
      const auto phase_stamp = offered_rate ? scheduled : submitted;
      task.item = {.generation = id,
                   .offer = offer,
                   .scheduled = offered_rate ? scheduled : submitted,
                   .submitted = submitted,
                   .vector = vector_offer(offer, vector_percent),
                   .phase = phase_stamp < start
                                ? 0U
                                : static_cast<unsigned>((phase_stamp - start) /
                                                        5'000'000'000ULL)};
      task.thread_link = thread_link;

      const auto vector_offers = offer * vector_percent / 100;

      const auto class_offer =
          task.item.vector ? vector_offers : offer - vector_offers;

      task.kind = task.item.vector ? vector_kind.value_or(kind) : kind;
      if (task.kind == workload::mixed)
        task.kind =
            vector_kind
                ? (((class_offer - 1) / 4) % 2 ? workload::chase
                                               : workload::scalar)
                : (task.item.vector ? workload::chase : workload::scalar);

      if (kind == workload::phase)
        task.kind = task.item.phase % 2 ? workload::chase : workload::scalar;

      task.steps = steps;
      task.item.units = steps;

      if (task.kind == workload::avx2 || task.kind == workload::avx512)
        task.item.units *= saturated::lanes;

      if (vector_kind)
        task.item.units = 1;

      task.input = step(task.kind == workload::branch
                            ? seed
                            : (vector_kind ? class_offer : offer) + seed);
      task.input_vector = &input_vector;
      task.permit_sequence = &permit_sequence;
      task.memory = vector_kind && task.item.vector ? &vector_memory : &memory;
      task.resource =
          fixed_resource
              ? static_cast<sf::memory::memory_resource *>(fixed_resource.get())
              : &system_resource;
      task.offset = task.kind == workload::stream
                        ? task.input % (task.memory->elements - steps + 1)
                        : 0;
      task.provenance_resource = fixed_resource.get();
      task.slab = task.extent = task.system = task.allocation_failures = 0;
      task.allocation_ok = true;
      task.done.store(false, std::memory_order_relaxed);
      task.dispatch_seen.store(false, std::memory_order_relaxed);

      const auto status =
          task.publish(control, offered_rate ? cutoff : 0, offer_deadline);
      if (!status) {
        if (task.item.submitted >= cutoff)
          drop(cutoff, drop_reason::cutoff);
        else
          drop(task.item.submitted, drop_reason::admission_timeout);

        return;
      }
      if (status == workers::publication::busy) {
        ++busy;

        if (offered_rate)
          drop(now(), drop_reason::publication_rejected, task.item.submitted);

        return;
      }
      if (status != workers::publication::accepted) {
        if (offered_rate)
          drop(now(), drop_reason::publication_rejected, task.item.submitted);
        else
          ++rejected;

        return;
      }

      task.item.accepted = now();
      task.in_use = true;
      ++accepted;
      ++pending;

      if (offered_rate)
        return;
    }
  }

  void steer(tick current, unsigned phase) {
    if (!adaptive)
      return;

    std::array<bool, 2> queued{};

    for (auto const &task : slots)
      if (task.in_use && !task.dispatch_seen.load(std::memory_order_acquire))
        queued[task.item.vector] = true;

    const bool backlog = (vector_percent == 100 || queued[0]) &&
                         (vector_percent == 0 || queued[1]);

    const auto request = adaptive->observe(current, phase, backlog);
    if (const auto window = adaptive->take_observation()) {
      require(window_count < windows.size(),
              "observation trace capacity exceeded");
      windows[window_count++] = *window;
    }

    if (!request)
      return;

    require(change_count < changes.size(),
            "permit transition trace capacity exceeded");
    changes[change_count].reason = request->why;
    require(dev::set_development_smt_limit(
                *owner, request->limit, this,
                +[](void *context, unsigned limit) noexcept {
                  auto &self = *static_cast<run_core *>(context);

                  auto &event = self.changes[self.change_count++];

                  event.timestamp = now();
                  event.sequence = ++self.permit_sequence;
                  event.limit = limit;
                }),
            "adaptive permit limit change failed");
    adaptive->applied(changes[change_count - 1].timestamp, *request);
  }

  void observe(unsigned permits, tick current) {
    if (current < next_occupancy_sample)
      return;

    next_occupancy_sample = current + 100'000;

    if (const auto usage = dev::observe_development_smt(*owner)) {
      ++occupancy_checks;
      observed_limit += usage->active_permits == usage->permit_limit;
      occupancy_violations += adaptive
                                  ? usage->active_permits > 2 ||
                                        usage->permit_limit != adaptive->limit()
                                  : usage->active_permits > permits ||
                                        usage->permit_limit != permits;
    }
  }

  void drain() {
    auto &runtime = **owner;

    runtime.request_shutdown(sf::shutdown_mode::drain);

    for (auto &task : slots)
      collect(task);
  }

  void join() {
    require((**owner).join() == sf::runtime_join::joined,
            "cannot join runtime");
    const auto usage = dev::observe_development_smt(*owner);
    require(usage && usage->active_permits == 0, "core permits remain active");
    require(usage->auxiliary_cpu == auxiliary_cpu,
            "runtime helper affinity metadata mismatch");
    owner.reset();
    require(control.idle(), "runtime control still referenced");
  }
};

void print(run_core const &runtime, tick origin, tick start, tick end,
           unsigned rate, bool scalar_witness, bool mixed_witness,
           bool thread_link) {
  std::cout << "{\"type\":\"core\",\"primary\":" << runtime.pair.first
            << ",\"peer\":" << runtime.pair.second
            << ",\"auxiliary_cpu\":" << runtime.auxiliary_cpu
            << ",\"accepted\":" << runtime.accepted
            << ",\"completed\":" << runtime.completed
            << ",\"failed\":" << runtime.failed
            << ",\"rejected\":" << runtime.rejected
            << ",\"overload\":" << runtime.overload
            << ",\"missed\":" << runtime.missed << ",\"busy\":" << runtime.busy
            << ",\"footprint_bytes\":"
            << (runtime.memory.elements + runtime.vector_memory.elements) *
                   sizeof(std::uint32_t)
            << ",\"trace_loss\":" << runtime.trace_loss
            << ",\"permit_events\":" << runtime.permit_sequence
            << ",\"occupancy_checks\":" << runtime.occupancy_checks
            << ",\"occupancy_at_limit\":" << runtime.observed_limit
            << ",\"occupancy_violations\":" << runtime.occupancy_violations;
  if (runtime.vector_kind)
    std::cout << ",\"ves_percent\":" << runtime.vector_percent;

  if (runtime.kind == workload::allocate_system ||
      runtime.kind == workload::allocate_adaptive ||
      runtime.kind == workload::allocate_fixed)
    std::cout << ",\"allocation_provenance\":{\"slab\":" << runtime.slab
              << ",\"extent\":" << runtime.extent
              << ",\"system\":" << runtime.system << ",\"successes\":"
              << runtime.slab + runtime.extent + runtime.system
              << ",\"failures\":" << runtime.allocation_failures << "}";

  if (runtime.adaptive_cache) {
    auto const usage = runtime.adaptive_cache->usage();

    std::cout << ",\"adaptive_cache\":{\"committed\":" << usage.committed
              << ",\"cached_or_reserved\":" << usage.cached_or_reserved
              << ",\"debt\":" << usage.debt << "}";
  }

  if (mixed_witness) {
    std::cout << ",\"mixed_cycle\":[";

    std::uint32_t current{};
    for (std::size_t i = 0; i != runtime.memory.elements; ++i) {
      std::cout << (i ? "," : "") << current;
      current = runtime.memory.data.get()[current];
    }

    require(current == 0, "mixed cycle did not close");

    std::cout << ']';
  }

  std::cout << "}\n";

  constexpr std::array<std::string_view, 4> reasons{
      "explore", "guard_failed", "phase_reset", "insufficient"};
  for (auto const &change :
       std::span(runtime.changes).first(runtime.change_count)) {
    std::cout << "{\"type\":\"limit\",\"core\":" << runtime.pair.first
              << ",\"sequence\":" << change.sequence
              << ",\"timestamp_ns\":" << change.timestamp
              << ",\"limit\":" << change.limit << ",\"reason\":\""
              << reasons[static_cast<std::size_t>(change.reason)] << "\"}\n";
  }

  for (auto const &window :
       std::span(runtime.windows).first(runtime.window_count)) {
    std::cout << "{\"type\":\"control_window\",\"core\":" << runtime.pair.first
              << ",\"start_ns\":" << window.start
              << ",\"observed_ns\":" << window.completed_at
              << ",\"phase\":" << window.phase << ",\"limit\":" << window.limit
              << ",\"units\":" << window.units
              << ",\"ts_samples\":" << window.samples[0]
              << ",\"ves_samples\":" << window.samples[1]
              << ",\"ts_p99_ns\":" << window.p99[0]
              << ",\"ves_p99_ns\":" << window.p99[1] << std::boolalpha
              << ",\"backlog\":" << window.backlog
              << ",\"eligible\":" << window.eligible
              << ",\"overflow\":" << window.overflow
              << ",\"usable\":" << window.usable
              << ",\"retained\":" << window.retained << ",\"guard_cohort\":";

    if (window.guard) {
      auto const &guard = *window.guard;

      std::cout << "{\"start_ns\":" << guard.start
                << ",\"units\":" << guard.units
                << ",\"ts_samples\":" << guard.samples[0]
                << ",\"ves_samples\":" << guard.samples[1]
                << ",\"ts_p99_ns\":" << guard.p99[0]
                << ",\"ves_p99_ns\":" << guard.p99[1] << '}';
    } else {
      std::cout << "null";
    }

    std::cout << "}\n";
  }

  constexpr std::array<std::string_view, 4> dispositions{
      "publication_rejected", "backlog_rejected", "admission_timeout",
      "cutoff"};
  for (auto const &item : runtime.drops) {
    std::cout << "{\"type\":\"offer_drop\",\"core\":" << runtime.pair.first
              << ",\"offer\":" << item.id << ",\"class\":\""
              << (vector_offer(item.id, runtime.vector_percent) ? "ves" : "ts")
              << "\",\"scheduled_ns\":" << arrival(origin, item.id, rate)
              << ",\"decided_ns\":" << item.decided
              << ",\"attempted_ns\":" << item.attempted << ",\"disposition\":\""
              << dispositions[static_cast<std::size_t>(item.reason)] << "\"}\n";
  }

  for (auto const &item : runtime.events) {
    std::cout << "{\"type\":\"task\",\"core\":" << runtime.pair.first
              << ",\"generation\":" << item.generation << ",\"class\":\""
              << (item.vector ? "ves" : "ts") << '"'
              << ",\"offer\":" << item.offer
              << ",\"scheduled_ns\":" << item.scheduled
              << ",\"submitted_ns\":" << item.submitted
              << ",\"accepted_ns\":" << item.accepted
              << ",\"dispatched_ns\":" << item.dispatched
              << ",\"grant_sequence\":" << item.grant_sequence
              << ",\"settlement_sequence\":" << item.settlement_sequence
              << ",\"settled_ns\":" << item.settled
              << ",\"started_ns\":" << item.started
              << ",\"ended_ns\":" << item.ended
              << ",\"retired_ns\":" << item.retired
              << ",\"entry_cpu\":" << item.entry_cpu
              << ",\"exit_cpu\":" << item.exit_cpu
              << ",\"phase\":" << item.phase << ",\"measured_units\":"
              << (item.valid && start <= item.retired && item.retired < end
                      ? item.units
                      : 0)
              << ",\"valid\":" << std::boolalpha << item.valid;
    if (scalar_witness || mixed_witness)
      std::cout << ",\"payload_input\":" << item.payload_input
                << ",\"payload_output\":" << item.payload_output;

    if (thread_link)
      std::cout << ",\"thread_pid\":" << item.process_id
                << ",\"thread_tid\":" << item.thread_id
                << ",\"thread_exit_tid\":" << item.thread_exit_id;

    if (runtime.adaptive) {
      std::cout << ",\"policy_observation_index\":"
                << item.policy_observation_index;
      if (item.policy_sample)
        std::cout << ",\"policy_sample_ns\":" << item.policy_sample;
    }

    std::cout << "}\n";
  }
}

struct contention {
  static constexpr std::size_t footprint = 64 * 1024 * 1024;
  int cpu;
  unsigned rate;
  std::atomic<bool> ready{}, placed{};
  std::uint64_t touched_lines{};
  bool migrated{};
  std::jthread thread;

  contention(int selected_cpu, unsigned mib_per_second)
      : cpu(selected_cpu), rate(mib_per_second),
        thread([this](std::stop_token stop) {
          cpu_fixture::observations affinity;
          if (!affinity.pin(cpu)) {
            ready.store(true, std::memory_order_release);
            return;
          }
          // Allocate and first-touch on the traffic CPU before warmup.
          std::vector<std::uint64_t> buffer(footprint / sizeof(std::uint64_t));
          auto *const observed =
              static_cast<volatile std::uint64_t *>(buffer.data());

          unsigned cursor{};

          constexpr auto lines = footprint / 64;

          const auto batch =
              static_cast<std::uint64_t>(rate) * 1024 * 1024 / 64 / 100;
          placed.store(true, std::memory_order_relaxed);
          ready.store(true, std::memory_order_release);

          auto next = clock_type::now();

          while (!stop.stop_requested()) {
            migrated |= ::sched_getcpu() != cpu;

            for (std::uint64_t line = 0; line != batch; ++line) {
              observed[static_cast<std::size_t>(cursor) * 8] =
                  touched_lines + line;
              cursor = (cursor + 1) % lines;
            }

            touched_lines += batch;
            next += 10ms;
            next = std::max(next, clock_type::now());
            std::this_thread::sleep_until(next);
          }

          migrated |= ::sched_getcpu() != cpu;
        }) {
    const auto deadline = clock_type::now() + 10s;
    while (!ready.load(std::memory_order_acquire)) {
      require(clock_type::now() < deadline,
              "background traffic setup timed out");

      std::this_thread::yield();
    }

    require(placed.load(std::memory_order_relaxed),
            "cannot pin background traffic");
  }

  void stop() {
    thread.request_stop();
    thread.join();
  }
};

auto run(unsigned count, unsigned permits, unsigned vector_percent,
         unsigned warmup, unsigned seconds, unsigned steps, workload kind,
         unsigned footprint_kib, unsigned seed, unsigned offered_rate,
         unsigned contention_rate, bool use_adaptive, bool successor,
         bool mixed_witness, bool thread_link,
         std::optional<workload> vector_kind, std::string_view placement_mode)
    -> int {
  const bool matrix = !placement_mode.empty();
  const bool separate = placement_mode == "matrix-separate";
  const bool isolated_ts = placement_mode == "matrix-isolated-ts";
  const bool isolated_peer = placement_mode == "matrix-isolated-ves-peer";
  const bool isolated_ves =
      placement_mode == "matrix-isolated-ves" || isolated_peer;

  require(!matrix || (vector_kind && count == (separate ? 2U : 1U) &&
                      vector_percent == 50 && contention_rate == 0),
          "invalid matrix workload, core count, class ratio, or background "
          "traffic");

  require(!successor || offered_rate != 0,
          "successor-v1 requires open-loop offers");
  require(!mixed_witness || (successor && !use_adaptive &&
                             kind == workload::mixed && footprint_kib == 16),
          "mixed witness requires fixed mixed 16 KiB workload");
  const tick offer_deadline =
      successor ? successor_offer_deadline : legacy_offer_deadline;

  require(count == 1 || count == 2 || count == 4 || count == 7 || count == 8,
          "expected 1, 2, 4, 7 or 8 cores");

  require(permits == 1 || permits == 2, "expected fixed1 or fixed2");

  require(vector_percent <= 100 && vector_percent % 25 == 0,
          "expected 0–100 VES in steps of 25");

  require(seconds >= 1 && seconds <= 120 && steps != 0,
          "invalid duration or work size");
  require(warmup <= 10 && steps <= 10'000'000, "warmup or work size too large");

  require(offered_rate <= 100'000,
          "offered rate must be at most 100000 per core");

  if (use_adaptive && kind == workload::mixed && !vector_kind)
    throw cpu_fixture::unsupported(
        "adaptive mixed-work normalization is unavailable");

  const bool per_core = footprint_kib == 16 || footprint_kib == 512;
  require(!(needs_memory(kind) || (vector_kind && needs_memory(*vector_kind)))
              ? footprint_kib == 0
              : per_core || footprint_kib == 32768 || footprint_kib == 98304 ||
                    footprint_kib == 196608 || footprint_kib == 524288 ||
                    footprint_kib == 2097152,
          "unsupported footprint in KiB");

  const auto pairs = siblings();

  const bool shared = count == 8;

  require(contention_rate <= 4096 && (!shared || contention_rate == 0),
          "background traffic requires a separate coordinator core and at most "
          "4096 MiB/s");
  if (pairs.size() < (matrix ? 3U : count + !shared))
    throw cpu_fixture::unsupported("not enough effective physical-core pairs");

  const auto control_pair = pairs[matrix ? 2 : shared ? 0 : count];

  const int coordinator = control_pair.first;
  const int helper_cpu =
      shared || contention_rate ? coordinator : control_pair.second;

  std::vector<std::unique_ptr<run_core>> cores;

  const auto lines = static_cast<std::size_t>(footprint_kib) * 16;

  cpu_set_t original{};
  require(::sched_getaffinity(0, sizeof(original), &original) == 0,
          "cannot read affinity");

  for (unsigned index = 0; index != count; ++index) {
    const auto pair = pairs[isolated_peer ? 1 : index];

    unsigned core_percent = vector_percent;
    if (isolated_ts || (separate && index == 0))
      core_percent = 0;
    if (isolated_ves || (separate && index == 1))
      core_percent = 100;

    const auto bytes =
        (matrix || per_core ? lines : lines / count + (index < lines % count)) *
        64;

    require((kind != workload::stream && vector_kind != workload::stream) ||
                steps <= bytes / sizeof(std::uint32_t),
            "stream work exceeds per-core footprint");
    for (auto selected : {kind, vector_kind.value_or(workload::scalar)}) {
      if (selected != workload::avx2 && selected != workload::avx512)
        continue;

      for (int cpu : {pair.first, pair.second}) {
        const auto capability = sf::cpu::kernels::pin_worker(cpu);

        const auto isa = selected == workload::avx2
                             ? sf::cpu::vector_isa::avx2_fma
                             : sf::cpu::vector_isa::avx512f;
        if (!capability || !sf::cpu::kernels::supported(*capability, isa))
          throw cpu_fixture::unsupported(
              "requested FMA ISA or OS extended state unavailable");
      }

      require(::sched_setaffinity(0, sizeof(original), &original) == 0,
              "cannot restore affinity");
    }

    cores.push_back(std::make_unique<run_core>(
        pair, helper_cpu, permits, kind, bytes, steps,
        matrix ? seed : seed + index, use_adaptive, core_percent, mixed_witness,
        thread_link, vector_kind));
  }

  std::optional<contention> background;
  if (contention_rate)
    background.emplace(pairs[count].second, contention_rate);

  cpu_fixture::observations placement;
  require(placement.pin(coordinator), "cannot pin coordinator");

  const auto offered_count =
      static_cast<std::uint64_t>(warmup + seconds) * offered_rate;

  require(offered_count <= trace_capacity,
          "open-loop schedule exceeds trace capacity");
  for (auto const &runtime : cores)
    runtime->drops.reserve(offered_count);

  const auto origin = now();
  const auto start = origin + static_cast<tick>(warmup) * 1'000'000'000;
  const auto end = start + static_cast<tick>(seconds) * 1'000'000'000;

  for (auto const &runtime : cores)
    if (runtime->adaptive)
      runtime->adaptive->begin(start);
  for (auto current = now(); current < end; current = now()) {
    for (unsigned index = 0; index != cores.size(); ++index) {
      auto &runtime = *cores[index];
      runtime.refill(runtime.vector_percent, steps, origin, start, end,
                     matrix ? seed : seed + index, offered_rate,
                     offer_deadline);

      const auto sampled = now();
      if (sampled >= start && sampled < end) {
        runtime.observe(permits, sampled);
        const auto phase =
            kind == workload::phase
                ? static_cast<unsigned>((sampled - start) / 5'000'000'000)
                : 0U;
        runtime.steer(sampled, phase);
      }
    }
  }

  if (background)
    background->stop();

  // Exit directly on a drain failure: destroying a live owner would block
  // indefinitely and destroy storage still referenced by its workers.
  const auto deadline = clock_type::now() + 10s;

  for (auto const &runtime : cores) {
    runtime->drain();
  }

  for (;;) {
    bool drained = true;

    for (auto const &runtime : cores) {
      for (auto &task : runtime->slots)
        runtime->collect(task);

      drained &= runtime->accepted == runtime->completed;
    }

    if (drained)
      break;

    if (clock_type::now() >= deadline) {
      std::cerr << "runtime drain timed out\n";

      std::_Exit(1);
    }

    std::this_thread::yield();
  }

  for (auto const &runtime : cores) {
    runtime->join();

    while (runtime->open_offers < offered_count) {
      ++runtime->open_offers;

      runtime->drop(end, drop_reason::cutoff);
    }
  }

  placement.sample();
  placement.verify(coordinator);

  const bool scalar_witness =
      successor && !use_adaptive && kind == workload::scalar && !vector_kind;

  std::cout << "{\"type\":\"trial\",\"scope\":\"development-only\",\"release_"
               "score\":null"
            << (use_adaptive ? ",\"controller_observation_version\":2" : "")
            << (successor ? ",\"open_loop_version\":1" : "")
            << (scalar_witness ? ",\"scalar_payload_version\":1" : "")
            << (mixed_witness ? ",\"mixed_payload_version\":1" : "");
  if (thread_link)
    std::cout
        << ",\"thread_link_version\":1,\"thread_clock\":\"CLOCK_MONOTONIC\""
        << ",\"thread_pid\":" << ::getpid();

  std::cout << ",\"mode\":\""
            << (offered_rate                    ? "open-loop"
                : warmup == 10 && seconds >= 30 ? "saturation"
                                                : "smoke")
            << '"' << ",\"policy\":\""
            << (use_adaptive   ? "adaptive"
                : permits == 1 ? "fixed1"
                               : "fixed2")
            << "\",\"workload\":\"" << names[static_cast<std::size_t>(kind)];
  if (vector_kind)
    std::cout << '+' << names[static_cast<std::size_t>(*vector_kind)];

  std::cout << '"';
  if (matrix)
    std::cout << ",\"placement_mode\":\"" << placement_mode << '"';

  std::cout << ",\"seed\":" << seed << ",\"footprint_kib\":" << footprint_kib
            << ",\"steps\":" << steps << ",\"ves_percent\":" << vector_percent
            << ",\"offered_per_core_per_second\":" << offered_rate
            << ",\"offer_deadline_ns\":" << (offered_rate ? offer_deadline : 0)
            << ",\"origin_ns\":" << origin << ",\"start_ns\":" << start
            << ",\"end_ns\":" << end
            << ",\"background_mib_per_second\":" << contention_rate
            << ",\"background_cpu\":" << (background ? background->cpu : -1)
            << ",\"background_modeled_bytes\":"
            << (background ? background->touched_lines * 64 : 0)
            << ",\"background_migrated\":" << std::boolalpha
            << (background && background->migrated)
            << ",\"coordinator\":" << coordinator
            << ",\"coordinator_shared\":" << std::boolalpha << shared
            << ",\"coordinator_verified\":" << placement.verified << "}\n";
  bool valid = placement.verified && (!background || !background->migrated);

  for (auto const &runtime : cores) {
    print(*runtime, origin, start, end, offered_rate, scalar_witness,
          mixed_witness, thread_link);
    valid &= runtime->failed == 0 && runtime->trace_loss == 0 &&
             runtime->occupancy_violations == 0 &&
             runtime->occupancy_checks != 0 &&
             (offered_rate ||
              (runtime->observed_limit != 0 && runtime->rejected == 0));
  }

  return valid ? 0 : 1;
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(argc == 7 || (argc >= 10 && argc <= 13),
            "usage: sched-flow-saturated-smt CORES POLICY VES_PERCENT WARMUP_S "
            "MEASURE_S STEPS [WORKLOAD FOOTPRINT_KIB SEED [OFFERED_PER_CORE_S "
            "[BACKGROUND_MIB_S [successor-v1]]]]");

    const std::string_view policy{argv[2]};
    const bool adaptive = policy == "adaptive";
    require(adaptive || policy == "fixed1" || policy == "fixed2",
            "unknown policy");

    const std::string_view variant = argc == 13 ? argv[12] : "";

    constexpr std::array matrix_modes{
        "matrix-siblings", "matrix-separate", "matrix-isolated-ts",
        "matrix-isolated-ves", "matrix-isolated-ves-peer"};
    const bool matrix =
        std::ranges::find(matrix_modes, variant) != matrix_modes.end();
    const bool successor = argc == 13 && !matrix;
    const bool thread_link =
        successor && std::string_view{argv[12]} == "successor-mixed-tid-v1";
    const bool mixed_witness =
        successor &&
        (std::string_view{argv[12]} == "successor-mixed-v1" || thread_link);
    require(!successor || std::string_view{argv[12]} == "successor-v1" ||
                mixed_witness,
            "unknown open-loop version");

    monotonic_mode = thread_link;

    const std::string_view name = argc >= 10 ? argv[7] : "scalar-integer";
    const auto separator = name.find('+');
    const auto kind = parse_workload(name.substr(0, separator));

    std::optional<workload> vector_kind;
    if (separator != std::string_view::npos) {
      vector_kind = parse_workload(name.substr(separator + 1));
      require(kind <= workload::mixed && *vector_kind <= workload::mixed &&
                  !mixed_witness,
              "unsupported workload pair or legacy payload witness");
      require(kind != workload::branch && vector_kind != workload::branch,
              "branch work is unavailable in workload pairs");
    }

    return run(integer(argv[1]), policy == "fixed2" ? 2U : 1U, integer(argv[3]),
               integer(argv[4]), integer(argv[5]), integer(argv[6]), kind,
               argc >= 10 ? integer(argv[8]) : 0,
               argc >= 10 ? integer(argv[9]) : 42,
               argc >= 11 ? integer(argv[10]) : 0,
               argc >= 12 ? integer(argv[11]) : 0, adaptive, successor,
               mixed_witness, thread_link, vector_kind, matrix ? variant : "");
  } catch (cpu_fixture::unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

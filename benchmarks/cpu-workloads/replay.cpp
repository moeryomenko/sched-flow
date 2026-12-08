#include "fixture.hpp"
#include "producer_diag.hpp"

#include <sched-flow/runtime.hpp>

#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <sys/resource.h>
#include <thread>

namespace {
namespace sf = sched_flow;
namespace fl = sf::flow;
namespace mem = sf::memory;
using namespace cpu_fixture;
using namespace std::chrono_literals;

constexpr auto max_elements = 1U << 25U;
constexpr auto max_offers = 256U;
constexpr std::size_t affine_elements = 4096;
constexpr auto fixed_profile = sf::runtime_fixed_cpu_profile{
    {1'000'000, 1'000'000, 1'000'000, 1'000'000}, {514, 257, 64, 64}};
constexpr sf::runtime_prefetch_config adaptive_profile{10ms, 30ms,  70ms, 2us,
                                                       2us,  100us, 3};

auto number(std::string_view text) -> int {
  int value{};

  const auto end = std::to_address(text.end());
  const auto result =
      std::from_chars(std::to_address(text.begin()), end, value);
  require(result.ec == std::errc{} && result.ptr == end, "invalid number");

  return value;
}

struct configuration {
  int cpu;
  int producer;
  int sibling;
  std::string_view admission;
  std::string_view prefetch;
  std::string_view cache;
  std::string_view load;
  int line_bytes;

  explicit configuration(char **args)
      : cpu(number(args[1])), producer(number(args[2])),
        sibling(number(args[3])), admission(args[4]), prefetch(args[5]),
        cache(args[6]), load(args[7]), line_bytes(number(args[8])) {
    if ((admission != "observe" && admission != "fixed") ||
        (prefetch != "demand" && prefetch != "next" &&
         prefetch != "adaptive-next") ||
        (cache != "cold" && cache != "warm") ||
        (load != "none" && load != "parked" && load != "sibling-ts"))
      throw unsupported("unknown or unimplemented profile");

    require(cpu >= 0 && producer >= 0 && cpu != producer &&
                ((load == "none" && sibling == -1) ||
                 (load != "none" && sibling >= 0 && sibling != cpu &&
                  sibling != producer)) &&
                line_bytes >= 4 && line_bytes <= 1024 &&
                std::has_single_bit(static_cast<unsigned>(line_bytes)),
            "invalid placement or cache geometry");
  }
};

struct segment {
  std::optional<tick> eligible, dispatch, start, end;
  sf::runtime_cpu_charge charge{};
};

// Producer and execution lane write separate fields. They are read after join.
struct offer {
  tick planned{};
  std::string kind;
  std::array<word, max_chains> positions{}, expected{};
  clock::time_point origin{};
  std::optional<tick> submit, decision;
  std::optional<fl::flow_handle> accepted;
  std::optional<fl::flow_error> rejected;
  std::optional<tick> finish;
  fl::flow_handle delivered{};
  unsigned callbacks{};
  bool success{};
  bool task_permit_sampled{};
  std::optional<tick> accept, reject, ready, terminal, release, delivery;
  std::array<segment, 8> segments{};
  std::size_t segment_count{};
};

struct ledger {
  tick window{}, pause{};
  word seed{};
  std::size_t size{}, chains{}, hops{}, hold{};
  std::vector<offer> offers;
};

auto diagnostic_fixture_hash(ledger const &input) -> std::uint64_t {
  std::uint64_t hash = 14695981039346656037ULL;

  const auto append = [&hash](std::uint64_t value) {
    for (unsigned byte = 0; byte != 8; ++byte) {
      hash = (hash ^ (value & 0xffU)) * 1099511628211ULL;
      value >>= 8U;
    }
  };
  append(input.window);
  append(input.pause);
  append(input.seed);
  append(input.size);
  append(input.chains);
  append(input.hops);
  append(input.hold);

  append(input.offers.size());
  for (auto const &item : input.offers) {
    append(item.planned);

    append(item.kind.size());
    for (unsigned char ch : item.kind)
      append(ch);

    for (auto position : std::span{item.positions}.first(input.chains))
      append(position);
  }

  return hash;
}

auto read_ledger() -> ledger {
  ledger input;

  std::size_t count{};
  require(static_cast<bool>(std::cin >> input.window >> input.seed >>
                            input.size >> input.chains >> input.hops >> count >>
                            input.hold >> input.pause) &&
              input.window > 0 && input.window <= max_window &&
              input.size >= 2 && input.size <= max_elements &&
              input.chains >= 1 && input.chains <= max_chains &&
              input.hops >= 1 && input.hops <= 64 && count > 0 &&
              count <= max_offers && input.hold <= count && input.pause >= 0 &&
              input.pause <= input.window + 10'000'000,
          "invalid fixture bounds");
  input.offers.resize(count);

  tick previous{};

  for (std::size_t index = 0; index != count; ++index) {
    auto &item = input.offers[index];

    std::size_t id{};

    require(static_cast<bool>(std::cin >> id >> item.planned >> item.kind) &&
                id == index && previous <= item.planned &&
                item.planned < input.window &&
                (item.kind == "ts" || item.kind == "ves" ||
                 item.kind == "affine" || item.kind == "background"),
            "invalid offer row");
    for (auto &position : std::span{item.positions}.first(input.chains))
      require(static_cast<bool>(std::cin >> position) && position < input.size,
              "invalid start position");

    require(item.kind != "affine" ||
                (input.size >= affine_elements &&
                 item.positions.front() <= input.size - affine_elements),
            "invalid affine window");
    previous = item.planned;
  }

  std::string extra;
  require(!(std::cin >> extra) && std::cin.eof(), "extra fixture input");

  return input;
}

struct reclamation {
  mem::reclamation_domain domain;
  reclamation() {
    require(domain.start({0, 1}).has_value(), "could not start reclamation");
  }
  ~reclamation() {
    if (!domain.finish())
      std::abort();
  }
};

// Keep the runtime and backing live on all paths until its lanes retire.
struct runtime_session {
  std::array<bool, 3> retired{};
  sf::runtime &runtime;
  bool joined{};

  void close() noexcept {
    if (joined)
      return;

    runtime.request_shutdown(sf::shutdown_mode::drain);

    constexpr std::array lanes{sf::runtime_lane::io, sf::runtime_lane::cpu,
                               sf::runtime_lane::retirement};
    while (!std::ranges::all_of(retired, std::identity{})) {
      for (std::size_t index = 0; index != lanes.size(); ++index) {
        if (!retired[index])
          retired[index] =
              runtime.drive(lanes[index], 1) == sf::runtime_progress::retired;
      }

      std::this_thread::yield();
    }

    joined = runtime.join() == sf::runtime_join::joined;
  }

  ~runtime_session() { close(); }
};

struct sibling_capture {
  observations placement;
  tick start{}, end{}, cpu_ns{};
  std::size_t checked_hops{};
  bool verified{};
};

void run_sibling(configuration const &config, clock::time_point origin,
                 tick window, cycle const &graph, sibling_capture &result) {
  if (!result.placement.pin(config.sibling))
    return;

  std::this_thread::sleep_until(origin - 1ms);
  result.start = since(origin);

  const auto before = thread_cpu_time();

  const auto stop = origin + ns{window} + 1ms;

  auto cursor = graph.order.front();

  if (config.load == "sibling-ts") {
    constexpr auto batch = 8192U;
    while (clock::now() < stop) {
      advance(graph.next, cursor, batch);
      result.checked_hops += batch;
      result.placement.sample();
    }
  } else {
    std::this_thread::sleep_until(stop);
  }

  const auto after = thread_cpu_time();

  result.end = since(origin);
  result.cpu_ns = after - before;
  result.placement.sample();
  result.placement.verify(config.sibling);
  result.verified =
      before >= 0 && after >= before &&
      cursor == graph.order[result.checked_hops % graph.order.size()];
}

void collect(sf::runtime &runtime,
             std::vector<sf::runtime_trace_event> &events) {
  std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> buffer{};
  for (const auto lane :
       {sf::runtime_trace_lane::submission, sf::runtime_trace_lane::io,
        sf::runtime_trace_lane::cpu}) {
    const auto count = runtime.drain_trace(lane, buffer);
    events.insert(events.end(), buffer.begin(), buffer.begin() + count);
  }
}

void join_trace(ledger &input, sf::runtime_metrics const &metrics,
                std::vector<sf::runtime_trace_event> const &trace,
                clock::time_point origin, std::size_t submitted) {
  using enum sf::runtime_transition;

  for (const auto &event : trace) {
    if (event.transition == prefetch_changed) {
      require(event.owner_generation == metrics.owner_generation &&
                  metrics.prefetch && event.prefetch && event.offer == 0,
              "unknown prefetch controller trace identity");

      continue;
    }

    require(event.owner_generation == metrics.owner_generation &&
                event.offer != 0 && event.offer <= submitted,
            "unknown runtime trace identity");
    auto &item = input.offers[event.offer - 1];
    const auto time =
        std::chrono::duration_cast<ns>(event.time - origin).count();

    if (event.transition != offered && event.transition != rejected)
      require(item.accepted && *item.accepted == event.flow,
              "trace flow mismatch");

    std::optional<tick> *stamp{};

    switch (event.transition) {
    case offered:
      break;
    case accepted:
      stamp = &item.accept;

      break;
    case rejected:
      require(item.rejected && item.rejected == event.rejection,
              "trace rejection mismatch");
      stamp = &item.reject;

      break;
    case dependency_ready:
      stamp = &item.ready;

      break;
    case node_terminal:
      require(event.outcome == fl::outcome::success, "trace node failure");

      stamp = &item.terminal;

      break;
    case memory_released:
      stamp = &item.release;

      break;
    case receiver_delivered:
      stamp = &item.delivery;

      break;
    case admission_eligible:
      require(item.segment_count < item.segments.size(),
              "too many CPU segments");
      require(!item.segment_count || item.segments[item.segment_count - 1].end,
              "CPU segment did not end before next eligibility");
      stamp = &item.segments[item.segment_count++].eligible;

      break;
    case dispatched:
    case execution_started:
    case execution_ended: {
      // If the ring drops prefix evidence, keep the authoritative outcomes,
      // but never synthesize an earlier segment.
      if (!item.segment_count)
        break;

      auto &slice = item.segments[item.segment_count - 1];

      if (event.transition == dispatched) {
        stamp = &slice.dispatch;
        slice.charge = event.cpu_charge;
      } else {
        stamp =
            event.transition == execution_started ? &slice.start : &slice.end;
      }

      break;
    }
    default:
      throw std::runtime_error("unexpected transition for CPU-only flow");
    }

    if (event.node)
      require(*event.node == 0 && event.route.resource == fl::domain::cpu &&
                  event.route.class_id == 0,
              "unexpected stage or runtime class");

    if (stamp) {
      require(!stamp->has_value(), "duplicate runtime trace boundary");
      *stamp = time;
    }
  }
}

struct task_input {
  offer *item;
  sf::runtime *runtime;
  std::size_t hops;
};

auto execute_task(void *context, fl::node_id, fl::stage const &stage) noexcept
    -> fl::outcome {
  auto &work = *static_cast<task_input *>(context);

  const auto table = stage.bytes(0);
  const auto starts = stage.bytes(1);
  const auto output = stage.writable_bytes(2);

  const auto snapshot = work.runtime->metrics().cpu;
  work.item->task_permit_sampled = snapshot && snapshot->active_permits == 1;

  if (!table || !starts || !output)
    return fl::outcome::failed;

  const auto entries = std::span{reinterpret_cast<word const *>(table->data()),
                                 table->size() / sizeof(word)};

  const auto positions =
      std::span{reinterpret_cast<word const *>(starts->data()),
                starts->size() / sizeof(word)};

  auto results = std::span{reinterpret_cast<word *>(output->data()),
                           output->size() / sizeof(word)};

  for (std::size_t chain = 0; chain != positions.size(); ++chain) {
    auto position = positions[chain];
    advance(entries, position, work.hops);
    results[chain] = position;
  }

  return fl::outcome::success;
}

struct capture {
  struct prefetch_observation {
    tick time;
    sf::runtime_prefetch_status status;
  };
  std::vector<prefetch_observation> prefetch_windows;
  sf::runtime_metrics metrics;
  std::array<std::uint64_t, 4> startup_credits{};
  observations foreground, producer;
  sibling_capture sibling;
  std::uint64_t graph_hash{}, warm_sum{};
  std::uint32_t peak_permits{};
  std::size_t submitted{}, payload_bytes{};
  std::vector<word> output;
  std::vector<float> affine_output;
  std::uint64_t affine_prime{};
  rusage before{}, after{};
};

struct registered_kernels {
  sf::cpu::kernel_handle chase;
  std::optional<sf::cpu::kernel_handle> affine, background;
};

void submit_offers(ledger &input, configuration const &config, capture &result,
                   sf::runtime &runtime, registered_kernels const &kernels,
                   std::span<fl::binding const> bindings,
                   std::span<task_input> tasks, clock::time_point origin,
                   producer_diag::capture &diagnostic) {
  if (!result.producer.pin(config.producer))
    return;

  diagnostic.begin_thread();

  for (std::size_t index = 0; index != input.hold; ++index) {
    auto &item = input.offers[index];
    diagnostic.begin(index, item.planned);

    const auto stride = input.chains * sizeof(word);
    const auto offset = index * stride;
    const auto bytes = item.kind == "background" ? sizeof(word) : stride;
    const std::array ranges{
        fl::access{0, 0, input.size * sizeof(word)},
        fl::access{1, offset, bytes},
        fl::access{2, offset, bytes, mem::access_mode::read_write}};

    constexpr auto affine_bytes = affine_elements * sizeof(float);
    const std::array affine_ranges{
        fl::access{0, item.positions.front() * sizeof(float), affine_bytes},
        fl::access{1, index * affine_bytes, affine_bytes,
                   mem::access_mode::read_write}};
    const bool affine = item.kind == "affine";
    const auto accesses = affine ? std::span<fl::access const>{affine_ranges}
                                 : std::span<fl::access const>{ranges};
    const std::array nodes{fl::node{{fl::domain::cpu, 0, 0}, accesses}};

    sf::runtime_stage stage = sf::runtime_vector_stage{kernels.chase, 0, 2, 1};
    if (item.kind == "ts")
      stage = sf::runtime_task_stage{&tasks[index], execute_task};
    else if (affine) {
      if (!kernels.affine)
        std::abort(); // Replay cannot start before registration succeeds.
      stage = sf::runtime_vector_stage{*kernels.affine, 0, 1, {}, {2.0F, 1.0F}};
    } else if (item.kind == "background") {
      if (!kernels.background)
        std::abort();

      stage = sf::runtime_vector_stage{*kernels.background, 0, 2, 1};
    }

    const std::array stages{stage};

    const sf::runtime_flow_completion completion{
        &item, +[](void *context, sf::runtime_flow_result completed) noexcept {
          auto &job = *static_cast<offer *>(context);

          job.finish = since(job.origin);
          ++job.callbacks;
          job.delivered = completed.identity;
          job.success = completed.nodes.size() == 1 &&
                        completed.nodes.front().outcome == fl::outcome::success;
        }};

    diagnostic.before_wait(origin + ns{item.planned});
    diagnostic.wait_until(origin + ns{item.planned});
    diagnostic.wait_return();
    diagnostic.before_submit_stamp();

    const auto submitted = since(origin);

    diagnostic.after_submit_stamp(submitted);
    if (submitted >= input.window) {
      diagnostic.end();
      break;
    }

    item.submit = submitted;
    item.origin = origin;

    diagnostic.entry();

    const auto answer = runtime.try_submit(
        {nodes, {}, affine ? bindings.subspan(3) : bindings.first(3), {}},
        stages, {}, completion);

    diagnostic.returned();

    item.decision = since(origin);

    if (answer)
      item.accepted = *answer;
    else
      item.rejected = answer.error();

    ++result.submitted;
    result.producer.sample();

    diagnostic.end();
  }

  result.producer.sample();
  result.producer.verify(config.producer);

  diagnostic.end_thread();
}

auto replay(ledger &input, configuration const &config) -> capture {
  capture result;

  producer_diag::capture diagnostic(input.hold);
  struct export_diagnostic {
    ledger const &input;
    configuration const &config;
    producer_diag::capture const &data;
    ~export_diagnostic() {
      if (!data.enabled && !data.cpu_sample)
        return;
      try {
        producer_diag::write(data, input.window, input.offers.size(),
                             diagnostic_fixture_hash(input), config.producer);
        for (std::size_t index = 0; index != input.offers.size(); ++index)
          std::cerr << "producer_diag_offer," << index << ','
                    << input.offers[index].planned << ','
                    << input.offers[index].submit.has_value() << '\n';
      } catch (...) {
        std::cerr << "producer_diag_export_failed\n";
      }
    }
  } export_after_join{input, config, diagnostic};

  cycle graph({.elements = input.size, .seed = input.seed});

  result.graph_hash = graph.hash;

  const bool has_affine = std::ranges::any_of(
      input.offers, [](auto const &item) { return item.kind == "affine"; });
  const bool has_background = std::ranges::any_of(
      input.offers, [](auto const &item) { return item.kind == "background"; });
  std::vector<word> starts(input.offers.size() * input.chains);
  result.output.assign(starts.size(), unwritten);

  for (std::size_t index = 0; index != input.offers.size(); ++index) {
    auto &item = input.offers[index];

    for (std::size_t chain = 0; chain != input.chains; ++chain) {
      const auto position = item.positions[chain];
      starts[index * input.chains + chain] = graph.order[position];
      const auto hops = item.kind == "background" ? 1 : input.hops;
      item.expected[chain] = graph.order[(position + hops) % input.size];
    }
  }

  std::vector<word>{}.swap(graph.order);

  std::vector<float> affine_input(has_affine ? input.size : 0);
  for (std::size_t index = 0; index != affine_input.size(); ++index)
    affine_input[index] = static_cast<float>((index + input.seed) % 1024);

  result.affine_output.assign(
      has_affine ? input.offers.size() * affine_elements : 0, -1.0F);
  const cycle peer({.elements = 4093, .seed = input.seed});
  result.payload_bytes =
      (input.size + 2 * starts.size()) * sizeof(word) +
      (affine_input.size() + result.affine_output.size()) * sizeof(float);

  mem::root_account account;

  const std::size_t binding_count = has_affine ? 5 : 3;
  require(account.configure(result.payload_bytes, 1, binding_count).has_value(),
          "could not configure payload account");
  mem::unit_slot table_slot(account), starts_slot(account), out_slot(account);
  mem::unit_slot affine_in_slot(account), affine_out_slot(account);

  const auto request = []<typename T>(mem::unit_slot &slot,
                                      std::vector<T> &data) {
    auto bytes = std::as_writable_bytes(std::span{data});
    return mem::reserve_request{&slot, bytes, bytes.size(), alignof(T)};
  };
  const std::array requests{
      request(table_slot, graph.next), request(starts_slot, starts),
      request(out_slot, result.output), request(affine_in_slot, affine_input),
      request(affine_out_slot, result.affine_output)};

  std::array<mem::reservation, requests.size()> reserved{};
  require(account
              .try_reserve(std::span{requests}.first(binding_count),
                           std::span{reserved}.first(binding_count))
              .has_value(),
          "could not reserve fixture payload");

  std::array<mem::lease, requests.size()> retained;

  std::array<fl::binding, requests.size()> bindings{};

  for (std::size_t index = 0; index != binding_count; ++index) {
    retained[index] = reserved[index].materialize();
    bindings[index] = {&retained[index], retained[index].identity()};
  }

  reclamation cleanup;

  sf::runtime_control control;
  sf::runtime_config runtime_config{
      .agent_mode = sf::runtime_agent_mode::caller_driven,
      .cpu = config.cpu,
      .authorized_threads = 0,
      .storage = {.account = &account, .reclamation = &cleanup.domain},
      .control = &control};

  if (config.prefetch == "adaptive-next")
    runtime_config.adaptive_prefetch = adaptive_profile;

  const bool fixed = config.admission == "fixed";
  const auto layout =
      fixed ? sf::runtime_requirements_fixed_cpu(runtime_config, fixed_profile)
            : sf::runtime_requirements(runtime_config);
  require(layout.has_value() && layout->threads == 0 &&
              layout->managed_frontier.active_flows == 1,
          "runtime layout does not match the caller-driven fixture");

  void *allocation{};
  require(::posix_memalign(&allocation, layout->alignment, layout->bytes) == 0,
          "could not allocate runtime backing");
  const std::unique_ptr<void, decltype(&std::free)> backing(allocation,
                                                            &std::free);
  runtime_config.backing = {static_cast<std::byte *>(backing.get()),
                            layout->bytes};

  // Open the role threads while they still inherit the full effective mask;
  // they wait for the pinned caller-driven runtime and cache preparation.
  struct launch {
    sf::runtime *runtime{};
    std::optional<registered_kernels> kernels;
    clock::time_point origin{};
    std::atomic<bool> ready{};
    std::jthread producer, sibling;
    ~launch() {
      ready.store(true);
      ready.notify_all();
      join();
    }
    void join() {
      if (producer.joinable())
        producer.join();

      if (sibling.joinable())
        sibling.join();
    }
  };

  std::vector<task_input> tasks(input.offers.size());

  launch gate;

  gate.producer = std::jthread([&] {
    gate.ready.wait(false);

    if (gate.runtime)
      submit_offers(input, config, result, *gate.runtime, *gate.kernels,
                    std::span{bindings}.first(binding_count), tasks,
                    gate.origin, diagnostic);
  });
  if (config.sibling >= 0) {
    gate.sibling = std::jthread([&] {
      gate.ready.wait(false);

      if (gate.runtime)
        run_sibling(config, gate.origin, input.window, peer, result.sibling);
    });
  }

  if (!result.foreground.pin(config.cpu))
    throw unsupported("cannot establish singleton foreground affinity");

  auto owner = fixed ? sf::make_runtime_fixed_cpu(runtime_config, fixed_profile)
                     : sf::make_runtime(runtime_config);
  if (!owner) {
    const auto error = owner.error();

    const auto diagnostic =
        "runtime setup cause=" +
        std::to_string(static_cast<unsigned>(error.cause)) +
        " field=" + std::to_string(static_cast<unsigned>(error.field)) +
        " native_status=" + std::to_string(error.native_status) +
        " provider_stage=" + std::to_string(error.provider_stage);
    if (error.cause == sf::initialization_failure::unsupported ||
        (error.cause == sf::initialization_failure::native_failure &&
         (error.native_status == EPERM || error.native_status == EACCES ||
          error.native_status == ENOSYS)))
      throw unsupported(diagnostic);
    throw std::runtime_error(diagnostic);
  }
  runtime_session session{.runtime = **owner};
  // On unwind after publication, keep the runtime live until both threads
  // finish; normal replay also joins them before sealing the runtime.
  struct join_started_threads {
    launch &gate;
    ~join_started_threads() {
      if (gate.runtime)
        gate.join();
    }
  } join_started{gate};

  auto &runtime = session.runtime;

  const auto kernel = sf::cpu::register_kernel(
      runtime.vector_scheduler(),
      {.kind = sf::cpu::kernel_kind::probe_u32,
       .probe_hops = static_cast<std::uint8_t>(input.hops),
       .probe_rounds_per_segment =
           static_cast<std::uint8_t>(std::min(input.hops, std::size_t{8})),
       .prefetch_next = config.prefetch != "demand"});
  if (!kernel && kernel.error() == sf::cpu::kernel_error::unsupported)
    throw unsupported("runtime did not certify AVX2 with OS XMM/YMM support");

  require(kernel.has_value(), "invalid registered probe manifest");
  registered_kernels kernels{.chase = *kernel, .affine = {}, .background = {}};

  if (has_affine) {
    const auto affine =
        sf::cpu::register_kernel(runtime.vector_scheduler(), {});
    require(affine.has_value(), "cannot register affine workload");
    kernels.affine = *affine;
  }

  if (has_background) {
    const auto background = sf::cpu::register_kernel(
        runtime.vector_scheduler(), {.kind = sf::cpu::kernel_kind::probe_u32,
                                     .probe_hops = 1,
                                     .probe_rounds_per_segment = 1});
    require(background.has_value(), "cannot register minimum background probe");
    kernels.background = *background;
  }

  if (const auto cpu = runtime.metrics().cpu)
    result.startup_credits = cpu->root_token_credits;
  else
    throw std::runtime_error("missing startup CPU budget snapshot");

  for (std::size_t index = 0; index != tasks.size(); ++index)
    tasks[index] = {&input.offers[index], &runtime, input.hops};

  std::vector<sf::runtime_trace_event> events;
  events.reserve(input.offers.size() * 48);

  if (runtime_config.adaptive_prefetch)
    result.prefetch_windows.reserve(32);

  result.warm_sum = prepare_cache(std::span{graph.next}, config.cache == "cold",
                                  config.line_bytes);

  if (has_affine)
    result.affine_prime = prepare_cache(
        std::span{affine_input}, config.cache == "cold", config.line_bytes);
  require(::getrusage(RUSAGE_SELF, &result.before) == 0,
          "could not sample process resource use");
  const auto origin = clock::now() + 3ms;
  gate.origin = origin;
  gate.kernels = kernels;
  gate.runtime = &runtime;

  gate.ready.store(true);
  gate.ready.notify_all();

  while (since(origin) < input.window) {
    bool progress = false;

    for (const auto lane : {sf::runtime_lane::io, sf::runtime_lane::cpu,
                            sf::runtime_lane::retirement}) {
      if (lane == sf::runtime_lane::cpu && since(origin) < input.pause)
        continue;

      result.foreground.sample();

      progress |= runtime.drive(lane, 1) == sf::runtime_progress::progress;
    }

    const auto metrics = runtime.metrics();

    if (metrics.cpu)
      result.peak_permits =
          std::max(result.peak_permits, metrics.cpu->active_permits);

    if (metrics.prefetch && metrics.prefetch->windows &&
        (result.prefetch_windows.empty() ||
         result.prefetch_windows.back().status.windows !=
             metrics.prefetch->windows)) {
      const auto observed = since(origin);
      if (observed <= input.window) {
        require(result.prefetch_windows.size() <
                    result.prefetch_windows.capacity(),
                "prefetch window observation capacity exceeded");
        result.prefetch_windows.push_back({observed, *metrics.prefetch});
      }
    }

    collect(runtime, events);

    if (!progress)
      std::this_thread::sleep_for(20us);
  }

  gate.join();

  std::this_thread::sleep_until(origin + ns{input.pause});

  session.close();

  collect(runtime, events);

  result.foreground.sample();
  result.foreground.verify(config.cpu);

  require(session.joined, "runtime did not join");
  require(::getrusage(RUSAGE_SELF, &result.after) == 0,
          "could not sample process resource use");
  if (!result.producer.verified ||
      (config.sibling >= 0 && !result.sibling.placement.verified))
    throw unsupported(
        "could not establish required producer or sibling placement");

  require(config.sibling < 0 || result.sibling.verified,
          "sibling work did not verify");

  result.metrics = runtime.metrics();
  join_trace(input, result.metrics, events, origin, result.submitted);

  std::size_t delivered{}, rejected{};

  for (std::size_t index = 0; index != input.offers.size(); ++index) {
    const auto &item = input.offers[index];

    require(item.accepted ? item.callbacks == 1 && item.success &&
                                item.delivered == *item.accepted
                          : item.callbacks == 0,
            "offer did not produce its exact terminal disposition");

    for (std::size_t chain = 0; chain != input.chains; ++chain)
      require(result.output[index * input.chains + chain] ==
                  (item.accepted && item.kind != "affine" &&
                           (item.kind != "background" || chain == 0)
                       ? item.expected[chain]
                       : unwritten),
              "dependent output differs from the cycle-order reference");

    if (has_affine) {
      for (std::size_t element = 0; element != affine_elements; ++element) {
        const auto expected =
            item.accepted && item.kind == "affine"
                ? 2.0F * affine_input[item.positions.front() + element] + 1.0F
                : -1.0F;
        require(result.affine_output[index * affine_elements + element] ==
                    expected,
                "affine output differs from the independent reference");
      }
    }

    delivered += item.accepted.has_value();
    rejected += item.rejected.has_value();

    if (item.task_permit_sampled)
      result.peak_permits = std::max(result.peak_permits, 1U);
  }

  const auto &totals = result.metrics.offers;
  require(result.metrics.cpu && totals.offered == result.submitted &&
              totals.offered == delivered + rejected &&
              totals.accepted == delivered && totals.delivered == delivered &&
              totals.rejected == rejected && totals.validating == 0 &&
              totals.expired == 0 && !totals.unfinished &&
              result.metrics.active_flows == 0 &&
              !result.metrics.managed_slot_occupied,
          "offer counts did not reconcile after drain");

  return result;
}

void field(char const *name, std::optional<tick> value) {
  if (value)
    std::cout << ",\"" << name << "\":" << *value;
}

void write_events(ledger const &input, capture const &result) {
  for (std::size_t id = 0; id != input.offers.size(); ++id) {
    const auto &item = input.offers[id];
    if (id)
      std::cout << ',';

    std::cout << "{\"id\":" << id << ",\"kind\":\"" << item.kind
              << "\",\"status\":\""
              << (item.accepted   ? "completed"
                  : item.rejected ? "rejected"
                                  : "unsubmitted")
              << '"';
    field("submit_ns", item.submit);
    field("decision_ns", item.decision);
    field("accept_ns", item.accept);
    field("reject_ns", item.reject);
    field("ready_ns", item.ready);
    field("terminal_ns", item.terminal);
    field("release_ns", item.release);
    field("delivery_ns", item.delivery);
    field("finish_ns", item.finish);

    if (item.rejected)
      std::cout << ",\"rejection_code\":"
                << static_cast<unsigned>(*item.rejected);

    if (item.accepted) {
      if (item.kind == "ts")
        std::cout << ",\"task_permit_sampled\":" << item.task_permit_sampled;

      const auto array = [](std::span<word const> values) {
        for (std::size_t index = 0; index != values.size(); ++index)
          std::cout << (index == 0 ? "" : ",") << values[index];
      };

      if (item.kind == "affine") {
        const auto output = std::span{result.affine_output}.subspan(
            id * affine_elements, affine_elements);
        const auto sum = std::accumulate(output.begin(), output.end(), 0.0F);
        std::cout << ",\"affine_sum\":" << static_cast<unsigned>(sum);
      } else {
        const auto count = item.kind == "background" ? 1 : input.chains;

        std::cout << ",\"actual\":[";

        array(std::span{result.output}.subspan(id * input.chains, count));

        std::cout << "],\"expected\":[";

        array(std::span{item.expected}.first(count));

        std::cout << ']';
      }

      if (item.segment_count) {
        field("start_ns", item.segments.front().start);
        field("end_ns", item.segments[item.segment_count - 1].end);
      }

      std::cout << ",\"segments\":[";

      for (std::size_t index = 0; index < item.segment_count; ++index) {
        const auto &slice = item.segments[index];

        std::cout << (index == 0 ? "" : ",")
                  << "{\"irregular\":" << slice.charge.irregular_accesses
                  << ",\"prefetch\":" << slice.charge.prefetch_requests;
        if (item.kind == "affine")
          std::cout << ",\"read_lines\":" << slice.charge.read_lines
                    << ",\"write_work\":" << slice.charge.write_work;

        field("eligible_ns", slice.eligible);
        field("dispatch_ns", slice.dispatch);
        field("start_ns", slice.start);
        field("end_ns", slice.end);

        std::cout << '}';
      }

      std::cout << ']';
    }

    std::cout << '}';
  }
}

void write_run(ledger const &input, configuration const &config,
               capture const &result, bool input_witness) {
  if (!result.metrics.cpu)
    throw std::runtime_error("missing final CPU usage snapshot");

  const auto &counts = result.metrics.offers;
  const auto &losses = result.metrics.trace_losses;

  const auto cpu_time = [](rusage const &usage) {
    return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1'000'000'000LL +
           (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1000LL;
  };

  const bool fixed = config.admission == "fixed";
  const auto units = [fixed](sf::runtime_cpu_charge charge) {
    if (!fixed) {
      std::cout << "null";
      return;
    }

    std::cout << '[' << charge.read_lines << ',' << charge.write_work << ','
              << charge.irregular_accesses << ',' << charge.prefetch_requests
              << ']';
  };

  const auto credits = [](std::array<std::uint64_t, 4> const &values) {
    std::cout << '[' << values[0] << ',' << values[1] << ',' << values[2] << ','
              << values[3] << ']';
  };

  std::cout << std::boolalpha
            << "{\"accounting\":\"native-cpu-v1\",\"modes\":{\"admission\":\""
            << config.admission << "\",\"prefetch\":\"" << config.prefetch
            << "\",\"cache\":\"" << config.cache << "\",\"load\":\""
            << config.load << "\",\"isa\":\"avx2\",\"numerical\":\"split\"}"
            << ",\"runtime_profile\":{\"fixed\":" << fixed << ",\"root_rate\":";

  units(fixed_profile.rate);

  std::cout << ",\"root_burst\":";

  units(fixed_profile.burst);

  std::cout << ",\"startup_root_credits\":";

  credits(result.startup_credits);

  std::cout << ",\"final_root_credits\":";

  credits(result.metrics.cpu->root_token_credits);

  if (config.prefetch == "adaptive-next") {
    std::cout << "},\"adaptive_prefetch\":{\"schema_version\":1"
              << ",\"window_ns\":" << adaptive_profile.window.count()
              << ",\"dwell_ns\":" << adaptive_profile.dwell.count()
              << ",\"trial_limit_ns\":" << adaptive_profile.trial_limit.count()
              << ",\"service_regression_ns\":"
              << adaptive_profile.service_regression.count()
              << ",\"service_improvement_ns\":"
              << adaptive_profile.service_improvement.count()
              << ",\"queue_growth_ns\":"
              << adaptive_profile.queue_growth.count()
              << ",\"minimum_samples\":" << adaptive_profile.minimum_samples
              << ",\"observations\":[";

    bool first = true;
    for (const auto &[time, window] : result.prefetch_windows) {
      if (!first)
        std::cout << ',';

      first = false;

      const auto print_median = [](std::optional<ns> value) {
        if (value)
          std::cout << value->count();
        else
          std::cout << "null";
      };

      std::cout << "{\"observed_ns\":" << time
                << ",\"windows\":" << window.windows
                << ",\"samples\":" << window.samples
                << ",\"demand_only\":" << window.demand_only
                << ",\"trial\":" << window.trial
                << ",\"changes\":" << window.changes << ",\"last_decision\":"
                << static_cast<unsigned>(window.last_decision)
                << ",\"service_median_ns\":";
      print_median(window.service_median);

      std::cout << ",\"queue_median_ns\":";

      print_median(window.queue_median);

      std::cout << '}';
    }

    std::cout << ']';
  }

  std::cout
      << "},\"permits\":{\"managed_limit\":1,\"managed_sampled_peak\":"
      << result.peak_permits << ",\"managed_after_drain\":"
      << result.metrics.cpu.value().active_permits
      << ",\"external_limit\":" << (config.load == "sibling-ts" ? 1 : 0)
      << "},\"threads\":{\"runtime_owned\":0,\"foreground\":1,\"producer\":1"
      << ",\"external_sibling\":" << (config.sibling >= 0 ? 1 : 0)
      << "},\"placement\":{\"foreground\":";
  print(result.foreground);

  std::cout << ",\"producer\":";

  print(result.producer);

  if (config.sibling >= 0) {
    std::cout << ",\"sibling\":";

    print(result.sibling.placement);
  }

  std::cout << '}';
  if (config.sibling >= 0)
    std::cout << ",\"sibling\":{\"start_ns\":" << result.sibling.start
              << ",\"end_ns\":" << result.sibling.end
              << ",\"cpu_ns\":" << result.sibling.cpu_ns
              << ",\"checked_hops\":" << result.sibling.checked_hops << '}';

  std::cout << ",\"lost_records\":"
            << std::accumulate(losses.begin(), losses.end(), 0ULL)
            << ",\"trace_losses\":{\"submission\":" << losses[0]
            << ",\"io\":" << losses[1] << ",\"cpu\":" << losses[2]
            << "},\"runtime_counts\":{\"offered\":" << counts.offered
            << ",\"accepted\":" << counts.accepted
            << ",\"rejected\":" << counts.rejected
            << ",\"delivered\":" << counts.delivered
            << "},\"work\":{\"graph_hash_u64\":" << result.graph_hash
            << ",\"cycle_edges_verified\":" << input.size
            << ",\"table_bytes\":" << input.size * sizeof(word)
            << ",\"hops_per_chain\":" << input.hops
            << ",\"chains_per_offer\":" << input.chains
            << "},\"cache_preparation\":{\"prime_sum\":" << result.warm_sum;
  if (!result.affine_output.empty())
    std::cout << ",\"affine_prime_sum\":" << result.affine_prime;

  std::cout << "},\"resources\":{\"pre_serialization_cpu_ns\":"
            << cpu_time(result.after) - cpu_time(result.before)
            << ",\"peak_process_rss_bytes\":" << result.after.ru_maxrss * 1024
            << ",\"managed_payload_capacity_bytes\":" << result.payload_bytes
            << ",\"measurement_minor_faults\":"
            << result.after.ru_minflt - result.before.ru_minflt
            << ",\"measurement_major_faults\":"
            << result.after.ru_majflt - result.before.ru_majflt
            << ",\"pmu_memory_traffic_bytes\":null},\"events\":[";

  write_events(input, result);

  std::cout << ']';
  if (input_witness) {
    std::cout << ",\"input_witness\":{\"format\":\"cpu-input-v1\""
              << ",\"window_ns\":" << input.window << ",\"seed\":" << input.seed
              << ",\"table_elements\":" << input.size
              << ",\"chains\":" << input.chains << ",\"hops\":" << input.hops
              << ",\"count\":" << input.offers.size()
              << ",\"hold_after\":" << input.hold
              << ",\"pause_ns\":" << input.pause << ",\"offers\":[";

    for (std::size_t id = 0; id < input.offers.size(); ++id) {
      auto const &item = input.offers[id];
      if (id)
        std::cout << ',';

      std::cout << "{\"id\":" << id << ",\"offer_ns\":" << item.planned
                << ",\"kind\":\"" << item.kind << "\",\"positions\":[";

      for (std::size_t chain = 0; chain < input.chains; ++chain) {
        if (chain)
          std::cout << ',';

        std::cout << item.positions[chain];
      }

      std::cout << "]}";
    }

    std::cout << "]}";
  }

  std::cout << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(argc == 9 ||
                (argc == 10 && std::string_view{argv[9]} == "--input-witness"),
            "use the cpu_workloads.py replay driver");
    const configuration config(argv);

    auto input = read_ledger();

    if (config.prefetch != "demand" && input.hops < 2)
      throw unsupported("one-hop probes have no next hop to prefetch");

    const auto result = replay(input, config);
    write_run(input, config, result, argc == 10);
  } catch (unsupported const &error) {
    std::cerr << "sched-flow-cpu-workloads: " << error.what() << '\n';
    return 2;
  } catch (std::exception const &error) {
    std::cerr << "sched-flow-cpu-workloads: " << error.what() << '\n';
    return 1;
  }

  return std::cout ? 0 : 1;
}

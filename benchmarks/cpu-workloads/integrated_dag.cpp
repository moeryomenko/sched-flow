#include "contention_fixture.hpp"

#include <sched-flow/runtime.hpp>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
namespace cf = cpu_fixture;
namespace sf = sched_flow;
namespace fl = sf::flow;
namespace mem = sf::memory;
using namespace std::chrono_literals;

constexpr std::size_t elements = 256;
constexpr std::size_t half_bytes = elements / 2 * sizeof(float);
constexpr fl::route cpu_lane{fl::domain::cpu, 0, 0};
constexpr fl::route io_lane{fl::domain::io, 0, 0};
enum class shape {
  fork_join,
  asymmetric,
  cpu_only,
  cpu_file,
  independent_file
};

bool has_file(shape graph) {
  return graph == shape::cpu_file || graph == shape::independent_file;
}

struct job {
  std::array<float, elements> input{}, output{};
  cf::tick arrival{}, attempt{-1}, finish{-1};
  cf::clock::time_point origin{};
  std::optional<fl::flow_handle> accepted, delivered;
  std::optional<fl::flow_error> rejected;
  sf::inplace_stop_source stop;
  cf::cycle const *chase{};
  unsigned branch_steps{};
  shape graph{};
  int read_fd{-1};
  bool canceled{};
  bool reverse_ids{};
  std::array<bool, 2> first_parts{};
  std::array<cf::tick, 2> started{}, ended{};
  unsigned callbacks{};
  bool success{};
  float left{}, right{};

  ~job() {
    if (read_fd >= 0)
      ::close(read_fd);
  }
};

struct reclaim_fixture {
  mem::reclamation_domain domain;
  reclaim_fixture() {
    cf::require(domain.start({0, 1}).has_value(), "cannot start reclamation");
  }
  ~reclaim_fixture() {
    if (!domain.finish())
      std::abort();
  }
};

struct extent_reclaim {
  static constexpr std::size_t bytes = 128 * 1024;
  static constexpr std::size_t alignment = alignof(std::max_align_t);
  std::shared_ptr<mem::scheduler_resource> resource =
      mem::make_scheduler_resource({1024 * 1024, 2 * 1024 * 1024});
  std::byte *target{}, *guard{};
  std::size_t page_bytes{}, taken{}, restored{}, advised{};
  cf::tick start{}, finish{};

  extent_reclaim() {
    auto const page = ::sysconf(_SC_PAGESIZE);
    cf::require(page > 0 && bytes % page == 0,
                "unsupported reclaim page geometry");
    page_bytes = static_cast<std::size_t>(page);
    target = allocate();
    guard = allocate();
    std::memset(target, 113, bytes);
    std::memset(guard, 89, bytes);
  }

  ~extent_reclaim() {
    resource->deallocate(target, bytes, alignment);
    resource->deallocate(guard, bytes, alignment);
  }

  std::byte *allocate() const {
    auto *memory =
        static_cast<std::byte *>(resource->try_allocate(bytes, alignment));
    cf::require(memory &&
                    resource->origin(memory) == mem::allocation_origin::extent,
                "cannot allocate overload extent");

    return memory;
  }

  auto resident(std::uintptr_t address) const -> std::size_t {
    std::vector<unsigned char> status(bytes / page_bytes);
    cf::require(
        ::mincore(reinterpret_cast<void *>(address), bytes, status.data()) == 0,
        "cannot sample overload extent residency");

    return std::ranges::count_if(status,
                                 [](auto page) { return (page & 1) != 0; });
  }

  void run(cf::clock::time_point origin) {
    std::this_thread::sleep_until(origin);
    start = cf::since(origin);

    const auto address = reinterpret_cast<std::uintptr_t>(target);
    resource->deallocate(target, bytes, alignment);
    target = nullptr;

    const auto before = resident(address);

    const auto result =
        resource->relieve_pressure(2 * 1024 * 1024 / page_bytes);

    const auto after = resident(address);
    cf::require(result.supported && !result.failed && !result.deferred &&
                    before == bytes / page_bytes && after < before &&
                    before - after <= result.advised,
                "overload reclaim did not reduce residency");
    advised = result.advised;
    taken = before - after;
    target = allocate();
    cf::require(reinterpret_cast<std::uintptr_t>(target) == address,
                "overload reclaim could not reuse extent");
    std::memset(target, 57, bytes);
    restored = resident(address);
    cf::require(restored >= before &&
                    std::ranges::all_of(
                        std::span{guard, bytes},
                        [](auto value) { return value == std::byte{89}; }),
                "overload reuse or guard payload was invalid");

    finish = cf::since(origin);
  }
};

auto fill(void *context, fl::node_id node, fl::stage const &stage) noexcept
    -> fl::outcome {
  auto &work = *static_cast<job *>(context);

  if (work.reverse_ids)
    node = static_cast<fl::node_id>(2 - node);

  auto bytes = stage.writable_bytes(0);
  if (!bytes || bytes->size() != half_bytes || node > 1)
    return fl::outcome::failed;

  auto values = std::span{reinterpret_cast<float *>(bytes->data()),
                          bytes->size() / sizeof(float)};

  if (work.chase) {
    const auto steps = work.graph == shape::fork_join || node == 1
                           ? work.branch_steps
                           : std::max(1U, work.branch_steps / 3);
    work.started[node] = cf::since(work.origin);
    auto position = work.chase->order[node];
    cf::advance(work.chase->next, position, steps);
    work.ended[node] = cf::since(work.origin);

    const auto expected =
        work.chase->order[(node + steps) % work.chase->order.size()];
    if (position != expected)
      return fl::outcome::failed;
  }

  std::ranges::fill(values, node == 0 ? work.left : work.right);
  work.first_parts[node] = true;

  return fl::outcome::success;
}

void submit(sf::runtime &runtime, sf::cpu::kernel_handle kernel, job &work,
            std::span<const fl::binding> bindings) {
  constexpr auto rw = mem::access_mode::read_write;
  const std::array left{fl::access{0, 0, half_bytes, rw}};
  const std::array right{fl::access{0, half_bytes, half_bytes, rw}};

  const bool fork_join = work.graph == shape::fork_join;
  const bool depends_on_left = work.graph == shape::independent_file;
  const auto offset = fork_join || depends_on_left ? 0 : half_bytes;
  const auto length = fork_join ? 2 * half_bytes : half_bytes;
  const std::array transform{fl::access{0, offset, length},
                             fl::access{1, offset, length, rw}};

  const bool native = has_file(work.graph);
  std::array nodes{fl::node{cpu_lane, left},
                   fl::node{native ? io_lane : cpu_lane, right},
                   fl::node{cpu_lane, transform}};

  const auto id = [&work](fl::node_id original) {
    return work.reverse_ids ? static_cast<fl::node_id>(2 - original) : original;
  };
  const std::array join_edges{fl::edge{id(0), id(2)}, fl::edge{id(1), id(2)}};
  const auto edges =
      fork_join ? std::span<fl::edge const>{join_edges}
                : std::span{join_edges}.subspan(depends_on_left ? 0 : 1, 1);

  std::array<sf::runtime_stage, 3> stages{
      sf::runtime_task_stage{&work, fill}, sf::runtime_task_stage{&work, fill},
      sf::runtime_vector_stage{kernel, 0, 1, {}, {2.0F, 1.0F}}};
  if (work.graph == shape::cpu_only) {
    stages[2] = sf::runtime_task_stage{
        nullptr, +[](void *, fl::node_id, fl::stage const &stage) noexcept {
          auto in = stage.bytes(0);

          auto out = stage.writable_bytes(1);
          if (!in || !out || in->size() != out->size())
            return fl::outcome::failed;

          auto const *source = reinterpret_cast<float const *>(in->data());

          auto *destination = reinterpret_cast<float *>(out->data());
          for (std::size_t i = 0; i != in->size() / sizeof(float); ++i)
            destination[i] = 2 * source[i] + 1;

          return fl::outcome::success;
        }};
  }

  std::array<sf::runtime_file, 1> files;

  if (native) {
    const auto file = sf::runtime_file::inspect(work.read_fd);
    cf::require(file.has_value(), "cannot inspect DAG input file");
    files[0] = *file;
    stages[1] =
        sf::runtime_file_stage{sf::runtime_file_action::read_exactly, 0, 0};
  }

  if (work.reverse_ids) {
    std::ranges::reverse(nodes);
    std::ranges::reverse(stages);
  }

  const auto answer = runtime.try_submit(
      {nodes, edges, bindings, {}}, stages,
      std::span{files}.first(native ? 1 : 0),
      {&work,
       +[](void *context, sf::runtime_flow_result result) noexcept {
         auto &record = *static_cast<job *>(context);

         record.finish = cf::since(record.origin);
         record.delivered = result.identity;
         ++record.callbacks;
         record.canceled = result.nodes.size() == 3 &&
                           std::ranges::all_of(result.nodes, [](auto &node) {
                             return node.outcome == fl::outcome::stopped;
                           });
         record.success = result.nodes.size() == 3 &&
                          std::ranges::all_of(result.nodes, [](auto &node) {
                            return node.outcome == fl::outcome::success;
                          });
       }},
      work.stop.get_token());
  if (answer) {
    work.accepted = *answer;
    work.read_fd = -1; // The runtime retires accepted file descriptors.
  } else {
    work.rejected = answer.error();

    if (*work.rejected != fl::flow_error::frontier_exhausted &&
        *work.rejected != fl::flow_error::contended)
      std::abort();
  }
}

void run(int foreground, int producer, bool overload,
         std::span<int const> workers, unsigned branch_steps, shape graph,
         bool reverse_ids, bool trace_successor) {
  cf::tick window{};

  unsigned seed{}, count{};
  cf::require(bool(std::cin >> window >> seed >> count) && window > 0 &&
                  window <= cf::max_window && count && count <= 64,
              "invalid DAG ledger header");
  std::vector<job> jobs(count);
  cf::require(!trace_successor || count == 1,
              "successor trace requires a single graph");

  std::optional<cf::cycle> chase;
  if (branch_steps)
    chase.emplace(cf::cycle::parameters{16'384, seed});

  cf::tick last = 0;

  for (unsigned index = 0; index < count; ++index) {
    auto &work = jobs[index];

    unsigned id{};

    cf::tick deadline{};
    cf::require(bool(std::cin >> id >> work.arrival >> deadline) &&
                    id == index && last <= work.arrival &&
                    work.arrival < window && work.arrival < deadline,
                "invalid DAG offer");
    last = work.arrival;
    work.left = static_cast<float>((seed + index) % 97);
    work.right = work.left + 3;
    work.chase = chase ? &*chase : nullptr;
    work.branch_steps = branch_steps;
    work.graph = graph;
    work.reverse_ids = reverse_ids;
    work.input.fill(-1);
    work.output.fill(-1);
    if (has_file(graph)) {
      work.read_fd = ::memfd_create("DAG input", MFD_CLOEXEC);
      std::array<float, elements / 2> data;
      data.fill(work.right);
      cf::require(work.read_fd >= 0 && ::write(work.read_fd, data.data(),
                                               sizeof(data)) == sizeof(data),
                  "cannot write DAG input file");
    }
  }

  std::string trailing;
  cf::require(!(std::cin >> trailing) && std::cin.eof(), "extra DAG input");

  mem::root_account account;
  cf::require(
      account.configure(count * 4 * half_bytes, 1, count * 2).has_value(),
      "cannot configure DAG payload accounting");

  std::vector<std::unique_ptr<mem::unit_slot>> slots;

  std::vector<mem::reservation> reservations(count * 2);
  std::vector<mem::lease> leases(count * 2);
  std::vector<fl::binding> bindings(count * 2);

  std::vector<mem::reserve_request> requests;

  for (auto &work : jobs)
    for (auto *buffer : {&work.input, &work.output}) {
      slots.push_back(std::make_unique<mem::unit_slot>(account));

      auto bytes = std::as_writable_bytes(std::span{*buffer});
      requests.push_back(
          {slots.back().get(), bytes, bytes.size(), alignof(float)});
    }

  cf::require(account.try_reserve(requests, reservations).has_value(),
              "cannot reserve DAG payload");
  for (std::size_t i = 0; i < bindings.size(); ++i) {
    leases[i] = reservations[i].materialize();
    bindings[i] = {&leases[i], leases[i].identity()};
  }

  reclaim_fixture reclaim;

  sf::runtime_control control;

  const bool owned = !workers.empty();
  sf::runtime_config config{
      .agent_mode = owned ? sf::runtime_agent_mode::runtime_owned
                          : sf::runtime_agent_mode::caller_driven,
      .cpu = foreground,
      .authorized_threads = owned ? workers.size() + 2 : 0,
      .storage = {.account = &account, .reclamation = &reclaim.domain},
      .control = &control,
      .cpu_policy = owned ? sf::runtime_cpu_policy::one_worker_per_core
                          : sf::runtime_cpu_policy::single_cpu,
      .allowed_worker_cpus = workers,
      .io_cpu = owned ? std::optional{producer} : std::nullopt,
      .retirement_cpu = owned ? std::optional{producer} : std::nullopt};

  constexpr sf::runtime_fixed_cpu_profile profile{
      {1'000'000, 1'000'000, 1'000'000, 1'000'000}, {514, 257, 64, 64}};
  const auto layout = owned
                          ? sf::runtime_requirements(config)
                          : sf::runtime_requirements_fixed_cpu(config, profile);
  cf::require(layout.has_value(), "cannot size DAG runtime");

  void *allocation{};
  cf::require(::posix_memalign(&allocation, layout->alignment, layout->bytes) ==
                  0,
              "cannot allocate DAG runtime backing");
  const std::unique_ptr<void, decltype(&std::free)> backing{allocation,
                                                            &std::free};
  config.backing = {static_cast<std::byte *>(backing.get()), layout->bytes};

  cpu_set_t inherited{};

  cf::observations startup;
  if (::sched_getaffinity(0, sizeof(inherited), &inherited) != 0 ||
      (!owned && !startup.pin(foreground)))
    throw cf::unsupported("cannot pin DAG runtime startup");

  auto owner = owned ? sf::make_runtime(config)
                     : sf::make_runtime_fixed_cpu(config, profile);
  if (!owner) {
    auto const error = owner.error();

    const auto message =
        "DAG runtime setup cause=" +
        std::to_string(static_cast<unsigned>(error.cause)) +
        " field=" + std::to_string(static_cast<unsigned>(error.field)) +
        " native_status=" + std::to_string(error.native_status) +
        " provider_stage=" + std::to_string(error.provider_stage);
    if (error.cause == sf::initialization_failure::unsupported ||
        error.native_status == EPERM || error.native_status == EACCES)
      throw cf::unsupported(message);
    throw std::runtime_error(message);
  }
  auto &runtime = **owner;

  const auto kernel = sf::cpu::register_kernel(runtime.vector_scheduler(), {});

  cf::observations driver, source;

  std::optional<extent_reclaim> pressure;
  if (overload)
    pressure.emplace();

  std::exception_ptr reclaim_error;

  const auto restored =
      ::sched_setaffinity(0, sizeof(inherited), &inherited) == 0;

  const auto origin = cf::clock::now() + 2ms;

  const auto cpu_start = contention_fixture::process_cpu_time();

  std::jthread pressure_worker;
  if (pressure)
    pressure_worker = std::jthread([&] {
      try {
        pressure->run(origin);
      } catch (...) {
        reclaim_error = std::current_exception();
      }
    });

  std::jthread submitter([&] {
    if (!restored || !kernel || !source.pin(producer))
      return;

    for (unsigned index = 0; index < count; ++index) {
      auto &work = jobs[index];

      std::this_thread::sleep_until(origin + cf::ns{work.arrival});

      auto const now = cf::since(origin);
      if (now >= window)
        break;

      work.origin = origin;
      work.attempt = now;

      if (overload && index % 4 == 0)
        (void)work.stop.request_stop();

      submit(runtime, *kernel, work, std::span{bindings}.subspan(index * 2, 2));
    }

    source.sample();
    source.verify(producer);
  });

  const bool placed = driver.pin(foreground);

  constexpr std::array lanes{sf::runtime_lane::io, sf::runtime_lane::cpu,
                             sf::runtime_lane::retirement};
  while (!owned && cf::since(origin) < window) {
    for (const auto lane : lanes)
      (void)runtime.drive(lane, 1);

    std::this_thread::yield();
  }

  submitter.join();

  runtime.request_shutdown(sf::shutdown_mode::drain);

  std::array<bool, lanes.size()> retired{};
  while (!owned &&
         !std::ranges::all_of(retired, [](bool value) { return value; })) {
    for (std::size_t i = 0; i < lanes.size(); ++i)
      if (!retired[i])
        retired[i] =
            runtime.drive(lanes[i], 1) == sf::runtime_progress::retired;
  }

  cf::require(runtime.join() == sf::runtime_join::joined,
              "DAG runtime did not join");

  const auto cpu_end = contention_fixture::process_cpu_time();

  if (pressure_worker.joinable())
    pressure_worker.join();

  if (reclaim_error)
    std::rethrow_exception(reclaim_error);

  if (!kernel || !placed || !source.verified)
    throw cf::unsupported("DAG kernel or CPU placement unavailable");

  driver.sample();
  driver.verify(foreground);
  cf::require(driver.verified && !driver.migrations && !source.migrations,
              "DAG fixture CPU migration");

  for (const auto &work : jobs) {
    const auto stopped = work.stop.stop_requested();
    const bool ran_both =
        work.first_parts[0] && (has_file(graph) || work.first_parts[1]);
    const bool ran_neither = !work.first_parts[0] && !work.first_parts[1];
    cf::require(work.accepted
                    ? work.accepted == work.delivered && work.callbacks == 1 &&
                          (stopped ? work.canceled && ran_neither
                                   : work.success && ran_both)
                    : work.callbacks == 0 && ran_neither,
                "DAG terminal outcome or predecessors invalid");

    for (std::size_t i = 0; i < elements; ++i) {
      const auto source_value = i < elements / 2 ? work.left : work.right;
      cf::require(work.input[i] == (work.success ? source_value : -1),
                  "DAG independent input reference mismatch");
      const bool transformed =
          work.success &&
          (graph == shape::fork_join ||
           (graph == shape::independent_file ? i < elements / 2
                                             : i >= elements / 2));
      cf::require(work.output[i] == (transformed ? 2 * source_value + 1 : -1),
                  "DAG independent output reference mismatch");
    }
  }

  const auto metrics = runtime.metrics();

  std::optional<cf::tick> successor_delay;

  const bool file_trace = has_file(graph) && jobs.size() == 1;
  if ((file_trace || trace_successor) && jobs[0].success) {
    std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> trace{};

    std::array<std::optional<cf::tick>, 2> terminal;

    std::optional<cf::tick> dispatched;

    for (auto lane :
         {sf::runtime_trace_lane::io, sf::runtime_trace_lane::cpu}) {
      if (lane == sf::runtime_trace_lane::cpu && !trace_successor)
        break;

      const auto received = runtime.drain_trace(lane, trace);
      for (auto const &event : std::span{trace}.first(received)) {
        if (event.flow != *jobs[0].accepted || !event.node || *event.node >= 3)
          continue;

        const auto logical = reverse_ids ? 2 - *event.node : *event.node;
        const auto elapsed =
            std::chrono::duration_cast<cf::ns>(event.time - origin).count();

        if (file_trace && logical == 1) {
          if (event.transition == sf::runtime_transition::native_committed)
            jobs[0].started[1] = elapsed;

          if (event.transition == sf::runtime_transition::native_result)
            jobs[0].ended[1] = elapsed;
        }
        if (logical < 2 &&
            event.transition == sf::runtime_transition::node_terminal)
          terminal[logical] = elapsed;
        if (logical == 2 &&
            event.transition == sf::runtime_transition::dispatched &&
            (!dispatched || elapsed < *dispatched))
          dispatched = elapsed;
      }
    }

    if (file_trace)
      cf::require(jobs[0].started[1] && jobs[0].ended[1] >= jobs[0].started[1],
                  "missing DAG file transfer trace");

    const auto dependency = graph == shape::independent_file ? 0 : 1;
    if (trace_successor && dispatched && terminal[dependency] &&
        (graph != shape::fork_join || terminal[0])) {
      const auto prerequisite = graph == shape::fork_join
                                    ? std::max(*terminal[0], *terminal[1])
                                    : *terminal[dependency];
      cf::require(prerequisite <= *dispatched,
                  "DAG successor dispatched early");
      successor_delay = *dispatched - prerequisite;
    }
  }

  cf::require(!metrics.offers.unfinished && metrics.active_flows == 0 &&
                  !metrics.managed_slot_occupied,
              "DAG flow or resources remained active");

  std::cout << "{\"schema_version\":1,\"workload\":\"dag\",\"events\":[";

  for (unsigned id = 0; id < count; ++id) {
    const auto &work = jobs[id];
    if (id)
      std::cout << ',';

    std::cout << "{\"id\":" << id
              << ",\"completed_nodes\":" << (work.success ? 3 : 0);
    if (work.attempt >= 0)
      std::cout << ",\"attempt_ns\":" << work.attempt;

    if (work.rejected)
      std::cout << ",\"rejected\":" << static_cast<unsigned>(*work.rejected);

    if (work.canceled)
      std::cout << ",\"canceled_ns\":" << work.finish;

    if (work.success) {
      std::cout << ",\"finish_ns\":" << work.finish;
      if (owned && (!has_file(graph) || jobs.size() == 1))
        std::cout << ",\"branch_overlap_ns\":"
                  << std::max(cf::tick{},
                              std::min(work.ended[0], work.ended[1]) -
                                  std::max(work.started[0], work.started[1]));
    }

    std::cout << '}';
  }

  std::cout << "],\"driver_placement\":";

  cf::print(driver);

  std::cout << ",\"producer_placement\":";

  cf::print(source);

  if (owned) {
    cf::require(cpu_start && cpu_end, "DAG process CPU clock unavailable");
    std::cout << ",\"workers\":" << workers.size()
              << ",\"branch_steps\":" << branch_steps
              << ",\"runtime_backing_bytes\":" << layout->bytes
              << ",\"process_cpu_ns\":" << (*cpu_end - *cpu_start).count();
  }

  if (trace_successor) {
    std::cout << ",\"completion_to_successor_dispatch_ns\":";
    if (successor_delay)
      std::cout << *successor_delay;
    else
      std::cout << "null";
  }

  if (pressure)
    std::cout << ",\"reclaim\":{\"page_bytes\":" << pressure->page_bytes
              << ",\"reclaimed_pages\":" << pressure->taken
              << ",\"reused_pages\":" << pressure->restored
              << ",\"advised_pages\":" << pressure->advised
              << ",\"start_ns\":" << pressure->start
              << ",\"finish_ns\":" << pressure->finish << '}';

  std::cout << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    const bool overload = argc == 4 && std::string_view{argv[3]} == "overload";
    const bool owned =
        argc >= 6 && argc <= 9 && std::string_view{argv[3]} == "owned";
    cf::require(
        argc == 3 || overload || owned,
        "usage: integrated-dag DRIVER_CPU PRODUCER_CPU "
        "[overload | owned WORKER_CPUS BRANCH_STEPS "
        "[fork-join | asymmetric | cpu-only | cpu-file | independent-file] "
        "[--reverse-ids] [--trace-successor]]");

    const auto cpus = contention_fixture::worker_cpus(
        std::string{argv[1]} + "," + argv[2], 2);
    cf::require(cpus[0] != cpus[1],
                "DAG requires distinct driver and producer");

    std::vector<int> workers;

    unsigned branch_steps{};

    if (owned) {
      const auto list = std::string_view{argv[4]};
      workers = contention_fixture::worker_cpus(
          list, static_cast<unsigned>(std::ranges::count(list, ',')) + 1);
      branch_steps = contention_fixture::number(argv[5], 1'000'000);
    }

    auto graph = shape::fork_join;

    bool reverse_ids{};

    bool trace_successor{};

    int options = 6;

    if (argc > 6 && !std::string_view{argv[6]}.starts_with("--")) {
      const auto kind = std::string_view{argv[6]};
      if (kind == "fork-join")
        graph = shape::fork_join;
      else if (kind == "asymmetric")
        graph = shape::asymmetric;
      else if (kind == "cpu-only")
        graph = shape::cpu_only;
      else if (kind == "cpu-file")
        graph = shape::cpu_file;
      else if (kind == "independent-file")
        graph = shape::independent_file;
      else
        cf::require(false, "unknown DAG shape");

      ++options;
    }
    for (int i = options; i < argc; ++i) {
      const auto flag = std::string_view{argv[i]};
      if (flag == "--reverse-ids" && !reverse_ids)
        reverse_ids = true;
      else if (flag == "--trace-successor" && !trace_successor)
        trace_successor = true;
      else
        cf::require(false, "unknown or repeated DAG option");
    }

    run(cpus[0], cpus[1], overload, workers, branch_steps, graph, reverse_ids,
        trace_successor);
  } catch (cf::unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

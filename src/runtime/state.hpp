#pragma once

#include "development_smt.hpp"
#include "file_provider.hpp"
#include "kernels.hpp"
#include "metrics/metrics.hpp"
#include "policy/prefetch.hpp"
#include "ring.hpp"

#include <sched-flow/ext/scope.hpp>
#include <sched-flow/runtime.hpp>

#include <limits>
#include <pthread.h>

namespace sched_flow::runtime_detail {
namespace native = io::uring;
namespace workers = cpu::workers;
namespace kernels = cpu::kernels;
namespace admission = cpu::admission;
namespace ex = execution;

inline constexpr unsigned drain_bit = 1U << 30U;
inline constexpr unsigned cancel_bit = 1U << 31U;
inline constexpr unsigned close_mask = drain_bit | cancel_bit;
inline constexpr unsigned count_mask = drain_bit - 1U;
inline constexpr unsigned ring_entries = 8;
inline constexpr std::size_t queue_capacity = 8;
inline constexpr std::size_t agent_count = 3;
inline constexpr std::size_t managed_files = 2;
inline constexpr flow::frontier_limits managed_limits{1, 16, 64, 64, 16};
inline constexpr unsigned managed_parallelism = 4;
static_assert(managed_limits.nodes < std::numeric_limits<unsigned>::digits);
static_assert(managed_parallelism <= managed_limits.nodes);

extern thread_local runtime_control *active_runtime;

struct turn final : native::owner_work {
  turn(std::atomic<unsigned> const &cpu_done,
       std::atomic<unsigned> const &vector_result) noexcept
      : cpu_done(cpu_done), vector_result(vector_result) {}
  bool service_one(native::phase) noexcept override { return false; }
  bool pending() noexcept override {
    return !may_wait || cpu_done.load(std::memory_order_acquire) ||
           vector_result.load(std::memory_order_acquire) != 0;
  }
  auto deadline() noexcept
      -> std::optional<native::clock::time_point> override {
    return wait_until;
  }
  bool may_wait{};
  std::optional<native::clock::time_point> wait_until;

private:
  std::atomic<unsigned> const &cpu_done;
  std::atomic<unsigned> const &vector_result;
};

struct provider {
  provider(native::native_callback_retirement &, std::uint64_t generation,
           native::device_group::account &, state const &) noexcept;

  native::ring_owner ring{
      {.entries = ring_entries, .commands = 8, .budgets = {}}};
  native::device_group device;
  native::native_service::static_backing records;
  native::native_service service;
  turn work;
};

struct managed_file_record {
  managed_file_record() noexcept
      : resource(), operation(), error(), closed(false) {}

  native::native_resource resource;
  std::optional<native::native_close> operation;
  std::optional<io::io_error> error;
  bool closed;
};

class managed_cancellation {
public:
  [[nodiscard]] auto reason() const noexcept -> io::stop_reason {
    return reason_.load(std::memory_order_acquire);
  }

  // Shutdown wins when both sources are visible at the same observation.
  // Across observations the first publication wins, on either lane.
  auto observe(std::atomic<unsigned> const &gate, inplace_stop_token token,
               unsigned mode = 0) noexcept -> io::stop_reason {
    using enum io::stop_reason;

    auto first = reason();
    if (first != none)
      return first;

    const bool stopped = token.stop_requested();

    const auto candidate =
        (mode | gate.load(std::memory_order_acquire)) & cancel_bit ? shutdown
        : stopped                                                  ? requested
                                                                   : none;
    if (candidate == none)
      return none;

    return request(candidate);
  }

  auto request(io::stop_reason candidate) noexcept -> io::stop_reason {
    auto first = io::stop_reason::none;
    if (reason_.compare_exchange_strong(first, candidate,
                                        std::memory_order_acq_rel))
      return candidate;

    return first;
  }

  void reset() noexcept {
    reason_.store(io::stop_reason::none, std::memory_order_relaxed);

    applied = false;
  }

  bool applied{}; // Only the I/O owner applies stop to the graph and FILE.

private:
  static_assert(std::atomic<io::stop_reason>::is_always_lock_free);
  std::atomic<io::stop_reason> reason_{io::stop_reason::none};
};

struct pipeline {
  pipeline(flow::root_gate &gate, state &runtime) noexcept
      : runtime(runtime),
        slot(gate, {nodes, accesses, edges, leases, promises}) {}

  struct vector_work : cpu::detail::kernel_work {
    vector_work(pipeline &owner, cpu::kernel_handle kernel,
                cpu::kernel_bindings bindings, cpu::dispatch_options options,
                std::atomic<unsigned> const &gate) noexcept;
    pipeline &owner;
    std::atomic<unsigned> const &gate;
  };

  auto active_stage() noexcept -> flow::stage & {
    if (!stage)
      std::terminate();

    return *stage;
  }
  auto file_at(std::size_t index) noexcept -> managed_file_record & {
    auto &file = files[index];

    if (!file)
      std::terminate();

    return *file;
  }

  state &runtime;
  std::array<flow::node_slot, 4> nodes{};
  std::array<flow::access_slot, 4> accesses{};
  std::array<flow::edge, 3> edges{};
  std::array<memory::lease, 2> leases{};
  std::array<memory::reservation, 2> promises{};
  flow::flow_slot slot;
  std::array<std::uint8_t, 16> graph_scratch{};
  std::atomic<bool> ready{};
  std::optional<ext::scope_detail::association> association;
  flow::flow_handle accepted;
  std::optional<flow::stage> stage;
  std::size_t next{};
  file_transform_request request;
  inplace_stop_token external_stop;
  std::optional<inplace_stop_source> transfer_stop;
  transform_done done{};
  void *context{};
  std::optional<native::native_transfer> transfer;
  std::optional<native::transfer_outcome> native_result;
  std::optional<vector_work> kernel;
  std::atomic<unsigned> vector_result{};
  std::array<std::optional<managed_file_record>, 2> files;
  std::optional<file_transform_error> failure;
  managed_cancellation cancel;
  io::transfer_result read;
  io::transfer_result written;
  bool attached{};
  std::array<node_observation, 4> observed_nodes{};
  flow_observation observed{observed_nodes};
};

struct agent {
  state *owner{};
  runtime_lane role{};
  pthread_t handle{};
  bool started{};
  std::atomic<int> pin_status{-1};
};

struct cpu_placement {
  std::array<int, workers::fabric::max_lanes> cpus{};
  std::array<workers::lane, workers::fabric::max_lanes> lanes{};
  std::size_t count{};
  std::size_t cores{};
  std::size_t eligible_cpus{};
  std::size_t cache_groups{};
  unsigned permits_per_core{1};
};

struct cpu_worker {
  agent thread{nullptr, runtime_lane::cpu};
  int cpu{};
  std::size_t lane{};
  kernels::capabilities capabilities{};
  std::atomic<bool> bound{};
  std::atomic<bool> ready{};
  std::atomic<bool> retired{};
};

struct topology_backing {
  explicit topology_backing(cpu_placement const &) noexcept;

  cpu_placement placement;
  std::atomic<unsigned> development_limit{};
  std::array<admission::core_state, workers::fabric::max_lanes> cores{};
  std::array<cpu_worker, workers::fabric::max_lanes - 1> extra{};
};

struct managed_flow {
  managed_flow(flow::root_gate &gate,
               std::atomic<unsigned> const &shutdown_gate, state &runtime,
               unsigned cpu_capacity) noexcept
      : runtime(runtime),
        slot(gate, {nodes, accesses, edges, leases, promises}),
        shutdown_gate(shutdown_gate), cpu_capacity(cpu_capacity) {}

  struct execution;
  struct vector_work : cpu::detail::kernel_work {
    vector_work(execution &, runtime_vector_stage const &,
                cpu::kernel_bindings) noexcept;
    execution &owner;
  };
  struct execution {
    [[nodiscard]] bool useful() const noexcept {
      return graph->kinds[id] == flow::stage_kind::useful;
    }
    void publish_cpu_result() noexcept;

    managed_flow *graph{};
    flow::node_id id{};
    std::optional<flow::stage> stage;
    std::optional<vector_work> kernel;
    flow::outcome cpu_outcome{};
    io::stop_reason task_stop{};
    bool dispatched{};
  };

  state &runtime;
  std::array<flow::node_slot, managed_limits.nodes> nodes{};
  std::array<flow::access_slot, managed_limits.accesses> accesses{};
  std::array<flow::edge, managed_limits.edges> edges{};
  std::array<memory::lease, managed_limits.resources> leases{};
  std::array<memory::reservation, managed_limits.resources> promises{};
  flow::flow_slot slot;
  std::array<std::uint8_t, managed_limits.nodes * managed_limits.nodes>
      scratch{};
  std::array<runtime_stage, managed_limits.nodes> stages{};
  std::optional<provider_task> provider;
  std::array<flow::stage_kind, managed_limits.nodes> kinds{};
  std::array<flow::domain, managed_limits.nodes> domains{};
  std::array<runtime_node_result, managed_limits.nodes> results{};
  std::array<unsigned, managed_limits.nodes> successors{};
  std::array<std::uint8_t, managed_limits.nodes> dependencies{};
  std::array<execution, managed_parallelism> active{};
  std::array<memory::lease, managed_limits.resources> outputs{};
  std::array<runtime_file, managed_files> descriptors{};
  std::array<std::optional<managed_file_record>, managed_files> files;
  std::array<std::optional<io::io_error>, managed_files> close_errors;
  std::atomic<bool> ready{};
  std::optional<ext::scope_detail::association> association;
  flow::flow_handle accepted;
  runtime_flow_completion completion;
  std::atomic<unsigned> const &shutdown_gate;
  unsigned const cpu_capacity;
  inplace_stop_token stop;
  std::size_t count{};
  std::size_t remaining{};
  std::size_t file_count{};
  std::size_t future_count{};
  unsigned ready_nodes{};
  unsigned terminal_nodes{};
  unsigned handled_failures{};
  execution *file_active{};
  std::optional<native::native_transfer> transfer;
  std::optional<native::transfer_outcome> native_result;
  std::optional<inplace_stop_source> transfer_stop;
  std::atomic<unsigned> cpu_done{};
  bool attached{};
  bool finishing{};
  managed_cancellation cancel;
  std::size_t dated_stages{};
  std::size_t on_time_stages{};
  bool deadline_missed{};
  std::array<node_observation, managed_limits.nodes> observed_nodes{};
  flow_observation observed{observed_nodes};

  auto observe_stop(unsigned mode = 0) noexcept -> io::stop_reason {
    return cancel.observe(shutdown_gate, stop, mode);
  }

  auto file_at(std::size_t index) noexcept -> managed_file_record & {
    auto &file = files[index];

    if (!file)
      std::terminate();

    return *file;
  }
};

struct state {
  explicit state(runtime_config const &, runtime_control &,
                 admission::configuration_policy const &, topology_backing *,
                 std::span<workers::slot>) noexcept;
  static auto make(runtime_config const &,
                   admission::configuration_policy const &,
                   std::optional<development_smt_config> = {}) noexcept
      -> std::expected<runtime_owner, initialization_error>;
  static bool set_smt_limit(runtime_owner const &, unsigned, void *,
                            void (*)(void *, unsigned) noexcept) noexcept;
  static auto inspect_smt(runtime_owner const &) noexcept
      -> std::optional<development_smt_usage>;
  static void *cpu_entry(void *) noexcept;
  topology_backing *topology;
  static void destroy(state *) noexcept;
  ~state() = default;

  static auto submit_pool(void *, ex::detail::fixed_pool_work &, bool) noexcept
      -> ex::detail::pool_publication;
  static auto publish_pool(void *, workers::work const &) noexcept
      -> workers::publication;
  static auto capabilities(void *) noexcept -> kernels::capabilities;
  static auto check_storage(runtime_config const &,
                            std::span<std::byte>) noexcept
      -> std::expected<void, initialization_error>;
  static void collect_worker(void *, std::size_t, std::uint32_t) noexcept;
  static void *entry(void *) noexcept;

  auto initialize() noexcept -> std::expected<void, initialization_error>;
  auto init_provider() noexcept -> std::optional<initialization_error>;
  void unwind() noexcept;
  void close_provider() noexcept;
  void join_agents() noexcept;
  void publish_quiescence() noexcept;
  void wake_io() noexcept;
  auto active_provider() noexcept -> provider & {
    if (!io)
      std::terminate();

    return *io;
  }
  auto io_turn() noexcept -> runtime_progress;
  auto cpu_turn() noexcept -> runtime_progress;
  auto retirement_turn() noexcept -> runtime_progress;
  bool
  service_io_queue(unsigned mode,
                   std::optional<native::clock::time_point> &next) noexcept;
  void service_prefetch(metrics_time now,
                        std::optional<bool> deadline_missed = {}) noexcept;

  auto accept(file_transform_request &, inplace_stop_token, transform_done,
              void *, offer_stamp) noexcept -> std::optional<runtime_error>;
  bool flow_turn(unsigned mode) noexcept;
  bool advance_pipeline(io::stop_reason reason) noexcept;
  void start_io(bool write) noexcept;
  bool start_vector() noexcept;
  void start_cleanup() noexcept;
  void finish_pipeline() noexcept;
  auto accept_managed(flow::description const &, std::span<runtime_stage const>,
                      std::span<runtime_file const>, runtime_flow_completion,
                      inplace_stop_token, offer_stamp,
                      provider_task const *) noexcept
      -> std::expected<flow::flow_handle, flow::flow_error>;
  bool managed_turn(unsigned mode) noexcept;
  void finish_managed_node(managed_flow::execution &node,
                           runtime_node_result result,
                           std::optional<io::stop_reason> stop = {}) noexcept;
  void record_managed_terminal(flow::node_id, runtime_node_result,
                               std::optional<io::stop_reason>, bool) noexcept;
  bool dispatch_managed_node(managed_flow::execution &) noexcept;
  bool dispatch_managed_vector(managed_flow::execution &,
                               runtime_vector_stage const &) noexcept;
  void dispatch_managed_file(managed_flow::execution &,
                             runtime_file_stage const &) noexcept;
  void finish_managed_flow() noexcept;
  void attach_file(runtime_file const &, managed_file_record &) noexcept;
  auto retire_file(managed_file_record &) noexcept
      -> std::optional<io::io_error>;
  auto active_flows() const noexcept -> std::size_t {
    return roots.active_.load(std::memory_order_relaxed);
  }

  runtime_control &control;
  runtime facade;
  runtime_config config;
  std::thread::id coordinator{std::this_thread::get_id()};
  std::uint64_t generation;
  metrics_engine observation{control.offers_,
                             topology && topology->placement.count > 1};
  std::optional<prefetch_controller> prefetch;
  std::array<workers::slot, queue_capacity + managed_parallelism> cpu_slots;
  std::array<admission::core_state, 1> cores{admission::core_state{1}};
  std::array<workers::lane, 1> lanes{{{0, true}}};
  workers::fabric fabric;
  kernels::capabilities cpu_domain{};
  std::optional<cpu::kernel_handle> affine;

  static constexpr std::array routes{flow::route{flow::domain::io, 0, 0},
                                     flow::route{flow::domain::cpu, 0, 0},
                                     flow::route{flow::domain::control, 0, 0}};
  flow::root_gate roots{*config.storage.account, routes, managed_limits};
  ext::scope_detail::scope_state scope;
  std::atomic<bool> managed_occupied{};
  pipeline work{roots, *this};
  managed_flow graph;

  native::native_callback_retirement::static_backing callback_backing;
  native::native_callback_retirement callback_lane{callback_backing};
  native::device_group::account device_account;
  std::optional<provider> io;
  native::publication_gate notifier_users{
      native::publication_gate::max_capacity};
  ex::detail::hosted_mutex io_mutex;
  std::array<io_work, queue_capacity> io_queue{};

  std::array<agent, agent_count> agents{{
      {this, runtime_lane::cpu},
      {this, runtime_lane::retirement},
      {this, runtime_lane::io},
  }};
  std::atomic<unsigned> launch{}; // 0 preparing, 1 published, 2 unwind
  std::array<std::shared_ptr<memory::worker_resource>,
             workers::fabric::max_lanes>
      worker_resources{};
  std::atomic<bool> cpu_bound{};
  std::atomic<bool> cpu_ready{};
  std::atomic<bool> prepared{};
  std::optional<initialization_error> startup_error;
  std::atomic<bool> cpu_retired{};
  std::atomic<bool> retirement_retired{};
  std::atomic<bool> no_more_callbacks{};
  static_assert(
      std::atomic<runtime_io_shutdown_obligation>::is_always_lock_free);
  std::atomic<runtime_io_shutdown_obligation> last_io_obligation{};
  bool io_retired{};
  bool sealed{};
  bool cancel_applied{};
  bool execution_sealed{};
  bool joined{};
};
} // namespace sched_flow::runtime_detail

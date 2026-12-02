#pragma once

#include "file_provider.hpp"
#include "kernels.hpp"
#include "ring.hpp"

#include <sched-flow/ext/scope.hpp>
#include <sched-flow/runtime.hpp>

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

extern thread_local runtime_control *active_runtime;

struct turn final : native::owner_work {
  bool service_one(native::phase) noexcept override { return false; }
  bool pending() noexcept override { return !wait_until; }
  auto deadline() noexcept
      -> std::optional<native::clock::time_point> override {
    return wait_until;
  }
  std::optional<native::clock::time_point> wait_until;
};

struct provider {
  provider(native::native_callback_retirement &,
           std::uint64_t generation) noexcept;

  native::ring_owner ring{
      {.entries = ring_entries, .commands = 8, .budgets = {}}};
  native::device_group device{{1, std::uint64_t{64} * 1024}, ring};
  native::native_service::static_backing records;
  native::native_service service;
  turn work;
};

struct pipeline {
  explicit pipeline(flow::root_gate &gate) noexcept
      : slot(gate, {nodes, accesses, edges, leases, promises}) {}

  struct vector_work : cpu::detail::kernel_work {
    vector_work(pipeline &owner, cpu::kernel_handle kernel,
                cpu::kernel_bindings bindings,
                cpu::dispatch_options options) noexcept;
    pipeline &owner;
  };

  struct close_record {
    close_record() noexcept : resource(), operation(), error(), closed(false) {}

    native::native_resource resource;
    std::optional<native::native_close> operation;
    std::optional<io::io_error> error;
    bool closed;
  };

  auto active_stage() noexcept -> flow::stage & {
    if (!stage)
      std::terminate();
    return *stage;
  }
  auto file_at(std::size_t index) noexcept -> close_record & {
    auto &file = files[index];
    if (!file)
      std::terminate();
    return *file;
  }

  std::array<flow::node_slot, 4> nodes{};
  std::array<flow::access_slot, 4> accesses{};
  std::array<flow::edge, 3> edges{};
  std::array<memory::lease, 2> leases{};
  std::array<memory::reservation, 2> promises{};
  flow::flow_slot slot;
  std::array<std::uint8_t, 16> graph_scratch{};
  std::atomic<bool> occupied{};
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
  std::array<std::optional<close_record>, 2> files;
  std::optional<file_transform_error> failure;
  io::transfer_result read;
  io::transfer_result written;
  bool attached{};
  bool cancelled{};
};

struct agent {
  state *owner{};
  runtime_lane role{};
  pthread_t handle{};
  bool started{};
};

struct state {
  explicit state(runtime_config const &, runtime_control &) noexcept;
  ~state() = default;

  static auto submit_pool(void *, ex::detail::fixed_pool_work &, bool) noexcept
      -> ex::detail::pool_publication;
  static auto publish_pool(void *, workers::work const &) noexcept
      -> workers::publication;
  static auto capabilities(void *) noexcept -> kernels::capabilities;
  static auto check_storage(runtime_config const &,
                            std::span<std::byte>) noexcept
      -> std::expected<void, initialization_error>;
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
  bool service_io_queue(unsigned mode) noexcept;

  auto accept(file_transform_request &, inplace_stop_token, transform_done,
              void *) noexcept -> std::optional<runtime_error>;
  bool flow_turn(unsigned mode) noexcept;
  bool advance_pipeline(io::stop_reason reason) noexcept;
  void start_io(bool write) noexcept;
  bool start_vector() noexcept;
  void start_cleanup() noexcept;
  void finish_pipeline() noexcept;

  runtime_control &control;
  runtime facade;
  runtime_config config;
  std::thread::id coordinator{std::this_thread::get_id()};
  std::uint64_t generation;
  std::array<workers::slot, queue_capacity + 1> cpu_slots;
  std::array<admission::core_state, 1> cores{admission::core_state{1}};
  std::array<workers::lane, 1> lanes{{{0, true}}};
  workers::fabric fabric;
  kernels::capabilities cpu_domain{};
  std::optional<cpu::kernel_handle> affine;

  static constexpr std::array routes{flow::route{flow::domain::io, 0, 0},
                                     flow::route{flow::domain::cpu, 0, 0},
                                     flow::route{flow::domain::control, 0, 0}};
  flow::root_gate roots{*config.storage.account, routes, {1, 4, 3, 4, 2}};
  ext::scope_detail::scope_state scope;
  pipeline work{roots};

  native::native_callback_retirement::static_backing callback_backing;
  native::native_callback_retirement callback_lane{callback_backing};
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
  std::atomic<bool> cpu_ready{};
  std::atomic<bool> prepared{};
  std::optional<initialization_error> startup_error;
  std::atomic<bool> cpu_retired{};
  std::atomic<bool> retirement_retired{};
  std::atomic<bool> no_more_callbacks{};
  bool io_retired{};
  bool sealed{};
  bool cancel_applied{};
  bool execution_sealed{};
  bool joined{};
};
} // namespace sched_flow::runtime_detail

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include <sched-flow/memory.hpp>

namespace sched_flow::runtime_detail {
struct state;
}

namespace sched_flow::flow {

enum class flow_error : std::uint8_t {
  roots_sealed,
  contended,
  invalid_flow,
  invalid_description,
  unauthorized_route,
  invalid_binding,
  invalid_range,
  access_denied,
  cyclic_dependency,
  conflicting_access,
  frontier_exhausted,
  capacity_exhausted,
  overflow,
  invalid_storage,
  not_ready,
  already_started,
  skipped,
};

enum class domain : std::uint8_t { cpu, io, control };
enum class stage_kind : std::uint8_t { useful, cleanup };
enum class dependency : std::uint8_t { require_success, after_terminal };
enum class outcome : std::uint8_t { success, failed, stopped };
enum class lease_ownership : std::uint8_t { borrow, transfer };
using node_id = std::size_t;

struct route {
  domain resource{};
  std::uint32_t class_id{};
  std::uint32_t target_id{};

  friend auto operator==(route const &, route const &) noexcept
      -> bool = default;
};

struct access {
  // Symbol index: live bindings first, then future storage requests.
  std::size_t resource{};
  std::size_t offset{};
  std::size_t length{};
  memory::access_mode mode{memory::access_mode::read_only};
  lease_ownership ownership{lease_ownership::borrow};
};

struct binding {
  memory::lease const *lease{};
  memory::unit_identity identity{};
  // Required for a transfer access. Must identify the same lease object.
  memory::lease *transfer_source{};
};

struct node {
  route target{};
  std::span<access const> accesses;
  stage_kind kind{stage_kind::useful};
};

struct edge {
  node_id predecessor{};
  node_id successor{};
  dependency policy{dependency::require_success};
};

// Node IDs are indices into nodes and remain stable for the accepted flow.
struct description {
  std::span<node const> nodes;
  std::span<edge const> edges;
  std::span<binding const> bindings;
  std::span<memory::reserve_request const> future;
};

struct frontier_limits {
  std::size_t active_flows{};
  std::size_t nodes{};
  std::size_t edges{};
  std::size_t accesses{};
  std::size_t resources{};
};

class root_gate;
class flow_slot;
class stage;

class node_slot {
  friend class root_gate;
  friend class stage;

  enum class phase : std::uint8_t {
    pending,
    running,
    success,
    failed,
    stopped
  };
  static_assert(std::atomic<phase>::is_always_lock_free);

  std::atomic<phase> state_{phase::pending};
  route target_{};
  stage_kind kind_{};
  std::size_t first_access_{};
  std::size_t access_count_{};
};

class access_slot {
public:
  access_slot() noexcept = default;
  access_slot(access_slot const &) = delete;
  auto operator=(access_slot const &) -> access_slot & = delete;

private:
  friend class root_gate;
  friend class stage;

  node_id node_{};
  std::size_t resource_{};
  std::size_t offset_{};
  std::span<std::byte const> bytes_;
  std::span<std::byte> writable_;
  bool transfers_{};
};

// Caller-owned, disjoint typed backing. Leases and promises start empty.
struct storage {
  std::span<node_slot> nodes;
  std::span<access_slot> accesses;
  std::span<edge> edges;
  std::span<memory::lease> leases;
  std::span<memory::reservation> promises;
};

class flow_slot {
public:
  flow_slot(root_gate &gate, storage backing) noexcept
      : gate_(gate), storage_(backing) {}
  flow_slot(flow_slot const &) = delete;
  auto operator=(flow_slot const &) -> flow_slot & = delete;
  ~flow_slot();

private:
  friend class root_gate;
  friend class stage;

  root_gate &gate_;
  storage const storage_;
  flow_slot *next_{};
  std::uint64_t generation_{};
  std::atomic<bool> cancelled_{false};
  std::size_t nodes_{};
  std::size_t accesses_{};
  std::size_t edges_{};
  std::size_t bindings_{};
  std::size_t promises_{};
};

// Copyable observation/dispatch identity, not ownership of slot storage.
class flow_handle {
public:
  flow_handle() noexcept = default;
  bool operator==(flow_handle const &) const noexcept = default;

private:
  friend class root_gate;
  flow_handle(root_gate &gate, flow_slot &slot,
              std::uint64_t generation) noexcept
      : gate_(&gate), slot_(&slot), generation_(generation) {}

  root_gate *gate_{};
  flow_slot *slot_{};
  std::uint64_t generation_{};
};

// Unique right to run one node. End all payload accesses before finish or
// destruction. Dropping an engaged stage publishes stopped.
class stage {
public:
  stage(stage const &) = delete;
  auto operator=(stage const &) -> stage & = delete;
  stage(stage &&other) noexcept;
  auto operator=(stage &&other) noexcept -> stage &;
  ~stage();

  // Requires an engaged stage. Access indices are local to the node.
  [[nodiscard]] auto target() const noexcept -> route;
  [[nodiscard]] auto stop_requested() const noexcept -> bool;
  [[nodiscard]] auto bytes(std::size_t index) const noexcept
      -> std::expected<std::span<std::byte const>, flow_error>;
  [[nodiscard]] auto writable_bytes(std::size_t index) const noexcept
      -> std::expected<std::span<std::byte>, flow_error>;
  [[nodiscard]] auto identity(std::size_t index) const noexcept
      -> std::expected<memory::unit_identity, flow_error>;
  void finish(outcome result) noexcept;

private:
  friend class root_gate;
  friend struct sched_flow::runtime_detail::state;
  stage(flow_slot &slot, node_slot &node) noexcept
      : flow_(&slot), node_(&node) {}
  [[nodiscard]] auto find_access(std::size_t index) const noexcept
      -> access_slot const *;
  [[nodiscard]] auto retain(std::size_t index,
                            memory::access_mode) const noexcept
      -> std::expected<memory::lease, flow_error>;

  flow_slot *flow_{};
  node_slot *node_{};
};

class root_gate {
public:
  // One gate per managed access domain. Routes are immutable caller backing.
  root_gate(memory::root_account &account, std::span<route const> routes,
            frontier_limits limits) noexcept
      : account_(account), routes_(routes), limits_(limits) {}
  root_gate(root_gate const &) = delete;
  auto operator=(root_gate const &) -> root_gate & = delete;
  ~root_gate();

  // Scratch may be overwritten on error. There are no changes to ownership
  // or retention on error. Supply at least nodes.size() squared entries.
  [[nodiscard]] auto try_accept(flow_slot &slot, description const &plan,
                                std::span<std::uint8_t> scratch) noexcept
      -> std::expected<flow_handle, flow_error>;
  void seal_roots() noexcept;
  [[nodiscard]] auto try_cancel(flow_handle flow) noexcept
      -> std::expected<void, flow_error>;
  [[nodiscard]] auto try_start(flow_handle flow, node_id id) noexcept
      -> std::expected<stage, flow_error>;
  // Optionally transfer all materialized future units to empty outputs.
  [[nodiscard]] auto try_retire(flow_handle flow,
                                std::span<memory::lease> outputs = {}) noexcept
      -> std::expected<void, flow_error>;

private:
  friend struct sched_flow::runtime_detail::state;
  using validate_routes = auto (*)(void *, description const &,
                                   std::span<std::uint8_t const>) noexcept
      -> std::expected<void, flow_error>;
  auto try_accept_with(flow_slot &, description const &,
                       std::span<std::uint8_t>, validate_routes,
                       void *) noexcept
      -> std::expected<flow_handle, flow_error>;
  [[nodiscard]] auto owns(flow_handle flow) const noexcept -> bool;

  memory::root_account &account_;
  std::span<route const> const routes_;
  frontier_limits const limits_;
  std::atomic_flag transaction_{};
  std::atomic<bool> sealed_{false};
  std::uint64_t generation_{};
  std::atomic<std::size_t> active_{};
  flow_slot *head_{};
};

} // namespace sched_flow::flow

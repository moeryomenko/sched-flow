#include <sched-flow/flow.hpp>

#include <algorithm>
#include <exception>
#include <functional>
#include <limits>
#include <utility>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error The flow component must be compiled with exceptions disabled
#endif

namespace sched_flow::flow {
namespace {

using byte_view = std::span<std::byte const>;
using writable_view = std::span<std::byte>;

struct transaction {
  std::atomic_flag &flag;
  bool acquired{!flag.test_and_set(std::memory_order_acquire)};

  ~transaction() {
    if (acquired) {
      flag.clear(std::memory_order_release);
    }
  }
};

struct bound_range {
  byte_view bytes;
  writable_view writable;
};

auto overlaps(byte_view a, byte_view b) noexcept -> bool {
  auto const before = std::less<std::byte const *>{};

  return before(a.data(), b.data() + b.size()) &&
         before(b.data(), a.data() + a.size());
}

auto conflicts(bound_range a, bound_range b) noexcept -> bool {
  return (!a.writable.empty() || !b.writable.empty()) &&
         overlaps(a.bytes, b.bytes);
}

auto bind_range(description const &plan, access const &requested) noexcept
    -> std::expected<bound_range, flow_error> {
  bound_range granted;

  if (requested.resource < plan.bindings.size()) {
    auto const &lease = *plan.bindings[requested.resource].lease;

    granted.bytes = lease.bytes();

    if (auto writable = lease.writable_bytes()) {
      granted.writable = *writable;
    }
  } else {
    auto const future = requested.resource - plan.bindings.size();
    if (future >= plan.future.size()) {
      return std::unexpected(flow_error::invalid_binding);
    }

    auto const &request = plan.future[future];

    if (request.bytes > request.backing.size()) {
      return std::unexpected(flow_error::invalid_storage);
    }

    granted.bytes = request.backing.first(request.bytes);

    if (request.mode == memory::access_mode::read_write) {
      granted.writable = request.backing.first(request.bytes);
    }
  }

  if (requested.length == 0 || requested.offset > granted.bytes.size() ||
      requested.length > granted.bytes.size() - requested.offset) {
    return std::unexpected(flow_error::invalid_range);
  }

  granted.bytes = granted.bytes.subspan(requested.offset, requested.length);

  if (requested.mode == memory::access_mode::read_only) {
    granted.writable = {};
  } else {
    if (requested.mode != memory::access_mode::read_write ||
        granted.writable.empty()) {
      return std::unexpected(flow_error::access_denied);
    }

    granted.writable =
        granted.writable.subspan(requested.offset, requested.length);
  }

  return granted;
}

auto build_reachability(description const &plan,
                        std::span<std::uint8_t> reachable) noexcept
    -> std::expected<void, flow_error> {
  auto const count = plan.nodes.size();

  std::ranges::fill(reachable, 0);

  for (auto const &edge : plan.edges) {
    if (edge.predecessor >= count || edge.successor >= count ||
        (edge.policy != dependency::require_success &&
         edge.policy != dependency::after_terminal)) {
      return std::unexpected(flow_error::invalid_description);
    }

    auto &linked = reachable[edge.predecessor * count + edge.successor];

    if (linked != 0) {
      return std::unexpected(flow_error::invalid_description);
    }

    linked = 1;
  }

  for (std::size_t via = 0; via < count; ++via) {
    auto const tail = reachable.subspan(via * count, count);
    for (std::size_t from = 0; from < count; ++from) {
      auto head = reachable.subspan(from * count, count);
      if (head[via] != 0) {
        for (std::size_t to = 0; to < count; ++to) {
          head[to] |= tail[to];
        }
      }
    }
  }
  for (std::size_t id = 0; id < count; ++id) {
    if (reachable[id * count + id] != 0) {
      return std::unexpected(flow_error::cyclic_dependency);
    }
  }

  return {};
}

auto reservation_error(memory::memory_error error) noexcept -> flow_error {
  switch (error) {
  case memory::memory_error::contention:
    return flow_error::contended;
  case memory::memory_error::overflow:
    return flow_error::overflow;
  case memory::memory_error::capacity_exhausted:
  case memory::memory_error::busy_unit:
    return flow_error::capacity_exhausted;
  default:
    return flow_error::invalid_storage;
  }
}

} // namespace

flow_slot::~flow_slot() {
  if (generation_ != 0) {
    std::terminate();
  }
}

root_gate::~root_gate() {
  if (head_ != nullptr) {
    std::terminate();
  }
}

void root_gate::seal_roots() noexcept {
  sealed_.store(true, std::memory_order_release);
}

auto root_gate::try_accept(flow_slot &slot, description const &plan,
                           std::span<std::uint8_t> scratch) noexcept
    -> std::expected<flow_handle, flow_error> {
  return try_accept_with(slot, plan, scratch, nullptr, nullptr);
}

auto root_gate::try_accept_with(flow_slot &slot, description const &plan,
                                std::span<std::uint8_t> scratch,
                                validate_routes validate,
                                void *context) noexcept
    -> std::expected<flow_handle, flow_error> {
  transaction const entry{transaction_};

  if (!entry.acquired) {
    return std::unexpected(flow_error::contended);
  }

  if (sealed_.load(std::memory_order_acquire)) {
    return std::unexpected(flow_error::roots_sealed);
  }

  if (&slot.gate_ != this || slot.generation_ != 0) {
    return std::unexpected(flow_error::invalid_storage);
  }

  auto const count = plan.nodes.size();
  if (count == 0) {
    return std::unexpected(flow_error::invalid_description);
  }
  if (count > std::numeric_limits<std::size_t>::max() / count ||
      plan.future.size() >
          std::numeric_limits<std::size_t>::max() - plan.bindings.size() ||
      generation_ == std::numeric_limits<std::uint64_t>::max()) {
    return std::unexpected(flow_error::overflow);
  }

  auto const resources = plan.bindings.size() + plan.future.size();
  if (active_ >= limits_.active_flows || count > limits_.nodes ||
      plan.edges.size() > limits_.edges || resources > limits_.resources) {
    return std::unexpected(flow_error::frontier_exhausted);
  }

  auto const &backing = slot.storage_;

  if (count > backing.nodes.size() ||
      plan.edges.size() > backing.edges.size() ||
      resources > backing.leases.size() ||
      plan.future.size() > backing.promises.size() ||
      count * count > scratch.size()) {
    return std::unexpected(flow_error::invalid_storage);
  }

  std::size_t accesses = 0;

  for (auto const &node : plan.nodes) {
    if ((node.target.resource != domain::cpu &&
         node.target.resource != domain::io &&
         node.target.resource != domain::control) ||
        (node.kind != stage_kind::useful && node.kind != stage_kind::cleanup)) {
      return std::unexpected(flow_error::invalid_description);
    }

    if (std::ranges::find(routes_, node.target) == routes_.end()) {
      return std::unexpected(flow_error::unauthorized_route);
    }

    if (node.accesses.size() > limits_.accesses - accesses) {
      return std::unexpected(flow_error::frontier_exhausted);
    }

    accesses += node.accesses.size();
  }

  if (accesses > backing.accesses.size()) {
    return std::unexpected(flow_error::invalid_storage);
  }

  for (auto const &lease : backing.leases.first(resources)) {
    if (lease) {
      return std::unexpected(flow_error::invalid_storage);
    }
  }

  for (auto const &bound : plan.bindings) {
    if (bound.lease == nullptr || bound.lease->root() != &account_ ||
        bound.lease->identity() != bound.identity ||
        (bound.transfer_source &&
         (bound.transfer_source != bound.lease ||
          std::ranges::count(plan.bindings, bound.lease, &binding::lease) !=
              1))) {
      return std::unexpected(flow_error::invalid_binding);
    }
  }

  auto reachable = scratch.first(count * count);
  if (auto graph = build_reachability(plan, reachable); !graph) {
    return std::unexpected(graph.error());
  }
  if (validate) {
    if (auto result = validate(context, plan, reachable); !result)
      return std::unexpected(result.error());
  }

  std::size_t index = 0;

  for (std::size_t id = 0; id < count; ++id) {
    for (auto const &requested : plan.nodes[id].accesses) {
      auto const transfers = requested.ownership == lease_ownership::transfer;
      if (transfers && (requested.resource >= plan.bindings.size() ||
                        !plan.bindings[requested.resource].transfer_source)) {
        return std::unexpected(flow_error::invalid_binding);
      }
      if (!transfers && requested.ownership != lease_ownership::borrow) {
        return std::unexpected(flow_error::invalid_description);
      }

      auto const bound = bind_range(plan, requested);
      if (!bound) {
        return std::unexpected(bound.error());
      }
      for (auto const &prior : backing.accesses.first(index)) {
        if (prior.node_ != id && reachable[prior.node_ * count + id] == 0 &&
            reachable[id * count + prior.node_] == 0 &&
            conflicts(*bound, {prior.bytes_, prior.writable_})) {
          return std::unexpected(flow_error::conflicting_access);
        }
      }

      for (auto const *active = head_; active != nullptr;
           active = active->next_) {
        for (auto const &prior :
             active->storage_.accesses.first(active->accesses_)) {
          if (conflicts(*bound, {prior.bytes_, prior.writable_})) {
            return std::unexpected(flow_error::conflicting_access);
          }
        }
      }

      auto &saved = backing.accesses[index++];

      saved.node_ = id;
      saved.resource_ = requested.resource;
      saved.offset_ = requested.offset;
      saved.bytes_ = bound->bytes;
      saved.writable_ = bound->writable;
      saved.transfers_ = transfers;
    }
  }

  for (std::size_t i = 0; i < plan.bindings.size(); ++i) {
    if (plan.bindings[i].transfer_source &&
        std::ranges::none_of(backing.accesses.first(index),
                             [i](access_slot const &saved) {
                               return saved.resource_ == i && saved.transfers_;
                             })) {
      return std::unexpected(flow_error::invalid_binding);
    }
  }

  // All remaining work after the ledger commits is infallible. No access
  // entries or node rights are visible through the gate before publication.
  if (!plan.future.empty()) {
    auto reserved = account_.try_reserve(
        plan.future, backing.promises.first(plan.future.size()));
    if (!reserved) {
      return std::unexpected(reservation_error(reserved.error()));
    }
  }

  for (std::size_t i = 0; i < plan.bindings.size(); ++i) {
    auto const &bound = plan.bindings[i];
    if (bound.transfer_source) {
      backing.leases[i] = std::move(*bound.transfer_source);
    } else {
      backing.leases[i] = *bound.lease;
    }
  }

  std::size_t first_access = 0;

  for (std::size_t id = 0; id < count; ++id) {
    auto const &described = plan.nodes[id];
    auto &record = backing.nodes[id];

    record.state_.store(node_slot::phase::pending, std::memory_order_relaxed);
    record.target_ = described.target;
    record.kind_ = described.kind;
    record.first_access_ = first_access;
    record.access_count_ = described.accesses.size();
    first_access += record.access_count_;
  }

  std::ranges::copy(plan.edges, backing.edges.begin());

  slot.nodes_ = count;
  slot.edges_ = plan.edges.size();
  slot.accesses_ = accesses;
  slot.bindings_ = plan.bindings.size();
  slot.promises_ = plan.future.size();
  slot.cancelled_.store(false, std::memory_order_relaxed);
  slot.generation_ = ++generation_;
  slot.next_ = head_;
  head_ = &slot;
  ++active_;

  return flow_handle(*this, slot, slot.generation_);
}

auto root_gate::owns(flow_handle flow) const noexcept -> bool {
  return flow.gate_ == this && flow.slot_->generation_ == flow.generation_;
}

auto root_gate::try_cancel(flow_handle flow) noexcept
    -> std::expected<void, flow_error> {
  transaction const entry{transaction_};

  if (!entry.acquired) {
    return std::unexpected(flow_error::contended);
  }

  if (!owns(flow)) {
    return std::unexpected(flow_error::invalid_flow);
  }

  flow.slot_->cancelled_.store(true, std::memory_order_release);

  return {};
}

auto root_gate::try_start(flow_handle flow, node_id id) noexcept
    -> std::expected<stage, flow_error> {
  using enum node_slot::phase;

  transaction const entry{transaction_};

  if (!entry.acquired) {
    return std::unexpected(flow_error::contended);
  }

  if (!owns(flow)) {
    return std::unexpected(flow_error::invalid_flow);
  }

  auto &slot = *flow.slot_;

  if (id >= slot.nodes_) {
    return std::unexpected(flow_error::frontier_exhausted);
  }

  auto const &backing = slot.storage_;

  auto &record = backing.nodes[id];

  if (record.state_.load(std::memory_order_relaxed) != pending) {
    return std::unexpected(flow_error::already_started);
  }

  bool skip = record.kind_ == stage_kind::useful &&
              slot.cancelled_.load(std::memory_order_relaxed);

  for (auto const &edge : backing.edges.first(slot.edges_)) {
    if (edge.successor != id) {
      continue;
    }

    auto const previous =
        backing.nodes[edge.predecessor].state_.load(std::memory_order_acquire);
    if (previous == pending || previous == running) {
      return std::unexpected(flow_error::not_ready);
    }

    skip |= edge.policy == dependency::require_success && previous != success;
  }

  if (skip) {
    record.state_.store(stopped, std::memory_order_release);
    return std::unexpected(flow_error::skipped);
  }

  for (auto const &access :
       backing.accesses.subspan(record.first_access_, record.access_count_)) {
    if (access.resource_ >= slot.bindings_ &&
        !backing.leases[access.resource_]) {
      backing.leases[access.resource_] =
          backing.promises[access.resource_ - slot.bindings_].materialize();
    }
  }

  record.state_.store(running, std::memory_order_relaxed);

  return stage(slot, record);
}

auto root_gate::try_retire(flow_handle flow,
                           std::span<memory::lease> outputs) noexcept
    -> std::expected<void, flow_error> {
  using enum node_slot::phase;

  transaction const entry{transaction_};

  if (!entry.acquired) {
    return std::unexpected(flow_error::contended);
  }

  if (!owns(flow)) {
    return std::unexpected(flow_error::invalid_flow);
  }

  auto &slot = *flow.slot_;

  auto const &backing = slot.storage_;

  if (!outputs.empty() && (outputs.size() != slot.promises_ ||
                           std::ranges::any_of(outputs, [](auto const &lease) {
                             return static_cast<bool>(lease);
                           }))) {
    return std::unexpected(flow_error::invalid_storage);
  }

  for (auto const &node : backing.nodes.first(slot.nodes_)) {
    auto const phase = node.state_.load(std::memory_order_acquire);
    if (phase == pending || phase == running) {
      return std::unexpected(flow_error::not_ready);
    }
  }

  for (std::size_t i = 0; i < outputs.size(); ++i) {
    outputs[i] = std::move(backing.leases[slot.bindings_ + i]);
  }

  for (auto &lease : backing.leases.first(slot.bindings_ + slot.promises_)) {
    lease.reset();
  }

  for (auto &promise : backing.promises.first(slot.promises_)) {
    promise.reset();
  }

  auto **link = &head_;
  while (*link != &slot) {
    link = &(*link)->next_;
  }

  *link = slot.next_;
  slot.next_ = nullptr;
  slot.generation_ = 0;
  --active_;

  return {};
}

stage::stage(stage &&other) noexcept
    : flow_(std::exchange(other.flow_, nullptr)),
      node_(std::exchange(other.node_, nullptr)) {}

auto stage::operator=(stage &&other) noexcept -> stage & {
  if (this != &other) {
    finish(outcome::stopped);

    flow_ = std::exchange(other.flow_, nullptr);
    node_ = std::exchange(other.node_, nullptr);
  }

  return *this;
}

stage::~stage() { finish(outcome::stopped); }

auto stage::target() const noexcept -> route { return node_->target_; }

auto stage::stop_requested() const noexcept -> bool {
  return flow_->cancelled_.load(std::memory_order_acquire);
}

auto stage::find_access(std::size_t index) const noexcept
    -> access_slot const * {
  if (node_ == nullptr || index >= node_->access_count_) {
    return nullptr;
  }

  return &flow_->storage_.accesses[node_->first_access_ + index];
}

auto stage::bytes(std::size_t index) const noexcept
    -> std::expected<byte_view, flow_error> {
  if (auto const *access = find_access(index)) {
    return access->bytes_;
  }

  return std::unexpected(flow_error::invalid_range);
}

auto stage::writable_bytes(std::size_t index) const noexcept
    -> std::expected<writable_view, flow_error> {
  auto const *access = find_access(index);
  if (access == nullptr) {
    return std::unexpected(flow_error::invalid_range);
  }
  if (access->writable_.empty()) {
    return std::unexpected(flow_error::access_denied);
  }

  return access->writable_;
}

auto stage::identity(std::size_t index) const noexcept
    -> std::expected<memory::unit_identity, flow_error> {
  if (auto const *access = find_access(index)) {
    return flow_->storage_.leases[access->resource_].identity();
  }

  return std::unexpected(flow_error::invalid_range);
}

auto stage::retain(std::size_t index, memory::access_mode mode) const noexcept
    -> std::expected<memory::lease, flow_error> {
  auto const *access = find_access(index);
  if (!access)
    return std::unexpected(flow_error::invalid_range);
  if (mode == memory::access_mode::read_write && access->writable_.empty())
    return std::unexpected(flow_error::access_denied);

  auto slice = flow_->storage_.leases[access->resource_].slice(
      access->offset_, access->bytes_.size(), mode);
  if (!slice)
    return std::unexpected(flow_error::invalid_range);

  return std::move(*slice);
}

void stage::finish(outcome result) noexcept {
  flow_ = nullptr;

  auto *node = std::exchange(node_, nullptr);
  if (node != nullptr) {
    using enum node_slot::phase;

    auto phase = failed;
    if (result == outcome::success) {
      phase = success;
    } else if (result == outcome::stopped) {
      phase = stopped;
    }
    // The slot and its backing may be retired immediately after this store.
    node->state_.store(phase, std::memory_order_release);
  }
}

} // namespace sched_flow::flow

#include <sched-flow/flow.hpp>

#include <array>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <source_location>
#include <thread>
#include <utility>

namespace {
thread_local bool forbid_allocations = false;
}

void *operator new(std::size_t size) {
  if (!forbid_allocations) {
    if (void *address = std::malloc(size == 0 ? 1 : size); address != nullptr) {
      return address;
    }
  }
  std::abort();
}

void *operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void *address) noexcept { std::free(address); }
void operator delete[](void *address) noexcept { ::operator delete(address); }
void operator delete(void *address, std::size_t) noexcept {
  ::operator delete(address);
}
void operator delete[](void *address, std::size_t) noexcept {
  ::operator delete[](address);
}

namespace {
namespace flow = sched_flow::flow;
namespace memory = sched_flow::memory;
using enum flow::flow_error;
using enum memory::access_mode;

void check(bool condition, std::source_location const source =
                               std::source_location::current()) {
  if (!condition) {
    std::fprintf(stderr, "%s:%u: check failed\n", source.file_name(),
                 source.line());
    std::abort();
  }
}

template <class Result>
auto failed_with(Result const &result, flow::flow_error error) -> bool {
  return !result && result.error() == error;
}

constexpr auto cpu = flow::route{flow::domain::cpu, 7, 1};
constexpr auto io = flow::route{flow::domain::io, 7, 2};
constexpr auto routes = std::array{cpu, io};

struct fixture {
  memory::root_account root;
  flow::root_gate gate{root, routes, {2, 4, 4, 4, 4}};
  memory::unit_slot input{root};
  memory::unit_slot output{root};
  std::array<std::byte, 8> bytes{};
  std::array<std::byte, 8> future{};

  fixture() { check(root.configure(16, 1, 4).has_value()); }

  auto reserve_input() -> memory::lease {
    auto const request = memory::reserve_request{&input, bytes, bytes.size()};
    memory::reservation reserved;
    check(root.try_reserve(std::span{&request, 1}, std::span{&reserved, 1})
              .has_value());
    return reserved.materialize();
  }
};

struct storage {
  std::array<flow::node_slot, 4> nodes{};
  std::array<flow::access_slot, 4> accesses{};
  std::array<flow::edge, 4> edges{};
  std::array<memory::lease, 4> leases{};
  std::array<memory::reservation, 4> promises{};
  std::array<std::uint8_t, 16> scratch{};
  flow::flow_slot slot;

  explicit storage(flow::root_gate &gate)
      : slot(gate, {nodes, accesses, edges, leases, promises}) {}

  auto accept(flow::root_gate &gate, flow::description const &plan) {
    return gate.try_accept(slot, plan, scratch);
  }
};

void validation_and_reuse() {
  forbid_allocations = true;
  fixture f;
  storage records{f.gate};
  auto input = f.reserve_input();
  auto const old_identity = input.identity();
  input.reset();
  input = f.reserve_input();
  auto const read_lease = input.slice(0, 4, read_only);
  check(read_lease.has_value());

  auto binding = std::array{flow::binding{&*read_lease, old_identity},
                            flow::binding{&input, input.identity()}};
  auto read = std::array{flow::access{0, 0, 4, memory::access_mode::read_only}};
  auto write = std::array{flow::access{1, 2, 1, read_write}};
  auto const nodes = std::array{flow::node{cpu, read}, flow::node{io, write}};
  auto const direct = std::array{flow::edge{0, 1}};
  auto plan = flow::description{nodes, direct, binding, {}};
  check(failed_with(records.accept(f.gate, plan), invalid_binding));
  binding[0].identity = read_lease->identity();
  read[0].length = std::numeric_limits<std::size_t>::max();
  check(failed_with(records.accept(f.gate, plan), invalid_range));
  read[0].length = 4;
  read[0].mode = read_write;
  check(failed_with(records.accept(f.gate, plan), access_denied));
  read[0].mode = memory::access_mode::read_only;
  plan.edges = {};
  check(failed_with(records.accept(f.gate, plan), conflicting_access));
  auto const cycle = std::array{flow::edge{0, 1}, flow::edge{1, 0}};
  plan.edges = cycle;
  check(failed_with(records.accept(f.gate, plan), cyclic_dependency));

  plan.edges = direct;
  auto accepted = records.accept(f.gate, plan);
  check(accepted.has_value());
  check(failed_with(f.gate.try_start(*accepted, 2), frontier_exhausted));
  check(failed_with(f.gate.try_start(*accepted, 1), not_ready));
  auto first = f.gate.try_start(*accepted, 0);
  check(first.has_value());
  check(failed_with(first->bytes(1), invalid_range));
  first->finish(flow::outcome::success);
  auto second = f.gate.try_start(*accepted, 1);
  check(second.has_value());
  second->finish(flow::outcome::success);
  check(f.gate.try_retire(*accepted).has_value());
  auto next = records.accept(f.gate, plan);
  check(next.has_value());
  check(failed_with(f.gate.try_start(*accepted, 0), invalid_flow));
  check(f.gate.try_cancel(*next).has_value());
  check(failed_with(f.gate.try_start(*next, 0), skipped));
  check(failed_with(f.gate.try_start(*next, 1), skipped));
  check(f.gate.try_retire(*next).has_value());
  forbid_allocations = false;
}

void sealed_descendants_publish_and_keep_storage() {
  fixture f;
  storage records{f.gate};
  storage other{f.gate};
  auto input = f.reserve_input();
  auto const binding = std::array{flow::binding{&input, input.identity()}};
  auto const future =
      std::array{memory::reserve_request{&f.output, f.future, f.future.size()}};
  auto const producer = std::array{flow::access{0, 0, 4, read_write},
                                   flow::access{1, 0, 8, read_write}};
  auto const consumer = std::array{flow::access{1, 0, 8, read_only}};
  auto const nodes =
      std::array{flow::node{cpu, producer}, flow::node{io, consumer}};
  auto const edges = std::array{flow::edge{0, 1}};
  auto const plan = flow::description{nodes, edges, binding, future};
  check(f.root.try_set_cap(15).has_value());
  check(failed_with(records.accept(f.gate, plan), capacity_exhausted));
  check(f.root.try_usage()->reserved == 0 && f.output.idle());
  check(f.root.try_set_cap(16).has_value());
  auto accepted = records.accept(f.gate, plan);
  check(accepted.has_value());
  check(f.root.try_usage()->reserved == 8);
  input.reset();
  check(!f.input.idle());
  auto const fresh = flow::description{nodes, edges, {}, {}};
  f.gate.seal_roots();
  check(failed_with(other.accept(f.gate, fresh), roots_sealed));

  auto start = f.gate.try_start(*accepted, 0);
  check(start.has_value() && start->target() == cpu);
  check(f.root.try_usage()->reserved == 0 &&
        f.root.try_usage()->retained == 16);
  check(failed_with(f.gate.try_retire(*accepted), not_ready));
  check(failed_with(f.gate.try_start(*accepted, 0), already_started));
  std::jthread worker([task = std::move(*start)]() mutable {
    forbid_allocations = true;
    auto bytes = task.writable_bytes(1);
    check(bytes && bytes->size() == 8);
    (*bytes)[3] = std::byte{42};
    task.finish(flow::outcome::success);
  });
  for (;;) {
    auto next = f.gate.try_start(*accepted, 1);
    if (failed_with(next, not_ready)) {
      std::this_thread::yield();
      continue;
    }
    check(next.has_value() && next->target() == io);
    check(failed_with(next->writable_bytes(0), access_denied));
    check(next->bytes(0)->data()[3] == std::byte{42});
    check(next->identity(0)->owner == &f.output);
    next->finish(flow::outcome::success);
    break;
  }
  memory::lease result;
  std::array<memory::lease, 2> invalid_results{};
  check(failed_with(f.gate.try_retire(*accepted, invalid_results),
                    invalid_storage));
  check(!f.input.idle() && !f.output.idle());
  check(f.gate.try_retire(*accepted, std::span{&result, 1}).has_value());
  check(f.input.idle() && !f.output.idle());
  check(result.bytes()[3] == std::byte{42});
  result.reset();
  check(f.output.idle());
}

void sharing_and_transitive_failure() {
  fixture f;
  auto input = f.reserve_input();
  storage records{f.gate};
  storage second{f.gate};
  storage third{f.gate};
  auto const binding = std::array{flow::binding{&input, input.identity()}};
  auto const read = std::array{flow::access{0, 0, 4, read_only}};
  auto const disjoint = std::array{flow::access{0, 4, 4, read_write}};
  auto const can_share = std::array{
      flow::node{cpu, read}, flow::node{io, disjoint}, flow::node{io, read}};
  auto const sharing_plan = flow::description{can_share, {}, binding, {}};
  auto const unrelated_reader = std::array{flow::node{cpu, read}};
  auto const other_plan = flow::description{unrelated_reader, {}, binding, {}};
  auto const sharing = records.accept(f.gate, sharing_plan);
  auto const other = second.accept(f.gate, other_plan);
  check(sharing && other);
  check(failed_with(third.accept(f.gate, other_plan), frontier_exhausted));
  for (std::size_t id = 0; id < can_share.size(); ++id) {
    auto active = f.gate.try_start(*sharing, id);
    check(active.has_value());
    active->finish(flow::outcome::success);
  }
  auto shared_reader = f.gate.try_start(*other, 0);
  check(shared_reader.has_value());
  shared_reader->finish(flow::outcome::success);
  check(f.gate.try_retire(*sharing).has_value());
  check(f.gate.try_retire(*other).has_value());

  auto const write = std::array{flow::access{0, 0, 8, read_write}};
  auto const ordered = std::array{flow::node{cpu, write}, flow::node{io, {}},
                                  flow::node{io, read}};
  auto const edges = std::array{flow::edge{0, 1}, flow::edge{1, 2}};
  auto const order_plan = flow::description{ordered, edges, binding, {}};
  check(failed_with(f.gate.try_accept(records.slot, order_plan,
                                      std::span{records.scratch}.first(8)),
                    invalid_storage));
  auto const accepted = records.accept(f.gate, order_plan);
  check(accepted.has_value());
  auto producer = f.gate.try_start(*accepted, 0);
  check(producer.has_value());
  producer->finish(flow::outcome::failed);
  check(failed_with(f.gate.try_start(*accepted, 2), not_ready));
  check(failed_with(f.gate.try_start(*accepted, 1), skipped));
  check(failed_with(f.gate.try_start(*accepted, 2), skipped));
  check(f.gate.try_retire(*accepted).has_value());

  auto const unauthorized =
      std::array{flow::node{flow::route{flow::domain::cpu, 8, 1}, {}}};
  check(failed_with(records.accept(f.gate, {unauthorized, {}, {}, {}}),
                    unauthorized_route));
}

void skip_and_cleanup_release() {
  fixture f;
  storage records{f.gate};
  auto const future =
      std::array{memory::reserve_request{&f.output, f.future, f.future.size()}};
  auto const write = std::array{flow::access{0, 0, 8, read_write}};
  auto const nodes = std::array{flow::node{cpu, {}}, flow::node{io, write},
                                flow::node{io, {}, flow::stage_kind::cleanup}};
  auto const edges = std::array{
      flow::edge{0, 1}, flow::edge{1, 2, flow::dependency::after_terminal}};
  auto accepted =
      records.accept(f.gate, flow::description{nodes, edges, {}, future});
  check(accepted.has_value());
  f.gate.seal_roots();
  {
    auto running = f.gate.try_start(*accepted, 0);
    check(running.has_value());
    check(!running->stop_requested());
    check(f.gate.try_cancel(*accepted).has_value());
    check(running->stop_requested());
    check(failed_with(f.gate.try_start(*accepted, 1), not_ready));
    // Dropping the started right publishes stopped.
  }
  check(failed_with(f.gate.try_start(*accepted, 1), skipped));
  check(f.root.try_usage()->reserved == 8);
  auto cleanup = f.gate.try_start(*accepted, 2);
  check(cleanup.has_value());
  cleanup->finish(flow::outcome::success);
  check(f.gate.try_retire(*accepted).has_value());
  check(f.root.try_usage()->reserved == 0 && f.output.idle());
}

void concurrent_roots_cannot_own_conflicting_writes() {
  fixture f;
  storage first{f.gate};
  storage second{f.gate};
  auto input = f.reserve_input();
  auto const binding = std::array{flow::binding{&input, input.identity()}};
  auto const write = std::array{flow::access{0, 0, 8, read_write}};
  auto const nodes = std::array{flow::node{cpu, write}};
  auto const plan = flow::description{nodes, {}, binding, {}};
  std::barrier start{2};
  std::expected<flow::flow_handle, flow::flow_error> a;
  std::expected<flow::flow_handle, flow::flow_error> b;
  {
    std::jthread worker([&] {
      start.arrive_and_wait();
      a = first.accept(f.gate, plan);
    });
    start.arrive_and_wait();
    b = second.accept(f.gate, plan);
  }
  check(a.has_value() != b.has_value());
  auto const &rejected = a ? b : a;
  check(rejected.error() == contended ||
        rejected.error() == conflicting_access);
  auto sequential = (a ? second : first).accept(f.gate, plan);
  check(failed_with(sequential, conflicting_access));
  auto const accepted = a ? *a : *b;
  auto stage = f.gate.try_start(accepted, 0);
  check(stage.has_value());
  stage->finish(flow::outcome::success);
  check(f.gate.try_retire(accepted).has_value());
}

void seal_races_with_root_publication() {
  fixture f;
  storage accepted_slot{f.gate};
  storage later_slot{f.gate};
  auto const nodes = std::array{flow::node{cpu, {}}, flow::node{io, {}}};
  auto const edges = std::array{flow::edge{0, 1}};
  auto const plan = flow::description{nodes, edges, {}, {}};
  std::barrier start{2};
  std::expected<flow::flow_handle, flow::flow_error> accepted;
  {
    std::jthread racing([&] {
      start.arrive_and_wait();
      accepted = accepted_slot.accept(f.gate, plan);
    });
    start.arrive_and_wait();
    f.gate.seal_roots();
  }
  check(failed_with(later_slot.accept(f.gate, plan), roots_sealed));
  if (!accepted) {
    check(accepted.error() == roots_sealed);
    return;
  }
  auto root = f.gate.try_start(*accepted, 0);
  check(root.has_value());
  check(failed_with(f.gate.try_start(*accepted, 1), not_ready));
  root->finish(flow::outcome::success);
  auto descendant = f.gate.try_start(*accepted, 1);
  check(descendant.has_value());
  descendant->finish(flow::outcome::success);
  check(f.gate.try_retire(*accepted).has_value());
}

} // namespace

int main() {
  validation_and_reuse();
  sealed_descendants_publish_and_keep_storage();
  sharing_and_transitive_failure();
  skip_and_cleanup_release();
  concurrent_roots_cannot_own_conflicting_writes();
  for (int attempt = 0; attempt < 64; ++attempt) {
    seal_races_with_root_publication();
  }
}

#include <sched-flow/flow.hpp>

#include <array>
#include <cstdlib>

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#error The installed consumer must be built without exceptions
#endif

int main() {
  namespace flow = sched_flow::flow;

  namespace memory = sched_flow::memory;

  memory::root_account root;
  if (!root.configure(8, 1, 1)) {
    return 1;
  }

  auto const routes = std::array{flow::route{flow::domain::cpu, 1, 1},
                                 flow::route{flow::domain::io, 1, 2}};
  flow::root_gate gate{root, routes, {1, 2, 1, 2, 1}};

  std::array<flow::node_slot, 2> node_slots{};

  std::array<flow::access_slot, 2> access_slots{};

  std::array<flow::edge, 1> edge_slots{};

  std::array<memory::lease, 1> leases{};

  std::array<memory::reservation, 1> promises{};

  std::array<std::uint8_t, 4> scratch{};

  flow::flow_slot slot{
      gate, {node_slots, access_slots, edge_slots, leases, promises}};

  std::array<std::byte, 8> bytes{};

  memory::unit_slot unit{root};
  auto const future =
      std::array{memory::reserve_request{&unit, bytes, bytes.size()}};
  auto const write = std::array{
      flow::access{0, 0, bytes.size(), memory::access_mode::read_write}};
  auto const read = std::array{
      flow::access{0, 0, bytes.size(), memory::access_mode::read_only}};
  auto const nodes =
      std::array{flow::node{routes[0], write}, flow::node{routes[1], read}};

  auto const edges = std::array{flow::edge{0, 1}};

  auto active = gate.try_accept(slot, {nodes, edges, {}, future}, scratch);
  if (!active) {
    return 2;
  }

  gate.seal_roots();

  auto producer = gate.try_start(*active, 0);
  if (!producer) {
    std::abort();
  }

  producer->writable_bytes(0)->front() = std::byte{1};
  producer->finish(flow::outcome::success);

  auto consumer = gate.try_start(*active, 1);
  if (!consumer || consumer->bytes(0)->front() != std::byte{1}) {
    std::abort();
  }

  consumer->finish(flow::outcome::success);

  return gate.try_retire(*active) && unit.idle() ? 0 : 3;
}

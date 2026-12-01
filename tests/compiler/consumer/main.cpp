#include "plan.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <source_location>

namespace {
namespace flow = sched_flow::flow;
namespace memory = sched_flow::memory;
namespace cpu = sched_flow::cpu;
namespace generated = sched_flow_generated::recipe_example;

void check(bool value,
           std::source_location where = std::source_location::current()) {
  if (!value) {
    std::fprintf(stderr, "check failed at line %u\n", where.line());
    std::abort();
  }
}
} // namespace

void produce(unsigned char *) noexcept;
unsigned char consume(unsigned char const *) noexcept;

int main() {
  constexpr std::array routes{flow::route{flow::domain::cpu, 1, 1}};
  constexpr std::array write{
      flow::access{0, 0, 8, memory::access_mode::read_write}};
  constexpr std::array read{
      flow::access{0, 0, 8, memory::access_mode::read_only}};
  std::array nodes{flow::node{routes[0], write}, flow::node{routes[0], read}};
  constexpr std::array edges{flow::edge{0, 1}};
  static_assert(generated::node_produce == 0 && generated::node_consume == 1);
  check(generated::nodes.size() == nodes.size() &&
        generated::edges.size() == edges.size());
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    auto const &actual = generated::nodes[i];
    auto const &explicit_node = nodes[i];
    check(actual.target == explicit_node.target &&
          actual.kind == explicit_node.kind && actual.accesses.size() == 1);
    auto const left = actual.accesses.front();
    auto const right = explicit_node.accesses.front();
    check(left.resource == right.resource && left.offset == right.offset &&
          left.length == right.length && left.mode == right.mode);
  }
  check(generated::edges[0].predecessor == edges[0].predecessor &&
        generated::edges[0].successor == edges[0].successor &&
        generated::edges[0].policy == edges[0].policy);

  memory::root_account root;
  check(root.configure(8, 1, 1).has_value());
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
  std::array future{memory::reserve_request{&unit, bytes, bytes.size()}};
  std::array short_future{memory::reserve_request{&unit, bytes, 7}};
  auto short_range =
      gate.try_accept(slot, generated::describe({}, short_future), scratch);
  check(!short_range && short_range.error() == flow::flow_error::invalid_range);
  for (auto description : {flow::description{nodes, edges, {}, future},
                           generated::describe({}, future)}) {
    bytes.fill(std::byte{});
    auto active = gate.try_accept(slot, description, scratch);
    check(active.has_value());
    auto early = gate.try_start(*active, 1);
    check(!early && early.error() == flow::flow_error::not_ready);
    auto producer = gate.try_start(*active, 0);
    check(producer.has_value());
    auto writable = producer->writable_bytes(0);
    check(writable.has_value());
    produce(reinterpret_cast<unsigned char *>(writable->data()));
    producer->finish(flow::outcome::success);
    auto consumer = gate.try_start(*active, 1);
    check(consumer.has_value());
    auto readable = consumer->bytes(0);
    check(readable.has_value() &&
          consume(reinterpret_cast<unsigned char const *>(readable->data())) ==
              37);
    consumer->finish(flow::outcome::success);
    check(gate.try_retire(*active).has_value() && unit.idle());
  }

  auto const selected = generated::kernel_affine;
  constexpr cpu::kernel_manifest manual{};
  check(selected.kind == manual.kind && selected.isa == manual.isa &&
        selected.numerical == manual.numerical &&
        selected.stores == manual.stores &&
        selected.probe_hops == manual.probe_hops &&
        selected.probe_rounds_per_segment == manual.probe_rounds_per_segment &&
        selected.prefetch_next == manual.prefetch_next);
  sched_flow::execution::fixed_thread_pool pool{1, 2};
  auto const scheduler = pool.get_vector_scheduler();
  auto const manual_handle = cpu::register_kernel(scheduler, manual);
  auto const generated_handle = cpu::register_kernel(scheduler, selected);
  check(!manual_handle &&
        manual_handle.error() == cpu::kernel_error::unsupported &&
        !generated_handle && generated_handle.error() == manual_handle.error());
}

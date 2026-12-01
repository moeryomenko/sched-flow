#include <sched-flow/memory.hpp>

#include <array>
#include <atomic>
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
namespace mem = sched_flow::memory;

template <class T>
void check(T const &condition, std::source_location const source =
                                   std::source_location::current()) {
  if (!static_cast<bool>(condition)) {
    std::fprintf(stderr, "%s:%u: check failed\n", source.file_name(),
                 source.line());
    std::abort();
  }
}

void usage(mem::root_account const &root, std::size_t retained,
           std::size_t reserved, std::size_t cap) {
  auto const actual = root.try_usage();
  check(actual);
  check(actual->retained == retained && actual->reserved == reserved &&
        actual->cap == cap);
}

void shared_input_and_promised_output() {
  forbid_allocations = true;
  constexpr auto kib = std::size_t{1024};
  mem::root_account root;
  check(root.configure(192 * kib, 4 * kib, 2));
  mem::unit_slot input_slot(root);
  mem::unit_slot output_slot(root);
  alignas(64) std::array<std::byte, 128 * kib> input_bytes{};
  alignas(64) std::array<std::byte, 64 * kib> output_bytes{};
  std::array const requests{
      mem::reserve_request{&input_slot, input_bytes, 96 * kib + 1, 64},
      mem::reserve_request{&output_slot, output_bytes, 63 * kib + 1, 64}};
  std::array<mem::reservation, 2> promised;
  check(root.try_reserve(requests, promised));
  usage(root, 0, 192 * kib, 192 * kib);
  auto io_input = promised[0].materialize();
  usage(root, 128 * kib, 64 * kib, 192 * kib);
  auto ts_input = std::move(io_input);
  auto ves_input = ts_input;
  auto const identity = ves_input.identity();
  check(identity == ts_input.identity() && identity.owner == &input_slot);
  check(ves_input.root() == &root && ves_input.capacity() == 128 * kib);
  check(ves_input.alignment() == 64 &&
        ves_input.mode() == mem::access_mode::read_write);
  auto left = ves_input.slice(0, 12, mem::access_mode::read_write);
  auto right = ves_input.slice(12, 14, mem::access_mode::read_only);
  check(left && right && left->identity() == identity &&
        right->identity() == identity);
  check(left->writable_bytes() && left->bytes().data() == input_bytes.data());
  check(right->bytes().data() == input_bytes.data() + 12);
  check(right->writable_bytes() ==
        std::unexpected(mem::memory_error::access_denied));
  auto escalation = right->slice(1, 1, mem::access_mode::read_write);
  auto range_failure = right->slice(0, std::numeric_limits<std::size_t>::max(),
                                    mem::access_mode::read_only);
  check(!escalation && escalation.error() == mem::memory_error::access_denied);
  check(!range_failure &&
        range_failure.error() == mem::memory_error::invalid_range);
  auto kernel_obligation = ts_input;
  auto output = promised[1].materialize();
  usage(root, 192 * kib, 0, 192 * kib);
  check(root.try_set_cap(188 * kib) ==
        std::unexpected(mem::memory_error::capacity_exhausted));
  ts_input.reset();
  ves_input.reset();
  left->reset();
  right->reset();
  usage(root, 192 * kib, 0, 192 * kib);
  kernel_obligation.reset();
  check(input_slot.idle() && !output_slot.idle());
  usage(root, 64 * kib, 0, 192 * kib);
  check(root.try_set_cap(64 * kib));
  output.reset();
  check(root.try_set_cap(192 * kib));
  check(root.try_reserve(std::span{requests}.first(1),
                         std::span{promised}.first(1)));
  auto reused = promised[0].materialize();
  check(reused.identity().owner == identity.owner &&
        reused.identity().generation > identity.generation);
  reused.reset();
  usage(root, 0, 0, 192 * kib);
  forbid_allocations = false;
}

void checked_batch_and_abandonment() {
  using enum mem::memory_error;
  auto const maximum = std::numeric_limits<std::size_t>::max();
  check(mem::rounded_capacity({.bytes = 1, .alignment = 32, .quantum = 16}) ==
        32);
  check(mem::rounded_capacity({.bytes = maximum, .alignment = 2}) ==
        std::unexpected(overflow));
  check(mem::rounded_capacity({.bytes = 1, .alignment = 3}) ==
        std::unexpected(invalid_request));
  mem::root_account root;
  check(root.try_usage() == std::unexpected(invalid_configuration));
  check(root.configure(32, 0, 2) == std::unexpected(invalid_configuration));
  check(root.configure(31, 16, 2) == std::unexpected(invalid_configuration));
  if constexpr (sizeof(std::size_t) > 4) {
    check(root.configure(maximum, 1, 2) == std::unexpected(overflow));
  }
  check(root.configure(32, 16, 2));
  check(root.configure(32, 16, 2) == std::unexpected(invalid_configuration));
  mem::unit_slot first(root);
  mem::unit_slot second(root);
  alignas(32) std::array<std::byte, 64> backing{};
  std::array requests{
      mem::reserve_request{&first, std::span{backing}.first(32), 17, 16},
      mem::reserve_request{&second, std::span{backing}.last(32), 1, 16}};
  std::array<mem::reservation, 2> pending;
  check(root.try_reserve(requests, pending) ==
        std::unexpected(capacity_exhausted));
  check(!pending[0] && !pending[1] && first.idle() && second.idle());
  usage(root, 0, 0, 32);
  check(root.try_set_cap(64));
  requests[1].backing = std::span{backing}.subspan(31, 17);
  check(root.try_reserve(requests, pending) ==
        std::unexpected(misaligned_backing));
  requests[1].backing = std::span{backing}.last(15);
  check(root.try_reserve(requests, pending) == std::unexpected(short_backing));
  requests[1].backing = std::span{backing}.subspan(16, 32);
  check(root.try_reserve(requests, pending) ==
        std::unexpected(overlapping_backing));
  requests[1].backing = std::span{backing}.last(32);
  requests[1].unit = &first;
  check(root.try_reserve(requests, pending) ==
        std::unexpected(overlapping_backing));
  requests[1].unit = &second;
  check(root.try_reserve(requests, pending));
  check(!first.idle() && !second.idle());
  std::array<mem::reservation, 2> other;
  check(root.try_reserve(requests, other) == std::unexpected(busy_unit));
  check(root.try_set_cap(32) == std::unexpected(capacity_exhausted));
  {
    mem::reservation abandon = std::move(pending[0]);
    check(abandon && !pending[0]);
  }
  check(!pending[0].materialize());
  usage(root, 0, 32, 64);
  pending[1].reset();
  usage(root, 0, 0, 64);
}

void conservative_import() {
  using enum mem::memory_error;
  mem::root_account origin;
  mem::root_account consumer;
  mem::root_account third;
  check(origin.configure(48, 16, 1) && consumer.configure(32, 32, 1) &&
        third.configure(64, 32, 1));
  mem::unit_slot input(origin);
  mem::unit_slot imported(consumer);
  mem::unit_slot unrelated(third);
  alignas(16) std::array<std::byte, 48> bytes{};
  mem::reserve_request const request{&input, bytes, 20, 16};
  mem::reservation reservation;
  check(origin.try_reserve(std::span{&request, 1}, std::span{&reservation, 1}));
  auto source = reservation.materialize();
  auto slice = source.slice(5, 2, mem::access_mode::read_only);
  check(slice);
  auto rejected = consumer.try_import(imported, *slice);
  check(!rejected && rejected.error() == capacity_exhausted);
  check(imported.idle());
  usage(consumer, 0, 0, 32);
  check(consumer.try_set_cap(64));
  auto adopted = consumer.try_import(imported, *slice);
  check(adopted && adopted->capacity() == 48 &&
        adopted->identity() != source.identity());
  check(adopted->bytes().data() == bytes.data() + 5 &&
        adopted->bytes().size() == 2);
  check(adopted->mode() == mem::access_mode::read_only &&
        adopted->root() == &consumer);
  auto chained = third.try_import(unrelated, *adopted);
  check(!chained && chained.error() == unsupported_import);
  source.reset();
  slice->reset();
  usage(origin, 48, 0, 48);
  usage(consumer, 64, 0, 64);
  adopted->reset();
  check(input.idle() && imported.idle() && unrelated.idle());
  usage(origin, 0, 0, 48);
  usage(consumer, 0, 0, 64);
}

void concurrent_admission() {
  constexpr int workers = 12;
  constexpr int rounds = 100;
  constexpr int cap = 4;
  mem::root_account root;
  check(root.configure(cap, 1, 1));
  std::barrier ready(workers + 1);
  std::barrier admitted(workers + 1);
  std::barrier release(workers + 1);
  std::array<std::jthread, workers> threads;
  std::atomic<int> accepted{0};
  for (int index = 0; index < workers; ++index) {
    threads[index] = std::jthread([&, index] {
      forbid_allocations = true;
      mem::unit_slot slot(root);
      std::array<std::byte, 1> backing{};
      mem::reserve_request const request{&slot, backing, 1};
      for (int round = 0; round < rounds; ++round) {
        ready.arrive_and_wait();
        mem::reservation pending;
        std::expected<void, mem::memory_error> status;
        do {
          status =
              root.try_reserve(std::span{&request, 1}, std::span{&pending, 1});
        } while (!status && status.error() == mem::memory_error::contention);
        mem::lease held;
        if (status) {
          accepted.fetch_add(1, std::memory_order_relaxed);
          if (index % 2 == 0) {
            held = pending.materialize();
          }
        } else {
          check(status.error() == mem::memory_error::capacity_exhausted &&
                !pending);
        }
        admitted.arrive_and_wait();
        release.arrive_and_wait();
        if (pending && round % 2 == 0) {
          held = pending.materialize();
        }
      }
      forbid_allocations = false;
    });
  }
  for (int round = 0; round < rounds; ++round) {
    ready.arrive_and_wait();
    admitted.arrive_and_wait();
    auto const usage = root.try_usage();
    check(usage && usage->retained + usage->reserved == cap &&
          usage->cap == cap);
    check(accepted.exchange(0, std::memory_order_relaxed) == cap);
    check(root.try_set_cap(cap - 1) ==
          std::unexpected(mem::memory_error::capacity_exhausted));
    release.arrive_and_wait();
  }
  for (auto &thread : threads) {
    thread.join();
  }
  usage(root, 0, 0, cap);
}

void concurrent_lease_release() {
  constexpr int workers = 8;
  mem::root_account root;
  check(root.configure(32, 16, 1));
  mem::unit_slot slot(root);
  std::array<std::byte, 32> backing{};
  mem::reserve_request const request{&slot, backing, 12};
  mem::reservation pending;
  check(root.try_reserve(std::span{&request, 1}, std::span{&pending, 1}));
  auto lease = pending.materialize();
  auto const identity = lease.identity();
  std::barrier release(workers + 1);
  std::array<std::jthread, workers> threads;
  for (auto &thread : threads) {
    thread = std::jthread([&, reference = lease] {
      forbid_allocations = true;
      auto sublease = reference.slice(2, 4, mem::access_mode::read_only);
      check(sublease && sublease->identity() == identity);
      release.arrive_and_wait();
      sublease->reset();
      forbid_allocations = false;
    });
  }
  lease.reset();
  usage(root, 32, 0, 32);
  release.arrive_and_wait();
  for (auto &thread : threads) {
    thread.join();
  }
  check(slot.idle());
  usage(root, 0, 0, 32);
}
} // namespace

int main() {
  shared_input_and_promised_output();
  checked_batch_and_abandonment();
  conservative_import();
  concurrent_admission();
  concurrent_lease_release();
}

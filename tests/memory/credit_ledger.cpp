#include "../../src/memory/credit_ledger.hpp"

#include <array>
#include <cstdlib>
#include <limits>

namespace {
using namespace sched_flow::memory::detail;

void check(bool value) {
  if (!value)
    std::abort();
}

void test_debt_and_shrink() {
  std::array<credit_owner_storage, 2> slots{};
  credit_ledger ledger{slots, 20};
  auto const first = ledger.attach(0).value();
  auto const second = ledger.attach(1).value();
  check(!ledger.attach(0));
  check(ledger.grow(first, 15) && ledger.grow(second, 5));
  auto const live = ledger.reserve(first, 8).value();
  check(ledger.publish(live) && !ledger.publish(live));
  auto const inflight = ledger.reserve(first, 7).value();
  check(ledger.snapshot(first)->reserved == 7);
  ledger.set_budget(12);
  check(ledger.debt() == 8);
  check(!ledger.grow(second, 6) && !ledger.reserve(second, 1));
  auto const old_shrink = ledger.request_shrink(first, 10).value();
  auto const shrink = ledger.request_shrink(first, 7).value();
  check(!ledger.acknowledge(old_shrink));
  check(!ledger.acknowledge(shrink));
  check(!ledger.publish(inflight));
  check(!ledger.acknowledge(shrink));
  check(ledger.release_cached(first, 1));
  check(ledger.acknowledge(shrink));
  check(!ledger.acknowledge(shrink));
  check(ledger.debt() == 0 && ledger.committed() == 12);
  check(!ledger.reserve(first, 1));
  check(ledger.reserve(second, 5).has_value());
}

void test_transfer_and_delayed_growth() {
  std::array<credit_owner_storage, 2> slots{};
  credit_ledger ledger{slots, 20};
  auto const source = ledger.attach(0).value();
  auto const destination = ledger.attach(1).value();
  check(ledger.grow(source, 12) && ledger.grow(destination, 8));
  check(ledger.publish(ledger.reserve(source, 12).value()));
  auto const reservation = ledger.reserve(destination, 6).value();
  check(!ledger.transfer_cached(source, destination, 3));
  check(ledger.snapshot(source)->cached == 12);
  check(ledger.transfer_cached(source, destination, 2));
  check(ledger.snapshot(destination)->cached == 2);
  check(ledger.snapshot(source)->cached == 10);
  check(ledger.cancel(reservation) && !ledger.cancel(reservation));
  auto const shrink = ledger.request_shrink(source, 0).value();
  check(!ledger.grow(destination, 9));
  check(ledger.transfer_cached(source, destination, 6));
  check(!ledger.acknowledge(shrink));
  check(ledger.release_cached(source, 4));
  check(ledger.acknowledge(shrink));
  check(ledger.grow(destination, 20));
  check(ledger.detach(source));
  auto const successor = ledger.attach(0).value();

  check(successor.generation != source.generation);

  check(!ledger.release_cached(source, 0));
  check(!ledger.acknowledge(shrink));
}

void test_maximum_and_budget_recovery() {
  constexpr auto max = std::numeric_limits<std::size_t>::max();

  std::array<credit_owner_storage, 2> slots{};
  credit_ledger ledger{slots, max};
  auto const first = ledger.attach(0).value();
  auto const second = ledger.attach(1).value();
  check(ledger.grow(first, max));
  check(!ledger.grow(second, 1));
  auto const ticket = ledger.reserve(first, max).value();
  ledger.set_budget(0);
  check(ledger.debt() == max);
  ledger.set_budget(max);
  check(!ledger.publish(ticket));
  check(ledger.snapshot(first)->reserved == 0);
  check(ledger.publish(ledger.reserve(first, max).value()));
  check(!ledger.reserve(first, 1));
}
} // namespace

int main() {
  test_debt_and_shrink();

  test_transfer_and_delayed_growth();

  test_maximum_and_budget_recovery();
}

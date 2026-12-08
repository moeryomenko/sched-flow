#include "../../src/memory/adaptive_epoch.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
namespace detail = sched_flow::memory::detail;

void require(bool valid, const char *reason) {
  if (!valid)
    throw std::runtime_error(reason);
}

void replay() {
  constexpr std::size_t owner_count = 4;

  constexpr std::size_t ceiling = 256;
  auto domain =
      std::make_shared<detail::adaptive_credit_domain>(owner_count, ceiling);

  std::array<detail::adaptive_epoch_owner, owner_count> owners;

  std::array<detail::adaptive_epoch_sample, owner_count> samples;

  for (std::size_t i = 0; i < owner_count; ++i) {
    owners[i] = {domain->attach(i).value(), 32, 128};
    samples[i] = {detail::capacity_id{i / 2, 0}, detail::adaptive_counters{}};
  }

  detail::adaptive_epoch_controller controller{
      domain, owners, {true, ceiling, 8, 0}, 2};
  std::array<detail::adaptive_heap_credit, owner_count> holders{
      {{domain, owners[0].credit},
       {domain, owners[1].credit},
       {domain, owners[2].credit},
       {domain, owners[3].credit}}};
  const auto capture = [&](unsigned epoch, std::string_view stage,
                           std::size_t target) {
    std::size_t committed = 0;

    std::cout << "{\"schema_version\":1,\"execution_mode\":\"diagnostic\","
              << "\"epoch\":" << epoch << ",\"stage\":\"" << stage
              << "\",\"target_bytes\":" << target
              << ",\"debt_bytes\":" << domain->debt() << ",\"owners\":[";

    for (std::size_t i = 0; i < owners.size(); ++i) {
      auto const id = owners[i].credit;
      auto const value = domain->snapshot(id).value();

      require(value.cached + value.reserved <= value.committed,
              "owner exceeds committed credit");
      committed += value.committed;

      if (i)
        std::cout << ',';

      std::cout << "{\"slot\":" << id.slot
                << ",\"generation\":" << id.generation
                << ",\"committed_bytes\":" << value.committed
                << ",\"cached_bytes\":" << value.cached
                << ",\"reserved_bytes\":" << value.reserved
                << ",\"shrink_target_bytes\":";
      if (value.shrink_target)
        std::cout << *value.shrink_target;
      else
        std::cout << "null";

      std::cout << '}';
    }

    require(committed <= ceiling &&
                domain->debt() == committed - std::min(committed, target),
            "aggregate credit accounting mismatch");
    std::cout << "],\"committed_bytes\":" << committed << "}\n";
  };

  for (unsigned epoch = 0; epoch < 40; ++epoch) {
    for (auto &sample : samples) {
      sample.counters->attempts += 4;
      sample.counters->misses += 4;
    }

    const bool pressure = epoch >= 16 && epoch < 20;
    if (epoch == 16)
      require(holders[0].admit(1, 32) == 32, "cannot retain fixture credit");

    require(controller.run(samples, 1, ceiling, pressure),
            "controller rejected diagnostic input");
    const auto normal = controller.state() == detail::adaptive_pressure::normal;
    const auto target = normal ? ceiling : 0;

    capture(epoch, "publication", target);
    if (epoch == 19)
      holders[0].consume(32);

    for (auto &holder : holders)
      holder.reconcile();

    capture(epoch, "reconciliation", target);
    if (epoch >= 16 && epoch < 19)
      require(domain->debt() == ceiling / owner_count &&
                  domain->snapshot(owners[0].credit)->shrink_target == 0,
              "shrink cleared before cached credit returned");
    if (epoch == 19)
      require(domain->debt() == 0, "shrink acknowledgement left pressure debt");
    if (epoch == 15 || epoch == 39)
      for (auto const &owner : owners)
        require(domain->snapshot(owner.credit)->committed ==
                    ceiling / owner_count,
                "equal demand did not converge to equal credit");
  }
}
} // namespace

int main() {
  try {
    replay();
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

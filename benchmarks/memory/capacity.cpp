#include "../cpu-workloads/contention_fixture.hpp"

#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/cache_budget.hpp>

#include <barrier>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <sys/resource.h>
#include <vector>

namespace {
namespace mem = sched_flow::memory;
namespace cf = contention_fixture;

struct allocation {
  void *pointer{};
  unsigned tag{};
  unsigned destination{};
  unsigned born{};
  unsigned due{};
};

struct owner_stats {
  cpu_fixture::observations placement;
  bool bound{};
  std::uint64_t requested{}, satisfied{}, freed{}, remote{}, vector_requests{};
  std::uint64_t cross_round_frees{}, system_allocations{};
  std::uint64_t post_retirement_remote_frees{};
  std::optional<unsigned> retired_round;
  unsigned max_held_rounds{};
  cf::ns allocation_time{}, free_time{};
};

struct epoch_sample {
  unsigned round;
  std::size_t target;
  std::size_t committed;
  std::size_t cached_or_reserved;
  std::size_t debt;
  std::size_t remote_pending;
};

unsigned bounded_number(std::string_view text, unsigned limit) {
  unsigned value{};

  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size() || value > limit)
    throw std::invalid_argument("value outside fixture bounds");

  return value;
}

unsigned batch_width(std::string_view lifetime, unsigned round) {
  if (lifetime == "short")
    return 1;
  if (lifetime == "mixed")
    return round % 2 ? 4 : 1;

  return round % 8 ? 1 : 8;
}

unsigned hold_rounds(std::string_view lifetime, unsigned round) {
  if (lifetime == "mixed" && round % 4 == 1)
    return 2;
  if (lifetime == "heavy-tailed" && round % 8 == 0)
    return 7;

  return 0;
}

auto worker_core_groups(std::string_view text, unsigned expected)
    -> std::vector<std::optional<std::uint64_t>> {
  std::vector<std::optional<std::uint64_t>> groups;

  for (;;) {
    const auto comma = text.find(',');

    const auto field = text.substr(0, comma);
    if (field == "-")
      groups.emplace_back(std::nullopt);
    else
      groups.emplace_back(bounded_number(field, expected - 1));

    if (comma == std::string_view::npos)
      break;

    text.remove_prefix(comma + 1);
  }

  if (groups.size() != expected)
    throw std::invalid_argument("supply one core group per worker");

  return groups;
}

std::optional<std::uint64_t> peak_rss_bytes() {
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0 || usage.ru_maxrss <= 0)
    return std::nullopt;
  return static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;
}

void run(std::string_view policy, unsigned bytes, unsigned batches,
         unsigned remote, unsigned ves, std::string_view lifetime,
         std::span<const int> cpus, unsigned seed, std::string_view transition,
         std::span<const std::optional<std::uint64_t>> core_groups,
         bool detailed) {
  const auto rss_before = peak_rss_bytes();

  const auto workers = static_cast<unsigned>(cpus.size());

  constexpr unsigned width_limit = 8;

  constexpr std::size_t per_owner = 64 * 1024;
  const auto budget = (workers + 1) * per_owner;
  const auto initial_budget =
      transition == "budget-recovery" ? budget / 4 : budget;
  const auto final_budget = policy == "fixed"                  ? initial_budget
                            : transition == "budget-reduction" ? budget / 4
                                                               : budget;

  const auto transition_round = batches / 2;

  const bool retirement = transition == "worker-retirement";

  const bool use_shared = bytes > 4096;

  std::unique_ptr<mem::cache_budget_domain> fixed;

  std::shared_ptr<mem::scheduler_resource> shared;

  std::unique_ptr<mem::adaptive_cache> adaptive;

  std::vector<std::shared_ptr<mem::worker_resource>> resources;

  if (policy == "adaptive") {
    mem::adaptive_cache_options options;

    options.workers = workers;
    options.budget = initial_budget;
    options.minimum = per_owner / 2;

    if (detailed)
      options.statistics = mem::adaptive_statistics::detailed;

    adaptive = std::make_unique<mem::adaptive_cache>(options);
    if (!core_groups.empty() && !adaptive->set_worker_cores(core_groups))
      throw std::runtime_error("adaptive controller rejected worker topology");
    if (use_shared)
      shared = adaptive->shared_resource();

    const auto handles = adaptive->workers();
    resources.assign(handles.begin(), handles.end());
  } else {
    const auto fixed_capacity = initial_budget / (workers + 1);
    const std::vector slots(
        workers + static_cast<unsigned>(use_shared),
        mem::cache_budget_slot{fixed_capacity, fixed_capacity, fixed_capacity});

    fixed = std::make_unique<mem::cache_budget_domain>(initial_budget, slots);
    if (use_shared)
      shared = std::make_shared<mem::scheduler_resource>(
          mem::scheduler_resource_options{}, *fixed, workers);

    for (unsigned owner = 0; owner < workers; ++owner)
      resources.push_back(
          std::make_shared<mem::worker_resource>(*fixed, owner));
  }

  std::vector<allocation> objects(workers * width_limit);
  std::vector<allocation> retained(workers);
  std::vector<owner_stats> stats(workers);

  std::atomic_bool invalid{};

  std::barrier gate(static_cast<std::ptrdiff_t>(workers));

  std::vector<epoch_sample> epochs;
  if (adaptive && transition != "none")
    epochs.reserve(batches);

  std::size_t peak_committed{}, peak_outstanding{}, peak_remote{};

  cf::ns peak_backlog_age{};

  std::size_t peak_internal_fragmentation{}, peak_usable{}, peak_requested{};
  const auto elapsed = cf::run_workers(
      workers, {},
      [&](unsigned owner, const std::atomic_bool &,
          cf::clock_type::time_point deadline) noexcept {
        auto &row = stats[owner];
        auto &resource = *resources[owner];
        row.bound = row.placement.pin(cpus[owner]) && resource.bind();

        if (!row.bound)
          invalid.store(true);

        gate.arrive_and_wait();

        if (invalid.load()) {
          if (row.bound)
            resource.retire();

          return;
        }

        const auto release = [&](allocation &object, unsigned source,
                                 unsigned batch) {
          if (object.destination != owner || !object.pointer ||
              object.due > batch)
            return;

          const auto *payload = static_cast<std::byte *>(object.pointer);
          if (std::to_integer<unsigned>(payload[0]) != object.tag ||
              std::to_integer<unsigned>(payload[bytes - 1]) != object.tag)
            invalid.store(true);

          const auto start = cf::clock_type::now();

          if (shared)
            shared->deallocate(object.pointer, bytes,
                               alignof(std::max_align_t));
          else
            resources[source]->deallocate(object.pointer, bytes,
                                          alignof(std::max_align_t));

          row.free_time += cf::clock_type::now() - start;
          object.pointer = nullptr;
          ++row.freed;

          row.remote += source != owner;
          if (retirement && source == workers - 1 && batch >= transition_round)
            ++row.post_retirement_remote_frees;

          row.cross_round_frees += batch > object.born;
          row.max_held_rounds =
              std::max(row.max_held_rounds, batch - object.born);
        };

        unsigned round = 0;
        for (unsigned batch = 0; batch < batches; ++batch) {
          round = batch;
          if (retirement && batch == transition_round) {
            if (owner == workers - 1) {
              resource.retire();

              row.retired_round = batch;
              row.placement.sample();
              row.placement.verify(cpus[owner]);

              gate.arrive_and_drop();

              return;
            }

            gate.arrive_and_wait();
          }

          const auto active_workers =
              retirement && batch >= transition_round ? workers - 1 : workers;
          const bool retirement_payload = retirement && owner == workers - 1 &&
                                          batch + 1 == transition_round;
          const auto width = batch_width(lifetime, batch);

          const auto hold =
              std::min(retirement_payload ? 3U : hold_rounds(lifetime, batch),
                       batches - 1 - batch);

          const auto allocate = [&](allocation &object, unsigned index,
                                    unsigned delay) {
            const unsigned id =
                batch * workers * width_limit + owner * width_limit + index + 1;
            const bool vector =
                (row.requested * 37 + owner * 13 + seed) % 100 < ves;
            row.vector_requests += vector;
            object.born = batch;
            object.due = batch + delay;
            object.tag = (id + static_cast<std::uint64_t>(seed)) % 251;
            object.destination =
                (row.requested * 61 + owner * 17 + seed) % 100 < remote
                    ? (owner + 1) % active_workers
                    : owner;

            if (retirement_payload)
              object.destination = 0;

            ++row.requested;

            const mem::allocation_properties properties{
                delay > 0 ? mem::lifetime::flow : mem::lifetime::task,
                vector ? mem::domain::vector : mem::domain::task,
                mem::latency_class::normal, object.destination != owner};

            auto &allocator =
                shared ? static_cast<mem::memory_resource &>(*shared)
                       : static_cast<mem::memory_resource &>(resource);

            const auto start = cf::clock_type::now();

            object.pointer = allocator.try_allocate(
                bytes, alignof(std::max_align_t), properties);
            row.allocation_time += cf::clock_type::now() - start;

            if (object.pointer) {
              ++row.satisfied;

              if (shared && shared->origin(object.pointer) ==
                                mem::allocation_origin::system)
                ++row.system_allocations;

              auto *payload = static_cast<std::byte *>(object.pointer);
              payload[0] = std::byte{static_cast<unsigned char>(object.tag)};
              payload[bytes - 1] = payload[0];
            }
          };
          if (hold)
            allocate(retained[owner], 0, hold);

          if (retirement_payload && !retained[owner].pointer)
            invalid.store(true);

          const auto immediate = width - static_cast<unsigned>(hold != 0);
          for (unsigned index = 0; index < immediate; ++index) {
            allocate(objects[owner * width_limit + index], index + (hold != 0),
                     0);
          }

          if (detailed && adaptive)
            (void)resource.collect(0, 0); // Publish live owner metrics.
          gate.arrive_and_wait();

          if (detailed) {
            if (owner == 0 && adaptive) {
              const auto usage = adaptive->usage();

              const auto requested = usage.metrics.requested_live;

              const auto usable = usage.metrics.usable_live;
              if (requested && usable >= requested &&
                  (!peak_requested ||
                   usable - requested > peak_internal_fragmentation)) {
                peak_internal_fragmentation = usable - requested;
                peak_usable = usable;
                peak_requested = requested;
              }
            }

            gate.arrive_and_wait();
          }

          for (const auto source :
               {owner, (owner + active_workers - 1) % active_workers}) {
            const auto source_immediate =
                batch + 1 == transition_round && retirement &&
                        source == workers - 1
                    ? 0U
                    : width - static_cast<unsigned>(!retirement && hold != 0);
            for (unsigned index = 0; index < source_immediate; ++index)
              release(objects[source * width_limit + index], source, batch);

            release(retained[source], source, batch);

            if (active_workers == 1)
              break;
          }
          if (owner == 0 && active_workers != workers)
            release(retained[workers - 1], workers - 1, batch);

          gate.arrive_and_wait();

          if (owner == 0) {
            if (adaptive) {
              const auto usage = adaptive->usage();

              peak_committed = std::max(peak_committed, usage.committed);
              peak_outstanding =
                  std::max(peak_outstanding, usage.cached_or_reserved);

              peak_remote = std::max(peak_remote, usage.remote_pending);
              if (usage.remote_pending || usage.remote_withheld)
                peak_backlog_age = std::max(
                    peak_backlog_age,
                    std::chrono::duration_cast<cf::ns>(usage.backlog_age));

              if (usage.committed > budget || usage.cached_or_reserved > budget)
                invalid.store(true);

              const auto target =
                  batch < transition_round ? initial_budget : final_budget;

              adaptive->update(target, false);
              if (transition != "none") {
                const auto after = adaptive->usage();

                if (after.committed > budget ||
                    after.cached_or_reserved > budget)
                  invalid.store(true);

                epochs.push_back({batch, target, after.committed,
                                  after.cached_or_reserved, after.debt,
                                  after.remote_pending});
              }
            }

            if (cf::clock_type::now() >= deadline)
              invalid.store(true);
          }

          gate.arrive_and_wait();

          (void)resource.collect(width_limit * 2, 4);

          gate.arrive_and_wait();

          if (invalid.load())
            break;
        }

        if (invalid.load()) {
          for (const auto source : {owner, (owner + workers - 1) % workers}) {
            release(retained[source], source, round + 8);

            if (workers == 1)
              break;
          }
          if (owner == 0 && retirement && round >= transition_round)
            release(retained[workers - 1], workers - 1, round + 8);
        }

        gate.arrive_and_wait();

        resource.retire();

        row.placement.sample();
        row.placement.verify(cpus[owner]);
      });

  std::uint64_t allocated{}, freed{};

  std::uint64_t after_retirement{};

  for (const auto &row : stats) {
    allocated += row.satisfied;
    freed += row.freed;
    after_retirement += row.post_retirement_remote_frees;

    if (!row.placement.verified)
      throw std::runtime_error("owner CPU placement did not verify");
  }

  if (elapsed.failed || invalid.load() || allocated == 0 ||
      allocated != freed || (retirement && after_retirement != 1))
    throw std::runtime_error("allocator work or retirement did not verify");

  mem::adaptive_cache_usage final{};

  std::size_t retire_pending{}, retire_withheld{};

  unsigned maintenance_passes{};

  if (adaptive) {
    final = adaptive->usage();
    retire_pending = final.remote_pending;

    retire_withheld = final.remote_withheld;
    while ((final.remote_pending || final.remote_withheld || final.debt) &&
           maintenance_passes < 128) {
      adaptive->update(0, true);

      ++maintenance_passes;
      final = adaptive->usage();
    }
    if (final.remote_pending || final.remote_withheld || final.debt ||
        final.metrics.requested_live) {
      std::cerr << "retirement pending=" << final.remote_pending
                << " withheld=" << final.remote_withheld
                << " debt=" << final.debt
                << " requested_live=" << final.metrics.requested_live << '\n';

      throw std::runtime_error(
          "retired allocator still has live or pending work");
    }
  }

  std::cout << std::boolalpha << "{\"schema_version\":1,\"policy\":\"" << policy
            << "\",\"object_bytes\":" << bytes << ",\"budget_bytes\":" << budget
            << ",\"batches\":" << batches << ",\"seed\":" << seed
            << ",\"remote_free_percent\":" << remote
            << ",\"ves_percent\":" << ves << ",\"lifetime\":\"" << lifetime
            << "\",\"wall_ns\":" << elapsed.wall.count()
            << ",\"detailed_statistics\":" << detailed;

  const auto rss_after = peak_rss_bytes();

  std::cout << ",\"process_peak_rss\":{\"unit\":\"bytes\",";
  if (rss_before && rss_after && *rss_after >= *rss_before)
    std::cout << "\"status\":\"available\",\"before\":" << *rss_before
              << ",\"after\":" << *rss_after
              << ",\"increase\":" << *rss_after - *rss_before;
  else
    std::cout << "\"status\":\"unavailable\",\"reason\":\"invalid-or-missing-"
                 "rusage\"";

  std::cout << '}';
  if (transition != "none")
    std::cout << ",\"phase_transition\":\"" << transition
              << "\",\"transition_round\":" << transition_round
              << ",\"initial_budget_bytes\":" << initial_budget
              << ",\"final_phase_budget_bytes\":" << final_budget;

  if (adaptive) {
    std::cout << ",\"sampled_peak_committed_bytes\":" << peak_committed
              << ",\"sampled_peak_cached_or_reserved_bytes\":"
              << peak_outstanding
              << ",\"sampled_peak_remote_pending\":" << peak_remote
              << ",\"sampled_peak_remote_backlog_age_ns\":"
              << peak_backlog_age.count()
              << ",\"sampled_peak_internal_fragmentation_bytes\":"
              << peak_internal_fragmentation
              << ",\"fragmentation_sample_usable_bytes\":" << peak_usable
              << ",\"fragmentation_sample_requested_bytes\":" << peak_requested
              << ",\"remote_pending_at_retirement_bytes\":" << retire_pending
              << ",\"remote_withheld_at_retirement_bytes\":" << retire_withheld
              << ",\"successor_maintenance_passes\":" << maintenance_passes
              << ",\"final_remote_pending\":" << final.remote_pending
              << ",\"final_debt_bytes\":" << final.debt
              << ",\"allocator_metrics\":{\"allocations\":"
              << final.metrics.allocations
              << ",\"deallocations\":" << final.metrics.deallocations
              << ",\"cache_hits\":" << final.metrics.cache_hits
              << ",\"refills\":" << final.metrics.refills
              << ",\"overflows\":" << final.metrics.overflows
              << ",\"retained_bytes\":" << final.metrics.retained
              << ",\"reclaimed_slabs\":" << final.metrics.reclaimed_slabs
              << '}';
    if (transition != "none") {
      std::cout << ",\"credit_epochs\":[";

      bool first = true;
      for (const auto &epoch : epochs) {
        if (!first)
          std::cout << ',';

        first = false;

        std::cout << "{\"round\":" << epoch.round
                  << ",\"target_bytes\":" << epoch.target
                  << ",\"committed_bytes\":" << epoch.committed
                  << ",\"cached_or_reserved_bytes\":"
                  << epoch.cached_or_reserved
                  << ",\"debt_bytes\":" << epoch.debt
                  << ",\"remote_pending_bytes\":" << epoch.remote_pending
                  << '}';
      }

      std::cout << ']';
    }
  }

  if (!core_groups.empty()) {
    std::cout << ",\"worker_core_groups\":[";

    bool first = true;
    for (const auto group : core_groups) {
      if (!first)
        std::cout << ',';

      first = false;

      if (group)
        std::cout << *group;
      else
        std::cout << "null";
    }

    std::cout << ']';
  }

  std::cout << ",\"allocation_route\":\""
            << (shared ? "shared-scheduler" : "worker-cache") << '\"';
  std::cout << ",\"owners\":[";

  for (unsigned owner = 0; owner < workers; ++owner) {
    const auto &row = stats[owner];
    if (owner)
      std::cout << ',';

    std::cout << "{\"slot\":" << owner << ",\"generation\":1,\"active\":true"
              << ",\"eligible_bytes\":" << row.requested * bytes
              << ",\"satisfied_bytes\":" << row.satisfied * bytes
              << ",\"system_allocations\":" << row.system_allocations
              << ",\"freed\":" << row.freed
              << ",\"remote_frees\":" << row.remote
              << ",\"vector_requests\":" << row.vector_requests
              << ",\"cross_round_frees\":" << row.cross_round_frees
              << ",\"max_held_rounds\":" << row.max_held_rounds
              << ",\"post_retirement_remote_frees\":"
              << row.post_retirement_remote_frees;
    if (row.retired_round)
      std::cout << ",\"retired_round\":" << *row.retired_round;

    std::cout << ",\"allocation_total_ns\":" << row.allocation_time.count()
              << ",\"free_total_ns\":" << row.free_time.count()
              << ",\"placement\":";
    cpu_fixture::print(row.placement);

    std::cout << '}';
  }

  std::cout << "]}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc < 9 || argc > 13)
      throw std::invalid_argument(
          "usage: capacity POLICY WORKERS BYTES BATCHES REMOTE_PERCENT "
          "VES_PERCENT LIFETIME CPU_LIST [SEED [PHASE_TRANSITION "
          "[CORE_GROUPS]]]");

    const std::string_view policy{argv[1]}, lifetime{argv[7]};
    const auto workers = cf::number(argv[2], 32);
    const auto bytes = cf::number(argv[3], 1048576);
    const auto remote = bounded_number(argv[5], 100);
    const auto batches = cf::number(argv[4], 10000);

    const std::string_view transition = argc >= 11 ? argv[10] : "none";
    if ((policy != "fixed" && policy != "adaptive") || bytes < 16 ||
        (workers == 1 && remote != 0) ||
        (lifetime != "short" && lifetime != "mixed" &&
         lifetime != "heavy-tailed") ||
        (transition != "none" && transition != "budget-reduction" &&
         transition != "budget-recovery" &&
         transition != "worker-retirement") ||
        (transition == "worker-retirement" &&
         (workers < 2 || batches < 4 || lifetime != "short")) ||
        (transition != "none" && batches < 2))
      throw std::invalid_argument("invalid capacity configuration");

    const auto groups = argc >= 12
                            ? worker_core_groups(argv[11], workers)
                            : std::vector<std::optional<std::uint64_t>>{};

    const bool detailed = argc == 13;
    if (detailed && std::string_view{argv[12]} != "diagnostic")
      throw std::invalid_argument("invalid capacity instrumentation mode");
    run(policy, bytes, batches, remote, bounded_number(argv[6], 100), lifetime,
        cf::worker_cpus(argv[8], workers),
        argc >= 10 ? bounded_number(argv[9], UINT32_MAX) : 0, transition,
        groups, detailed);
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

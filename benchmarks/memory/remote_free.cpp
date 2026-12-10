#include "../cpu-workloads/contention_fixture.hpp"

#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/worker.hpp>

#include <atomic>
#include <barrier>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
namespace cf = contention_fixture;
namespace mem = sched_flow::memory;
constexpr std::size_t object_bytes = 64;
constexpr auto alignment = alignof(std::max_align_t);

struct item {
  std::byte *pointer{};
  cf::clock_type::time_point free_started{};
};

struct worker_stats {
  cpu_fixture::observations placement;
  unsigned allocations{}, frees{}, remote_frees{}, collected{};
  cf::ns allocation_time{}, free_time{}, collection_time{},
      max_enqueue_to_collect{};
};

unsigned freer(std::string_view route, unsigned owner, unsigned index,
               unsigned workers) {
  if (route == "ring")
    return (owner + 1) % workers;
  if (route == "one-to-many")
    return 0;
  if (route == "many-to-one")
    return 1 + index % (workers - 1);

  return owner;
}

unsigned drain(mem::worker_resource &resource, unsigned expected) {
  unsigned collected = 0;
  for (unsigned pass = 0; pass < 16 && collected < expected; ++pass)
    collected += resource.collect(expected - collected, 64);

  return collected;
}

void run(std::string_view route, std::string_view traffic, unsigned rounds,
         std::span<const int> cpus, bool retire_pending, bool adaptive) {
  const auto workers = static_cast<unsigned>(cpus.size());

  const unsigned width = traffic == "bursty" ? 64 : 8;
  const auto objects_per_round = traffic == "bursty" ? width / 8 : width;

  std::unique_ptr<mem::adaptive_cache> cache;

  std::vector<std::shared_ptr<mem::worker_resource>> resources;

  if (adaptive) {
    constexpr std::size_t per_owner = 64 * 1024;

    mem::adaptive_cache_options options;

    options.workers = workers;
    options.budget = (workers + 1) * per_owner;
    options.minimum = per_owner / 2;
    cache = std::make_unique<mem::adaptive_cache>(options);
    auto const handles = cache->workers();
    resources.assign(handles.begin(), handles.end());
  } else {
    for (unsigned i = 0; i < workers; ++i)
      resources.push_back(std::make_shared<mem::worker_resource>());
  }

  std::vector<item> objects(workers * width);
  std::vector<worker_stats> stats(workers);
  std::barrier gate(static_cast<std::ptrdiff_t>(workers));

  std::atomic_bool invalid{};

  bool stop = false;
  std::barrier round_end(static_cast<std::ptrdiff_t>(workers),
                         [&]() noexcept { stop = invalid.load(); });

  unsigned deferred = 0;

  cf::clock_type::time_point deferred_began;

  const auto last_active_round = rounds - (traffic == "bursty" ? 8 : 1);

  const auto owns = [&](unsigned owner) {
    if (route == "many-to-one")
      return owner == 0;
    if (route == "one-to-many")
      return owner != 0;

    return true;
  };

  const auto elapsed = cf::run_workers(
      workers, {},
      [&](unsigned id, const std::atomic_bool &,
          cf::clock_type::time_point deadline) {
        auto &row = stats[id];
        auto &resource = *resources[id];

        const bool bound = resource.bind();
        if (!bound || !row.placement.pin(cpus[id]))
          invalid.store(true);

        round_end.arrive_and_wait();

        if (stop) {
          if (bound)
            resource.retire();

          return;
        }

        for (unsigned round = 0; round < rounds; ++round) {
          const auto count = traffic != "bursty" || round % 8 == 0 ? width : 0U;
          if (owns(id))
            for (unsigned i = 0; i < count; ++i) {
              auto &entry = objects[id * width + i];

              const auto start = cf::clock_type::now();

              entry.pointer = static_cast<std::byte *>(
                  resource.try_allocate(object_bytes, alignment));
              row.allocation_time += cf::clock_type::now() - start;

              if (!entry.pointer) {
                invalid.store(true);
                continue;
              }

              ++row.allocations;
              *entry.pointer = std::byte((round + id * width + i) % 251);
            }

          gate.arrive_and_wait();

          for (unsigned owner = 0; owner < workers; ++owner) {
            if (!owns(owner))
              continue;
            for (unsigned i = 0; i < count; ++i) {
              if (freer(route, owner, i, workers) != id)
                continue;

              auto &entry = objects[owner * width + i];

              if (!entry.pointer)
                continue;

              if (*entry.pointer !=
                  std::byte((round + owner * width + i) % 251))
                invalid.store(true);

              entry.free_started = cf::clock_type::now();
              resources[owner]->deallocate(entry.pointer, object_bytes,
                                           alignment);
              row.free_time += cf::clock_type::now() - entry.free_started;
              ++row.frees;
              row.remote_frees += id != owner;
            }
          }

          gate.arrive_and_wait();

          if (owns(id) && count) {
            unsigned expected = 0;

            auto earliest = cf::clock_type::time_point::max();

            for (unsigned i = 0; i < count; ++i)
              if (freer(route, id, i, workers) != id) {
                ++expected;

                if (objects[id * width + i].pointer)
                  earliest =
                      std::min(earliest, objects[id * width + i].free_started);
              }

            if (retire_pending && id == 0 && round == last_active_round) {
              deferred = expected;
              deferred_began = earliest;
            } else if (expected) {
              const auto start = cf::clock_type::now();

              const auto collected = drain(resource, expected);

              const auto complete = cf::clock_type::now();
              row.collection_time += complete - start;
              row.collected += collected;

              if (earliest != cf::clock_type::time_point::max())
                row.max_enqueue_to_collect = std::max(
                    row.max_enqueue_to_collect,
                    std::chrono::duration_cast<cf::ns>(complete - earliest));

              if (collected != expected)
                invalid.store(true);
            }
          }

          if (cf::clock_type::now() >= deadline)
            invalid.store(true);

          round_end.arrive_and_wait();

          if (stop)
            break;
        }

        resource.retire();

        row.placement.sample();
        row.placement.verify(cpus[id]);

        if (!row.placement.verified)
          invalid.store(true);
      });
  if (elapsed.failed || invalid.load())
    throw std::runtime_error("remote-free correctness or placement failed");

  unsigned successor_collected = 0;

  cf::ns successor_collection{}, retirement_age{};

  std::vector<cpu_fixture::observations> successor_placement;

  if (retire_pending) {
    if (deferred != width ||
        deferred_began == cf::clock_type::time_point::max())
      throw std::runtime_error(
          "retirement did not defer the planned remote batch");

    const auto successor = cf::run_workers(
        1, cpus.first(1),
        [&](unsigned, const std::atomic_bool &, cf::clock_type::time_point) {
          auto &resource = *resources.front();

          if (!resource.bind())
            throw std::runtime_error(
                "successor could not bind retired resource");

          const auto start = cf::clock_type::now();

          successor_collected = drain(resource, deferred);

          const auto complete = cf::clock_type::now();
          successor_collection = complete - start;
          retirement_age = complete - deferred_began;

          const auto extra = resource.collect(1, 1024);
          resource.retire();

          if (successor_collected != deferred || extra)
            throw std::runtime_error(
                "successor did not drain exactly the retired batch");
        });

    if (successor.failed)
      throw std::runtime_error(
          "successor could not inspect the retired resource");

    successor_placement = successor.placement;
  }

  const auto expected = rounds * objects_per_round *
                        (route == "many-to-one"   ? 1
                         : route == "one-to-many" ? workers - 1
                                                  : workers);

  unsigned allocations = 0, frees = 0, remote = 0, collected = 0;
  for (const auto &row : stats) {
    allocations += row.allocations;
    frees += row.frees;
    remote += row.remote_frees;
    collected += row.collected;
  }

  if (allocations != expected || frees != expected ||
      remote != collected + successor_collected)
    throw std::runtime_error("remote-free workload did not reconcile");

  std::cout << "{\"schema_version\":1,\"route\":\"" << route
            << "\",\"traffic\":\"" << traffic << "\",\"rounds\":" << rounds
            << ",\"wall_ns\":" << elapsed.wall.count();
  if (adaptive)
    std::cout << ",\"adaptive\":true";

  if (retire_pending) {
    std::cout << ",\"retirement\":{\"owner\":0,\"deferred\":" << deferred
              << ",\"successor_collected\":" << successor_collected
              << ",\"collect_total_ns\":" << successor_collection.count()
              << ",\"enqueue_to_collect_upper_ns\":" << retirement_age.count()
              << ",\"placement\":";

    cpu_fixture::print(successor_placement.front());

    std::cout << '}';
  }

  std::cout << ",\"workers\":[";

  for (unsigned id = 0; id < workers; ++id) {
    const auto &row = stats[id];
    if (id)
      std::cout << ',';

    std::cout << "{\"worker\":" << id << ",\"allocations\":" << row.allocations
              << ",\"frees\":" << row.frees
              << ",\"remote_frees\":" << row.remote_frees
              << ",\"collected\":" << row.collected
              << ",\"allocation_total_ns\":" << row.allocation_time.count()
              << ",\"free_total_ns\":" << row.free_time.count()
              << ",\"collect_total_ns\":" << row.collection_time.count()
              << ",\"enqueue_to_collect_upper_ns\":"
              << row.max_enqueue_to_collect.count() << ",\"placement\":";
    cpu_fixture::print(row.placement);

    std::cout << '}';
  }

  std::cout << "]}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc != 6 && argc != 7)
      throw std::invalid_argument("usage: remote-free ROUTE TRAFFIC ROUNDS "
                                  "WORKERS CPU_LIST [retire-pending|adaptive]");

    const std::string_view route{argv[1]}, traffic{argv[2]};
    const auto rounds = cf::number(argv[3], 4096);
    const auto workers = cf::number(argv[4], 32);
    const std::string_view mode = argc == 7 ? argv[6] : "";
    const bool retire_pending = mode == "retire-pending";

    const bool adaptive = mode == "adaptive";
    if ((argc == 7 && !retire_pending && !adaptive) ||
        (retire_pending && route != "ring") ||
        (route != "local" && route != "ring" && route != "many-to-one" &&
         route != "one-to-many") ||
        (route != "local" && workers < 2) ||
        (traffic != "continuous" && traffic != "bursty") || rounds % 8 != 0)
      throw std::invalid_argument("invalid remote-free configuration");

    run(route, traffic, rounds, cf::worker_cpus(argv[5], workers),
        retire_pending, adaptive);
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

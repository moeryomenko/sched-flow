#include "workloads.hpp"

#include <algorithm>
#include <array>
#include <fstream>
#include <sched.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace pressure {
namespace {
constexpr auto unit_bytes = std::size_t{512} * 1024;
constexpr std::size_t unit_count = 8;
constexpr std::size_t mapped_bytes = unit_count * unit_bytes;
constexpr std::size_t retention_cap = 6 * unit_bytes;

struct mapping {
  std::byte *base{};
  ~mapping() {
    if (base)
      static_cast<void>(::munmap(base, mapped_bytes));
  }
};

struct sample {
  tick time{};
  std::optional<std::size_t> id;
  mem::retention_usage usage{};
  std::size_t mapped{};
  sf::runtime_hardware_metrics observed{};
  std::optional<std::size_t> rss{};
  std::optional<std::size_t> before_materialize{};
};

auto process_rss() -> std::optional<std::size_t> {
  std::ifstream proc("/proc/self/smaps_rollup");

  std::string line;
  while (std::getline(proc, line)) {
    if (line.starts_with("Rss:")) {
      const auto first = line.find_first_of("0123456789");
      if (first != std::string::npos)
        return std::stoull(line.substr(first)) * 1024;

      break;
    }
  }

  return std::nullopt;
}

void pmu(char const *name, std::optional<sf::runtime_pmu_count> counter) {
  std::cout << ",\"" << name << "\":";
  if (!counter) {
    std::cout << "null";
    return;
  }

  std::cout << "{\"raw\":" << counter->raw
            << ",\"enabled_ns\":" << counter->timing.time_enabled.count()
            << ",\"running_ns\":" << counter->timing.time_running.count();
  field("scaled", counter->timing.scale(counter->raw));

  std::cout << '}';
}
} // namespace

void memory_ramp(input &fixture, int cpu) {
  require(cpu >= 0 && cpu < CPU_SETSIZE, "invalid memory fixture CPU");
  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  CPU_SET(cpu, &affinity);
  require(::sched_setaffinity(0, sizeof(affinity), &affinity) == 0,
          "memory fixture CPU is outside the available affinity");
  const auto page_size = ::sysconf(_SC_PAGESIZE);
  require(page_size > 0 &&
              unit_bytes % static_cast<std::size_t>(page_size) == 0,
          "unsupported page geometry");
  const auto page = static_cast<std::size_t>(page_size);

  mem::root_account root;
  require(root.configure(retention_cap, page, 1).has_value(),
          "could not configure bounded retention");
  auto *address = ::mmap(nullptr, mapped_bytes, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  require(address != MAP_FAILED, "could not map bounded private payload");
  mapping mapping{static_cast<std::byte *>(address)};

  const auto bytes = std::span{mapping.base, mapped_bytes};

  std::array<std::unique_ptr<mem::unit_slot>, unit_count> slots;
  for (auto &slot : slots)
    slot = std::make_unique<mem::unit_slot>(root);

  std::array<mem::lease, unit_count> held;

  std::vector<unsigned char> residency(mapped_bytes / page);

  sf::runtime_hardware_sampler mapping_sampler;

  sf::runtime_hardware_sampler counters;
  if (!fixture.no_observers) {
    require(mapping_sampler.prepare({.mapping = bytes,
                                     .residency_scratch = residency,
                                     .sample_thread_pmu = false}) &&
                counters.prepare({.sample_host_vmstat = true}),
            "could not prepare hardware observation");
  }

  std::vector<sample> samples;
  samples.reserve(fixture.rows.size() + 2);

  const auto origin = clock::now() + 2ms;
  offer_schedule arrivals(fixture, origin);

  std::size_t expected_held = 0;

  const auto usage = [&] {
    const auto now = root.try_usage();
    require(now && now->cap == retention_cap &&
                now->retained + now->reserved <= now->cap,
            "root charge exceeded the fixture cap or was unavailable");

    return *now;
  };
  const auto collect = [&](std::optional<std::size_t> id,
                           std::optional<std::size_t> reserved) {
    sample result{.time = elapsed(origin),
                  .id = id,
                  .usage = usage(),
                  .mapped = mapping.base ? mapped_bytes : 0,
                  .before_materialize = reserved};

    require(result.usage.retained == expected_held &&
                result.usage.reserved == 0,
            "settled charge differs from owned leases");

    if (!fixture.no_observers) {
      counters.collect();
      result.observed = counters.latest();

      if (mapping.base) {
        mapping_sampler.collect();
        const auto mapping_sample = mapping_sampler.latest();

        result.observed.mapped_bytes = mapping_sample.mapped_bytes;
        result.observed.resident_bytes = mapping_sample.resident_bytes;
      }

      result.rss = process_rss();
    }

    samples.push_back(result);
  };
  std::this_thread::sleep_until(origin);

  collect(std::nullopt, std::nullopt);

  std::size_t peak_retained{}, peak_reserved{}, peak_charge{};

  unsigned capacity_rejections{};

  std::size_t discarded_units{};
  for (auto &item : fixture.rows) {
    if (item.planned >= fixture.cutoff)
      break;

    if (!arrivals.reached(item))
      break;

    const auto submitted = elapsed(origin);
    if (submitted >= fixture.cutoff)
      break;

    item.submit = submitted;
    const auto index = item.argument;
    auto block = bytes.subspan(index * unit_bytes, unit_bytes);

    std::optional<std::size_t> reserved_bytes;
    if (item.kind == "demand") {
      require(!held[index] && slots[index]->idle(),
              "demand repeated a live unit");
      const mem::reserve_request request{slots[index].get(), block, unit_bytes,
                                         page};

      mem::reservation reserved;
      const auto admission =
          root.try_reserve(std::span{&request, 1}, std::span{&reserved, 1});

      item.decision = elapsed(origin);

      if (admission) {
        item.accept = item.decision;

        const auto promised = usage();

        require(promised.retained == expected_held &&
                    promised.reserved == unit_bytes,
                "reservation charge disagrees with requested unit");
        reserved_bytes = promised.reserved;
        peak_reserved = std::max(peak_reserved, promised.reserved);
        peak_charge =
            std::max(peak_charge, promised.retained + promised.reserved);
        held[index] = reserved.materialize();
        require(held[index].capacity() == unit_bytes, "invalid lease extent");
        expected_held += unit_bytes;
        // A volatile write makes every page an actual private demand, even in
        // an optimized build. No page is touched for rejected reservations.
        const auto writable = held[index].writable_bytes();
        require(writable.has_value(), "lease does not permit demand writes");

        volatile std::byte *demand = writable->data();
        for (std::size_t offset = 0; offset < block.size(); offset += page)
          demand[offset] = std::byte{1};

        item.finish = elapsed(origin);
      } else {
        require(admission.error() == mem::memory_error::capacity_exhausted &&
                    expected_held == retention_cap && !reserved,
                "unexpected demand rejection");

        ++capacity_rejections;
        item.rejection = static_cast<unsigned>(admission.error());
      }
    } else {
      require(static_cast<bool>(held[index]), "return without an owned lease");

      item.accept = elapsed(origin);
      item.decision = item.accept;

      held[index].reset();

      expected_held -= unit_bytes;

      require(slots[index]->idle(), "returned unit remains in use");
      if (!fixture.alternate_policy) {
        require(::madvise(block.data(), block.size(), MADV_DONTNEED) == 0,
                "could not discard returned private pages");
        ++discarded_units;
      }
      item.finish = elapsed(origin);
    }
    collect(item.id, reserved_bytes);

    peak_retained = std::max(peak_retained, samples.back().usage.retained);
  }
  arrivals.join();

  const auto retained_at_end = usage().retained;

  for (auto &lease : held)
    lease.reset();

  expected_held = 0;

  require(
      std::ranges::all_of(slots, [](auto const &slot) { return slot->idle(); }),
      "cannot unmap live reuse unit");

  require(::munmap(mapping.base, mapped_bytes) == 0, "could not unmap payload");
  mapping.base = nullptr;

  collect(std::nullopt, std::nullopt);

  std::optional<std::size_t> incremental_rss;

  if (const auto baseline = samples.front().rss) {
    std::size_t peak = *baseline;

    for (auto const &result : samples)
      if (result.rss)
        peak = std::max(peak, *result.rss);

    incremental_rss = peak - *baseline;
  }

  std::cout << "{\"workload\":\"memory\",\"cpu\":" << cpu
            << ",\"policy\":{\"setting\":\""
            << (fixture.alternate_policy ? "keep-pages" : "discard-on-return")
            << "\",\"discarded_units\":" << discarded_units << '}'
            << ",\"observers_enabled\":" << !fixture.no_observers
            << ",\"unit_bytes\":" << unit_bytes
            << ",\"mapping_cap_bytes\":" << mapped_bytes
            << ",\"retention_cap_bytes\":" << retention_cap
            << ",\"peak_retained_bytes\":" << peak_retained
            << ",\"peak_reserved_bytes\":" << peak_reserved
            << ",\"peak_charge_bytes\":" << peak_charge
            << ",\"retained_before_cleanup_bytes\":" << retained_at_end
            << ",\"capacity_rejections\":" << capacity_rejections;

  field("incremental_sampled_process_rss_bytes", incremental_rss);

  std::cout << ",\"samples\":[";

  bool first = true;
  for (const auto &result : samples) {
    if (!first)
      std::cout << ',';

    first = false;

    const auto &hardware = result.observed;
    std::cout << "{\"sample_ns\":" << result.time
              << ",\"retained_bytes\":" << result.usage.retained
              << ",\"reserved_bytes\":" << result.usage.reserved
              << ",\"mapped_bytes\":" << result.mapped;
    field("id", result.id);
    field("reserved_before_materialize_bytes", result.before_materialize);

    field("observed_mapped_bytes", hardware.mapped_bytes);
    field("resident_bytes", hardware.resident_bytes);

    field("process_rss_bytes", result.rss);

    field("process_minor_faults", hardware.minor_page_faults);
    field("process_major_faults", hardware.major_page_faults);
    field("host_reclaim_stalls", hardware.reclaim_events);
    field("host_compaction_stalls", hardware.compaction_events);
    pmu("thread_cpu_cycles",
        hardware.cpu_cycles && hardware.pmu_scaling
            ? std::optional{sf::runtime_pmu_count{*hardware.cpu_cycles,
                                                  *hardware.pmu_scaling}}
            : std::nullopt);
    field("thread_llc_fill_estimate_bytes", hardware.memory_traffic);
    pmu("cache_misses", hardware.cache_misses);
    pmu("llc_read_misses", hardware.last_level_read_misses);

    std::cout << '}';
  }

  std::cout << ']';

  write_rows(fixture);
}
} // namespace pressure

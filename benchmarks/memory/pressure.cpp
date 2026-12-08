#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/resource.hpp>

#include <algorithm>
#include <array>
#include <barrier>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace mem = sched_flow::memory;

namespace {
using retired_blocks = std::array<std::uintptr_t, 4>;

std::optional<std::size_t> resident_pages(retired_blocks const &addresses,
                                          std::size_t bytes,
                                          std::size_t pages_per_block) {
#ifdef __linux__
  std::array<unsigned char, 512> pages{};
  if (!pages_per_block || pages_per_block > pages.size())
    return std::nullopt;

  std::size_t count = 0;

  for (const auto address : addresses) {
    if (!address ||
        ::mincore(reinterpret_cast<void *>(address), bytes, pages.data()) != 0)
      return std::nullopt;

    count += std::count_if(pages.begin(), pages.begin() + pages_per_block,
                           [](auto value) { return (value & 1) != 0; });
  }

  return count;
#else
  (void)addresses;
  (void)bytes;
  (void)pages_per_block;
  return std::nullopt;
#endif
}
struct process_sample {
  std::optional<std::uint64_t> rss_bytes, pss_bytes, minor_faults, major_faults;
};

process_sample process_usage() {
  process_sample result;
#ifdef __linux__
  std::ifstream smaps("/proc/self/smaps_rollup");
  for (std::string line; std::getline(smaps, line);) {
    auto field = line.starts_with("Rss:")   ? &result.rss_bytes
                 : line.starts_with("Pss:") ? &result.pss_bytes
                                            : nullptr;
    if (!field)
      continue;

    const auto offset = line.find_first_of("0123456789");
    if (offset == std::string::npos)
      continue;

    std::uint64_t kib{};

    const auto [end, error] =
        std::from_chars(line.data() + offset, line.data() + line.size(), kib);
    if (error == std::errc{} &&
        std::string_view{end, line.data() + line.size()} == " kB")
      *field = kib * 1024;
  }

  rusage usage{};
  if (::getrusage(RUSAGE_SELF, &usage) == 0) {
    result.minor_faults = usage.ru_minflt;
    result.major_faults = usage.ru_majflt;
  }
#endif
  return result;
}

void json_count(const char *key, std::optional<std::uint64_t> value) {
  std::cout << ",\"" << key << "\":";
  if (value)
    std::cout << *value;
  else
    std::cout << "null";
}
struct concurrent_progress {
  mem::pressure_progress extent;
  bool allocated{}, retired{}, remote_freed{};
};

concurrent_progress reclaim_with_worker(mem::scheduler_resource &extent,
                                        mem::worker_resource &worker,
                                        mem::adaptive_cache *adaptive,
                                        std::size_t page_budget) {
  constexpr std::size_t object_bytes = 256;

  constexpr auto alignment = alignof(std::max_align_t);

  constexpr std::byte tag{113};

  std::barrier handoff{3};

  std::byte *payload{};

  concurrent_progress result{};
  std::jthread owner([&] {
    const auto bound = worker.bind();
    if (bound) {
      payload = static_cast<std::byte *>(
          worker.try_allocate(object_bytes, alignment));
      if (payload)
        *payload = tag;
    }

    handoff.arrive_and_wait();

    if (bound) {
      auto *overlapping = worker.try_allocate(object_bytes, alignment);

      result.allocated = overlapping != nullptr;
      if (overlapping)
        worker.deallocate(overlapping, object_bytes, alignment);

      worker.retire();

      result.retired = true;
    }
  });

  std::jthread control;
  try {
    control = std::jthread([&] {
      handoff.arrive_and_wait();

      result.extent = extent.relieve_pressure(page_budget);

      if (adaptive)
        adaptive->update(0, true);
    });
  } catch (std::system_error const &) {
    handoff.arrive_and_drop();
  }

  handoff.arrive_and_wait();

  if (payload) {
    result.remote_freed = *payload == tag;
    worker.deallocate(payload, object_bytes, alignment);
  }

  owner.join();

  if (control.joinable())
    control.join();

  if (adaptive) {
    for (unsigned attempt = 0; attempt < 128; ++attempt) {
      auto const usage = adaptive->usage();

      if (!usage.debt && !usage.committed && !usage.remote_pending &&
          !usage.remote_withheld && !usage.metrics.requested_live)
        break;

      adaptive->update(0, true);
    }
  }

  return result;
}
} // namespace

// Fixed, deliberately small schedule: eight 128 KiB blocks, release interior
// blocks, scan the extent, verify survivors, refill, then release everything.
int main(int argc, char **argv) {
  using clock = std::chrono::steady_clock;

  auto const mode =
      argc >= 2 && argc <= 4 ? std::string_view{argv[1]} : std::string_view{};
  if (mode != "system" && mode != "fixed" && mode != "adaptive") {
    std::cerr << "usage: sched-flow-memory-pressure system|fixed|adaptive "
                 "[seconds|residency [cycles]|concurrent [cycles]]\n";

    return 2;
  }

  unsigned seconds = 0;

  auto const concurrent =
      argc >= 3 && std::string_view{argv[2]} == "concurrent";

  auto const residency =
      concurrent || (argc >= 3 && std::string_view{argv[2]} == "residency");
  if (residency && mode == "system") {
    std::cerr << "residency requires an extent-backed fixture\n";
    return 2;
  }

  unsigned requested_cycles = 1;

  if (argc == 4) {
    std::string_view const count{argv[3]};

    const auto [end, error] = std::from_chars(
        count.data(), count.data() + count.size(), requested_cycles);
    if (!residency || error != std::errc{} ||
        end != count.data() + count.size() || requested_cycles == 0 ||
        requested_cycles > 64)
      return 2;
  }
  if (argc == 3 && !residency) {
    std::string_view const duration{argv[2]};

    auto const [end, error] = std::from_chars(
        duration.data(), duration.data() + duration.size(), seconds);
    if (error != std::errc{} || end != duration.data() + duration.size() ||
        seconds == 0 || seconds > 86400)
      return 2;
  }

  constexpr std::size_t block_size = std::size_t{128} * 1024;

  constexpr std::size_t ceiling = std::size_t{1024} * 1024;

  constexpr std::size_t alignment = alignof(std::max_align_t);

  constexpr std::size_t scan_budget = 512;

  constexpr std::array<std::size_t, 4> interior{1, 3, 5, 6};

  std::size_t live_pages = 0;

  std::shared_ptr<mem::scheduler_resource> fixed;

  std::shared_ptr<mem::worker_resource> worker;

  std::unique_ptr<mem::adaptive_cache> adaptive;

  std::shared_ptr<mem::memory_resource> resource;
  if (mode != "system") {
#ifdef __linux__
    auto const page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size <= 0 ||
        block_size % static_cast<std::size_t>(page_size) != 0) {
      std::cerr << "fixed fixture requires base pages dividing 128 KiB\n";
      return 1;
    }

    live_pages = ceiling / static_cast<std::size_t>(page_size);
    if (live_pages > scan_budget) {
      std::cerr << "fixed fixture live set exceeds the base-page scan budget\n";
      return 1;
    }

    if (mode == "adaptive") {
      mem::adaptive_cache_options options;

      options.shared = {ceiling, 2 * ceiling};

      options.workers = concurrent ? 1 : 0;
      adaptive = std::make_unique<mem::adaptive_cache>(options);

      fixed = adaptive->shared_resource();
      if (concurrent)
        worker = adaptive->workers().front();
    } else {
      fixed = mem::make_scheduler_resource({ceiling, 2 * ceiling});

      if (concurrent)
        worker = std::make_shared<mem::worker_resource>();
    }
#else
    std::cerr << "fixed extent reclaim requires Linux\n";
    return 77;
#endif
    resource = fixed;
  } else {
    resource = std::make_shared<mem::system_resource>();
  }
  auto const started = clock::now();
  auto const deadline = started + std::chrono::seconds(seconds);

  const auto process_before = residency ? process_usage() : process_sample{};

  std::size_t cycles = 0, verified_cycles = 0, total_reclaimed_pages = 0;

  std::size_t concurrent_allocations = 0, concurrent_retirements = 0,
              remote_frees = 0;

  for (;;) {
    if (adaptive && cycles) {
      constexpr auto budget = mem::adaptive_cache_options{}.budget;
      adaptive->update(budget, false);
      adaptive->update(budget, false);
    }

    std::array<std::byte *, 8> blocks{};

    std::size_t requested = 0, successes = 0, failures = 0, live = 0, peak = 0;

    std::size_t slab = 0, extent = 0, system = 0;

    bool valid = true;

    auto allocate = [&](std::size_t i) {
      requested += block_size;
      if (live > ceiling - block_size) {
        valid = false;
        return;
      }

      auto *p = static_cast<std::byte *>(
          resource->try_allocate(block_size, alignment));
      if (!p) {
        ++failures;
        return;
      }

      const auto origin =
          fixed ? fixed->origin(p) : mem::allocation_origin::system;
      switch (origin) {
      case mem::allocation_origin::slab:
        ++slab;

        break;
      case mem::allocation_origin::extent:
        ++extent;

        break;
      case mem::allocation_origin::system:
        ++system;

        break;
      case mem::allocation_origin::null:
        valid = false;

        break;
      }
      if (fixed && origin != mem::allocation_origin::extent)
        valid = false;

      ++successes;

      live += block_size;
      if (live > peak)
        peak = live;

      blocks[i] = p;
      for (std::size_t j = 0; j < block_size; ++j)
        p[j] = std::byte((i + j) % 251);
    };
    auto verify = [&] {
      for (std::size_t i = 0; i < blocks.size(); ++i)
        if (blocks[i])
          for (std::size_t j = 0; j < block_size; ++j)
            if (blocks[i][j] != std::byte((i + j) % 251))
              valid = false;
    };

    auto release = [&](std::size_t i) {
      if (blocks[i]) {
        resource->deallocate(blocks[i], block_size, alignment);
        blocks[i] = nullptr;
        live -= block_size;
      }
    };
    for (std::size_t i = 0; i < blocks.size(); ++i)
      allocate(i);

    verify();

    if (fixed && live != ceiling)
      valid = false;

    retired_blocks retired{};
    for (std::size_t n = 0; residency && n < interior.size(); ++n)
      retired[n] = reinterpret_cast<std::uintptr_t>(blocks[interior[n]]);

    auto const pages_per_block = live_pages / blocks.size();
    auto const initial_residency =
        residency ? resident_pages(retired, block_size, pages_per_block)
                  : std::nullopt;

    for (auto const i : interior)
      release(i);

    auto const before_advice =
        residency ? resident_pages(retired, block_size, pages_per_block)
                  : std::nullopt;

    const auto before_purge = live;

    mem::pressure_progress progress{};

    auto const page_budget =
        seconds || requested_cycles > 1 ? 2 * live_pages : live_pages;
    if (concurrent) {
      const auto outcome =
          reclaim_with_worker(*fixed, *worker, adaptive.get(), page_budget);

      progress = outcome.extent;
      concurrent_allocations += outcome.allocated;
      concurrent_retirements += outcome.retired;
      remote_frees += outcome.remote_freed;
      valid =
          valid && outcome.allocated && outcome.retired && outcome.remote_freed;
    } else {
      if (fixed)
        progress = fixed->relieve_pressure(page_budget);

      if (adaptive)
        adaptive->update(0, true);
    }

    verify();

    auto const after_advice =
        residency ? resident_pages(retired, block_size, pages_per_block)
                  : std::nullopt;
    auto const recommit_started =
        residency ? clock::now() : clock::time_point{};

    for (auto const i : interior)
      allocate(i);

    auto const recommit_ns =
        residency ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                        clock::now() - recommit_started)
                        .count()
                  : 0;
    auto const same_addresses =
        residency &&
        std::all_of(retired.begin(), retired.end(), [&](auto address) {
          return address &&
                 std::any_of(interior.begin(), interior.end(), [&](auto i) {
                   return reinterpret_cast<std::uintptr_t>(blocks[i]) ==
                          address;
                 });
        });
    auto const after_reuse =
        same_addresses ? resident_pages(retired, block_size, pages_per_block)
                       : std::nullopt;

    verify();

    for (std::size_t i = 0; i < blocks.size(); ++i)
      release(i);

    auto const reclaimed =
        !fixed || (progress.supported && !progress.deferred &&
                   !progress.failed && progress.inspected == page_budget &&
                   progress.advised == page_budget - live_pages / 2);

    auto const usage =
        adaptive ? adaptive->usage() : mem::adaptive_cache_usage{};

    if (concurrent &&
        (!valid || usage.debt || usage.committed || usage.remote_pending ||
         usage.remote_withheld || usage.metrics.requested_live))
      std::cerr << "concurrent reclaim incomplete: committed="
                << usage.committed << " debt=" << usage.debt
                << " pending=" << usage.remote_pending
                << " withheld=" << usage.remote_withheld
                << " live=" << usage.metrics.requested_live << '\n';

    valid = valid && failures == 0 && live == 0 && reclaimed &&
            usage.debt == 0 && usage.committed == 0 &&
            usage.cached_or_reserved == 0 &&
            (!concurrent || (!usage.remote_pending && !usage.remote_withheld &&
                             !usage.metrics.requested_live));
    ++cycles;

    if (residency && valid && initial_residency && before_advice &&
        after_advice && after_reuse &&
        *initial_residency == pages_per_block * interior.size() &&
        *after_reuse == *initial_residency &&
        *before_advice <= *initial_residency &&
        *before_advice > *after_advice &&
        *before_advice - *after_advice <= progress.advised && recommit_ns > 0) {
      ++verified_cycles;
      total_reclaimed_pages += *before_advice - *after_advice;
    }
    if (residency && valid && cycles < requested_cycles)
      continue;

    auto const now = clock::now();
    if (valid && now < deadline) {
      // Keep the same allocation state through successive bursts.
      std::this_thread::sleep_until(
          std::min(deadline, now + std::chrono::milliseconds(20)));

      continue;
    }

    std::cout << "{\"mode\":\"" << argv[1] << "\",\"ceiling_bytes\":" << ceiling
              << ",\"requested_bytes\":" << requested
              << ",\"successes\":" << successes << ",\"failures\":" << failures
              << ",\"allocation_provenance\":{\"slab\":" << slab
              << ",\"extent\":" << extent << ",\"system\":" << system << "}"
              << ",\"peak_live_bytes\":" << peak
              << ",\"live_before_purge_bytes\":" << before_purge
              << ",\"final_live_bytes\":" << live << ",\"pressure\":";
    if (!fixed || !progress.supported)
      std::cout << "null";
    else
      std::cout << "{\"inspected_pages\":" << progress.inspected
                << ",\"advised_pages\":" << progress.advised
                << ",\"deferred\":" << (progress.deferred ? "true" : "false")
                << ",\"failed\":" << (progress.failed ? "true" : "false")
                << "}";

    if (concurrent)
      std::cout << ",\"concurrency\":{\"worker_allocations\":"
                << concurrent_allocations
                << ",\"worker_retirements\":" << concurrent_retirements
                << ",\"remote_frees\":" << remote_frees << '}';

    if (residency) {
      std::cout << ",\"residency\":{\"page_bytes\":"
                << block_size / pages_per_block
                << ",\"tracked_pages\":" << pages_per_block * interior.size()
                << ",\"same_addresses_reused\":"
                << (same_addresses ? "true" : "false")
                << ",\"refill_and_touch_ns\":" << recommit_ns;

      json_count("resident_after_touch_pages", initial_residency);

      json_count("resident_before_advice_pages", before_advice);

      json_count("resident_after_advice_pages", after_advice);

      json_count("resident_after_reuse_pages", after_reuse);

      std::cout << ",\"cycles\":" << cycles
                << ",\"verified_cycles\":" << verified_cycles
                << ",\"total_reclaimed_pages\":" << total_reclaimed_pages;
      std::cout << '}';

      const auto process_after = process_usage();

      std::cout << ",\"process\":{\"scope\":\"fixture\"";

      json_count("rss_before_bytes", process_before.rss_bytes);

      json_count("rss_after_bytes", process_after.rss_bytes);

      json_count("pss_before_bytes", process_before.pss_bytes);

      json_count("pss_after_bytes", process_after.pss_bytes);

      json_count("minor_faults_before", process_before.minor_faults);

      json_count("minor_faults_after", process_after.minor_faults);

      json_count("major_faults_before", process_before.major_faults);

      json_count("major_faults_after", process_after.major_faults);

      std::cout << '}';
    }

    if (seconds)
      std::cout << ",\"cycles\":" << cycles << ",\"elapsed_ms\":"
                << std::chrono::duration_cast<std::chrono::milliseconds>(
                       now - started)
                       .count()
                << ",\"cache_debt\":" << usage.debt;

    std::cout << ",\"data_valid\":" << (valid ? "true" : "false") << "}\n";

    return valid ? 0 : 1;
  }
}

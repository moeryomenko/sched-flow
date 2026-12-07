#include <sched-flow/memory/adaptive.hpp>
#include <sched-flow/memory/resource.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>

#ifdef __linux__
#include <unistd.h>
#endif

namespace mem = sched_flow::memory;

// Fixed, deliberately small schedule: eight 128 KiB blocks, release interior
// blocks, scan the extent, verify survivors, refill, then release everything.
int main(int argc, char **argv) {
  using clock = std::chrono::steady_clock;

  auto const mode =
      argc == 2 || argc == 3 ? std::string_view{argv[1]} : std::string_view{};
  if (mode != "system" && mode != "fixed" && mode != "adaptive") {
    std::cerr << "usage: sched-flow-memory-pressure system|fixed|adaptive "
                 "[seconds]\n";

    return 2;
  }

  unsigned seconds = 0;

  if (argc == 3) {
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
      adaptive = std::make_unique<mem::adaptive_cache>(options);
      fixed = adaptive->shared_resource();
    } else {
      fixed = mem::make_scheduler_resource({ceiling, 2 * ceiling});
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

  std::size_t cycles = 0;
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

    for (auto const i : interior)
      release(i);

    const auto before_purge = live;

    mem::pressure_progress progress{};

    auto const page_budget = seconds ? 2 * live_pages : live_pages;
    if (fixed)
      progress = fixed->relieve_pressure(page_budget);

    if (adaptive)
      adaptive->update(0, true);

    verify();

    for (auto const i : interior)
      allocate(i);

    verify();

    for (std::size_t i = 0; i < blocks.size(); ++i)
      release(i);

    auto const reclaimed =
        !fixed || (progress.supported && !progress.deferred &&
                   !progress.failed && progress.inspected == page_budget &&
                   progress.advised == page_budget - live_pages / 2);

    auto const usage =
        adaptive ? adaptive->usage() : mem::adaptive_cache_usage{};

    valid = valid && failures == 0 && live == 0 && reclaimed &&
            usage.debt == 0 && usage.committed == 0 &&
            usage.cached_or_reserved == 0;
    ++cycles;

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

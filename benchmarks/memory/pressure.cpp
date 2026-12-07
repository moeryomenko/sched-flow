#include <sched-flow/memory/resource.hpp>

#include <array>
#include <cstddef>
#include <iostream>
#include <memory>
#include <string_view>

#ifdef __linux__
#include <unistd.h>
#endif

namespace mem = sched_flow::memory;

// Fixed, deliberately small schedule: eight 128 KiB blocks, release interior
// blocks, scan the extent, verify survivors, refill, then release everything.
int main(int argc, char **argv) {
  if (argc != 2 || (std::string_view{argv[1]} != "system" &&
                    std::string_view{argv[1]} != "fixed")) {
    std::cerr << "usage: sched-flow-memory-pressure system|fixed\n";
    return 2;
  }

  constexpr std::size_t block_size = std::size_t{128} * 1024;

  constexpr std::size_t ceiling = std::size_t{1024} * 1024;

  constexpr std::size_t alignment = alignof(std::max_align_t);

  constexpr std::size_t scan_budget = 512;

  constexpr std::array<std::size_t, 4> interior{1, 3, 5, 6};

  std::size_t live_pages = 0;

  std::shared_ptr<mem::scheduler_resource> fixed;

  std::shared_ptr<mem::memory_resource> resource;
  if (std::string_view{argv[1]} == "fixed") {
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

    fixed = mem::make_scheduler_resource({ceiling, 2 * ceiling});
#else
    std::cerr << "fixed extent reclaim requires Linux\n";
    return 77;
#endif
    resource = fixed;
  } else {
    resource = std::make_shared<mem::system_resource>();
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

    auto *p =
        static_cast<std::byte *>(resource->try_allocate(block_size, alignment));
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
  if (fixed)
    // Scan only the touched half, where the guards flank the freed blocks.
    progress = fixed->relieve_pressure(live_pages);

  verify();

  for (auto const i : interior)
    allocate(i);

  verify();

  for (std::size_t i = 0; i < blocks.size(); ++i)
    release(i);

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
              << ",\"failed\":" << (progress.failed ? "true" : "false") << "}";

  std::cout << ",\"data_valid\":" << (valid ? "true" : "false") << "}\n";

  auto const reclaimed =
      !fixed ||
      (progress.supported && !progress.deferred && !progress.failed &&
       progress.inspected == live_pages && progress.advised == live_pages / 2);

  return valid && live == 0 && reclaimed ? 0 : 1;
}

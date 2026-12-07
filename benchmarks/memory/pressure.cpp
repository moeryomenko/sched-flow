#include <sched-flow/memory/resource.hpp>

#include <array>
#include <cstddef>
#include <iostream>
#include <memory>
#include <string_view>

namespace mem = sched_flow::memory;

// Fixed, deliberately small schedule: eight 128 KiB blocks, release alternating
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

  std::shared_ptr<mem::scheduler_resource> fixed;

  std::shared_ptr<mem::memory_resource> resource;

  if (std::string_view{argv[1]} == "fixed") {
    fixed =
        mem::make_scheduler_resource({1048576, std::size_t{2} * 1024 * 1024});
    if (!fixed->fixed_available()) {
      std::cerr << "fixed resource unavailable\n";
      return 1;
    }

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

  for (std::size_t i = 0; i < blocks.size(); i += 2)
    release(i);

  const auto before_purge = live;

  mem::pressure_progress progress{};
  if (fixed)
    progress = fixed->relieve_pressure(512);

  verify();

  for (std::size_t i = 0; i < blocks.size(); i += 2)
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

  return valid && live == 0 && !progress.failed ? 0 : 1;
}

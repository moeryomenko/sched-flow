#include "../perf-events.hpp"
#include "fixture.hpp"

#include <array>
#include <barrier>
#include <charconv>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>

namespace {
using namespace cpu_fixture;

auto number(std::string_view text) -> std::uint64_t {
  std::uint64_t value{};
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  require(error == std::errc{} && end == text.data() + text.size(),
          "expected unsigned integer");

  return value;
}

struct result {
  tick elapsed{};
  clock::time_point start{};
  tick cpu{};
  long minor_faults{};
  long major_faults{};
  std::uint64_t checksum{};
};

struct phase {
  std::barrier<> *gate{};
  benchmark_perf::thread_capture *counters{};
  bool finished{};
};

enum class prefetch_policy { demand, next, lookahead };
struct prefetch_options {
  prefetch_policy policy{};
  unsigned distance{};
};

template <prefetch_policy Policy, std::size_t Chains>
auto chase_load(std::span<const word> table, std::array<word, Chains> &cursor,
                std::uint64_t rounds, unsigned distance) {
  for (std::uint64_t round = 0; round != rounds; ++round) {
    for (std::size_t lane = 0; lane != Chains; ++lane) {
      if constexpr (Policy == prefetch_policy::lookahead) {
        const auto future = lane + distance;
        if (future < Chains || round + 1 < rounds)
          _mm_prefetch(reinterpret_cast<const char *>(table.data() +
                                                      cursor[future % Chains]),
                       _MM_HINT_T0);
      }
      cursor[lane] = table[cursor[lane]];
      if constexpr (Policy == prefetch_policy::next) {
        if (round + 1 < rounds)
          _mm_prefetch(
              reinterpret_cast<const char *>(table.data() + cursor[lane]),
              _MM_HINT_T0);
      }
    }
  }
  return std::accumulate(cursor.begin(), cursor.end(), std::uint64_t{});
}

template <typename Execute>
auto measure(phase &scope, Execute execute) -> result {
  auto *capture = scope.counters;
  if (capture)
    capture->open();

  if (scope.gate)
    scope.gate->arrive_and_wait();

  rusage before{}, after{};
  require(::getrusage(RUSAGE_THREAD, &before) == 0, "getrusage failed");
  const auto cpu = thread_cpu_time();
  require(cpu >= 0, "thread clock unavailable");

  if (capture)
    capture->start();

  const auto start = clock::now();
  const auto checksum = execute();
  const auto elapsed = since(start);

  if (capture)
    capture->stop();

  const auto end_cpu = thread_cpu_time();
  require(end_cpu >= cpu && ::getrusage(RUSAGE_THREAD, &after) == 0,
          "resource clock unavailable");
  if (scope.gate)
    scope.gate->arrive_and_wait();

  scope.finished = true;

  return {elapsed,
          start,
          end_cpu - cpu,
          after.ru_minflt - before.ru_minflt,
          after.ru_majflt - before.ru_majflt,
          checksum};
}

template <std::size_t Chains>
auto chase(std::size_t elements, word seed, std::uint64_t rounds,
           prefetch_options prefetch, phase &scope) -> result {
  cycle graph({elements, seed});

  std::array<word, Chains> cursor{}, expected{};
  for (std::size_t i = 0; i != Chains; ++i) {
    const auto offset = i * elements / Chains;
    cursor[i] = graph.order[offset];
    expected[i] = graph.order[(offset + rounds % elements) % elements];
  }

  std::vector<word>{}.swap(graph.order);
  const auto observed = measure(scope, [&] {
    switch (prefetch.policy) {
    case prefetch_policy::next:
      return chase_load<prefetch_policy::next>(graph.next, cursor, rounds, 0);
    case prefetch_policy::lookahead:
      return chase_load<prefetch_policy::lookahead>(graph.next, cursor, rounds,
                                                    prefetch.distance);
    case prefetch_policy::demand:
      return chase_load<prefetch_policy::demand>(graph.next, cursor, rounds, 0);
    }

    std::terminate();
  });
  require(cursor == expected, "pointer chain endpoint mismatch");

  return observed;
}

auto chase(std::size_t elements, word seed, std::uint64_t rounds,
           unsigned chains, prefetch_options prefetch, phase &scope) -> result {
  switch (chains) {
  case 1:
    return chase<1>(elements, seed, rounds, prefetch, scope);
  case 2:
    return chase<2>(elements, seed, rounds, prefetch, scope);
  case 4:
    return chase<4>(elements, seed, rounds, prefetch, scope);
  case 8:
    return chase<8>(elements, seed, rounds, prefetch, scope);
  case 16:
    return chase<16>(elements, seed, rounds, prefetch, scope);
  case 32:
    return chase<32>(elements, seed, rounds, prefetch, scope);
  default:
    throw std::invalid_argument("chains must be 1, 2, 4, 8, 16, or 32");
  }
}

auto access(std::string_view mode, std::size_t elements, word seed,
            phase &scope) -> result {
  constexpr word initial = 1;

  constexpr word stored = 2;

  std::vector<word> data(elements, initial);

  std::vector<word> indices;

  const bool reads =
      mode == "sequential-read" || mode == "random-read" || mode == "gather";
  if (reads)
    std::iota(data.begin(), data.end(), static_cast<word>(seed & 255U));

  const auto base = static_cast<std::uint64_t>(seed & 255U);

  const auto expected_sum = elements * base + elements * (elements - 1ULL) / 2;
  if (mode == "random-read" || mode == "gather" || mode == "scatter") {
    cycle graph({elements, seed});

    indices = std::move(graph.order);
  }
  if (mode == "sequential-read") {
    const auto observed = measure(scope, [&] {
      return std::accumulate(data.begin(), data.end(), std::uint64_t{});
    });

    require(observed.checksum == expected_sum, "sequential read mismatch");

    return observed;
  }
  if (mode == "random-read" || mode == "gather") {
    // Random read sums directly. Gather writes a contiguous output buffer.
    std::vector<word> output(mode == "gather" ? elements : 0);

    const auto observed = measure(scope, [&] {
      std::uint64_t sum{};

      for (std::size_t i = 0; i != elements; ++i) {
        const auto value = data[indices[i]];
        if (mode == "gather")
          output[i] = value;
        else
          sum += value;
      }

      return sum;
    });
    if (mode == "gather") {
      for (std::size_t i = 0; i != elements; ++i)
        require(output[i] == base + indices[i], "gather value mismatch");
    } else {
      require(observed.checksum == expected_sum, "random read mismatch");
    }

    return observed;
  }

  const auto observed = measure(scope, [&] {
    if (mode == "sequential-write")
      std::ranges::fill(data, stored);
    else if (mode == "scatter")
      for (const auto index : indices)
        data[index] = stored;
    else if (mode == "read-modify-write")
      for (auto &value : data)
        ++value;
    else if (mode == "non-temporal-write") {
      static_assert(sizeof(int) == sizeof(word));

      for (auto &value : data)
        _mm_stream_si32(reinterpret_cast<int *>(&value), stored);

      _mm_sfence();
    } else
      throw std::invalid_argument("unknown memory kernel");

    return std::uint64_t{};
  });
  require(std::ranges::all_of(data, [](word value) { return value == stored; }),
          "write verification failed");

  return observed;
}
struct worker {
  result measurement;
  observations placement;
  std::optional<benchmark_perf::thread_capture> counters;
  std::exception_ptr error;
  word seed{};
};

void run_worker(worker &out, int cpu, std::string_view mode,
                std::size_t elements, word seed, std::uint64_t rounds,
                unsigned chains, prefetch_options prefetch, bool profile,
                std::barrier<> *gate) {
  phase scope{gate};
  try {
    out.seed = seed;

    if (!out.placement.pin(cpu))
      throw unsupported("requested CPU cannot be pinned");

    if (profile) {
      out.counters.emplace();
      scope.counters = &*out.counters;
    }

    out.measurement =
        mode == "chase" ? chase(elements, seed, rounds, chains, prefetch, scope)
                        : access(mode, elements, seed, scope);
    out.placement.sample();
    out.placement.verify(cpu);
    require(out.placement.verified, "CPU placement changed");
  } catch (...) {
    if (gate && !scope.finished)
      gate->arrive_and_drop();

    out.error = std::current_exception();
  }
}

void write_worker(worker &out) {
  const auto &observed = out.measurement;
  std::cout << ",\"seed\":" << out.seed << ",\"wall_ns\":" << observed.elapsed
            << ",\"start_ns\":"
            << std::chrono::duration_cast<ns>(observed.start.time_since_epoch())
                   .count()
            << ",\"thread_cpu_ns\":" << observed.cpu
            << ",\"minor_faults\":" << observed.minor_faults
            << ",\"major_faults\":" << observed.major_faults
            << ",\"checksum\":" << observed.checksum << ",\"placement\":";
  std::cout << std::boolalpha;

  print(out.placement);
  if (out.counters) {
    std::cout << ",\"phase_counters\":{\"schema_version\":1,\"scope\":"
                 "\"kernel-thread\",\"workload_exit\":0,\"wall_ns\":"
              << observed.elapsed << ",\"counters\":";
    out.counters->write(stdout);
    std::cout << '}';
  }
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(argc >= 7 && argc <= 12,
            "usage: memory-hierarchy MODE BYTES SEED ROUNDS CHAINS CPU "
            "[--phase-counters] [--peer-cpu CPU] [--prefetch-next | "
            "--prefetch-distance N]");

    bool profile = false;

    std::optional<std::uint64_t> peer_cpu;

    prefetch_options prefetch;

    for (int i = 7; i < argc; ++i) {
      const auto option = std::string_view(argv[i]);
      if (option == "--phase-counters" && !profile)
        profile = true;
      else if (option == "--peer-cpu" && !peer_cpu && i + 1 < argc)
        peer_cpu = number(argv[++i]);
      else if (option == "--prefetch-next" &&
               prefetch.policy == prefetch_policy::demand)
        prefetch.policy = prefetch_policy::next;
      else if (option == "--prefetch-distance" &&
               prefetch.policy == prefetch_policy::demand && i + 1 < argc) {
        const auto distance = number(argv[++i]);
        require(distance > 0 && distance < 32,
                "prefetch distance outside supported bounds");
        prefetch = {prefetch_policy::lookahead,
                    static_cast<unsigned>(distance)};
      } else
        throw std::invalid_argument("invalid memory hierarchy option");
    }

    const auto mode = std::string_view(argv[1]);
    const auto bytes = number(argv[2]);
    const auto seed = number(argv[3]);
    const auto rounds = number(argv[4]);
    const auto chains = number(argv[5]);
    const auto cpu = number(argv[6]);
    require(bytes >= 4096 && bytes <= (2ULL << 30) &&
                bytes % sizeof(word) == 0 &&
                seed <= std::numeric_limits<word>::max() && chains > 0 &&
                chains <= 32 && rounds > 0 && rounds <= 1'000'000'000 &&
                cpu < CPU_SETSIZE,
            "invalid working set, seed, access count, chains or CPU");
    require(!peer_cpu || (*peer_cpu < CPU_SETSIZE && *peer_cpu != cpu),
            "peer CPU must be a distinct logical CPU");
    const auto elements = bytes / sizeof(word);

    const auto is_chase = mode == "chase";
    require(is_chase || (rounds == 1 && chains == 1),
            "non-chase kernels require one round and one chain");
    require(is_chase || prefetch.policy == prefetch_policy::demand,
            "prefetch profiles require a chase kernel");
    require(prefetch.distance < chains,
            "lookahead must target an independent chain");

    worker primary, peer;

    if (peer_cpu) {
      std::barrier gate(2);
      std::jthread worker_thread([&] {
        run_worker(peer, static_cast<int>(*peer_cpu), mode, elements,
                   static_cast<word>(seed) ^ 0x9e3779b9U, rounds, chains,
                   prefetch, profile, &gate);
      });
      run_worker(primary, static_cast<int>(cpu), mode, elements, seed, rounds,
                 chains, prefetch, profile, &gate);
    } else {
      run_worker(primary, static_cast<int>(cpu), mode, elements, seed, rounds,
                 chains, prefetch, profile, nullptr);
    }

    if (primary.error)
      std::rethrow_exception(primary.error);

    if (peer.error)
      std::rethrow_exception(peer.error);

    const auto accesses = is_chase ? rounds * chains : elements;

    const auto arrays = mode == "gather"                             ? 3
                        : mode == "random-read" || mode == "scatter" ? 2
                                                                     : 1;

    std::cout << "{\"schema_version\":1,\"mode\":\"" << mode
              << "\",\"data_bytes\":" << bytes
              << ",\"timed_footprint_bytes\":" << bytes * arrays
              << ",\"chains\":" << chains << ",\"rounds\":" << rounds
              << ",\"completed_access_units\":" << accesses;
    if (prefetch.policy != prefetch_policy::demand)
      std::cout << ",\"prefetch\":\""
                << (prefetch.policy == prefetch_policy::next ? "next"
                                                             : "lookahead")
                << "\",\"prefetch_distance\":" << prefetch.distance;

    write_worker(primary);

    if (peer_cpu) {
      const auto first =
          std::max(primary.measurement.start, peer.measurement.start);
      const auto last =
          std::min(primary.measurement.start + ns(primary.measurement.elapsed),
                   peer.measurement.start + ns(peer.measurement.elapsed));
      const auto overlap =
          std::max(ns::zero(), std::chrono::duration_cast<ns>(last - first));
      std::cout << ",\"overlap_ns\":" << overlap.count()
                << ",\"peer\":{\"completed_access_units\":" << accesses;

      write_worker(peer);

      std::cout << '}';
    }

    std::cout << "}\n";
  } catch (unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 2;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

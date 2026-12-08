#include <sched-flow/flow.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>

namespace {
using clock = std::chrono::steady_clock;
using tick = std::int64_t;
using namespace sched_flow;

struct row {
  std::size_t id{};
  tick planned{}, begin{}, prepared{}, wait_return{}, submit{};
};

struct context {
  flow::access first{};
  flow::access second{};
  flow::access output{};
};

struct run_result {
  std::uint64_t checksum{};
  bool affinity_verified{};
  tick cpu_time_ns{-1};
  long switches{-1};
  int actual_cpu{-1};
};

auto mono_now() -> tick {
  timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0 || value.tv_sec < 0 ||
      value.tv_sec >
          (std::numeric_limits<tick>::max() - value.tv_nsec) / 1'000'000'000)
    throw std::runtime_error("CLOCK_MONOTONIC sample failed");
  return static_cast<tick>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
}

auto since(clock::time_point origin) -> tick {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() -
                                                              origin)
      .count();
}

void pin(int cpu) {
  if (cpu < 0 || cpu >= CPU_SETSIZE)
    throw std::invalid_argument("producer CPU is outside cpu_set_t");
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  if (::pthread_setaffinity_np(::pthread_self(), sizeof(mask), &mask) != 0)
    throw std::runtime_error("cannot pin producer probe thread");
}

void run(std::string_view mode, int cpu, std::vector<row> &rows,
         run_result &result) {
  if (mode != "timer-only" && mode != "descriptor-only")
    throw std::invalid_argument("unknown probe mode");

  std::exception_ptr failure;
  std::jthread producer([&] {
    try {
      pin(cpu);

      const auto origin = clock::now() + std::chrono::milliseconds(3);
      const auto before_cpu = [] {
        timespec value{};
        if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0)
          return tick{-1};
        return static_cast<tick>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
      }();

      for (auto &item : rows) {
        item.begin = mono_now();

        if (mode == "descriptor-only") {
          const auto offset = item.id * sizeof(std::uint32_t) * 8;
          context payload{.first = {0, 0, 4096 * sizeof(std::uint32_t)},
                          .second = {1, offset, 8 * sizeof(std::uint32_t)},
                          .output = {2, offset, 8 * sizeof(std::uint32_t),
                                     memory::access_mode::read_write}};

          const std::array ranges{payload.first, payload.second,
                                  payload.output};
          const flow::node node{{flow::domain::cpu, 0, 0}, ranges};

          result.checksum ^= static_cast<std::uint64_t>(node.target.target_id) +
                             node.accesses[0].length + node.accesses[1].offset +
                             node.accesses[2].length +
                             reinterpret_cast<std::uintptr_t>(&payload);
        }

        item.prepared = mono_now();
        std::this_thread::sleep_until(origin +
                                      std::chrono::nanoseconds{item.planned});
        item.wait_return = mono_now();
        item.submit = since(origin);
      }

      const auto after_cpu = [] {
        timespec value{};
        if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0)
          return tick{-1};
        return static_cast<tick>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
      }();
      rusage usage{};
      if (::getrusage(RUSAGE_THREAD, &usage) != 0 || before_cpu < 0 ||
          after_cpu < before_cpu)
        throw std::runtime_error(
            "producer probe aggregate counters unavailable");
      result.checksum ^=
          static_cast<std::uint64_t>(after_cpu - before_cpu) ^
          static_cast<std::uint64_t>(usage.ru_nvcsw + usage.ru_nivcsw);
      result.cpu_time_ns = after_cpu - before_cpu;
      result.switches = usage.ru_nvcsw + usage.ru_nivcsw;
      result.actual_cpu = ::sched_getcpu();
      result.affinity_verified = result.actual_cpu == cpu;
    } catch (...) {
      failure = std::current_exception();
    }
  });
  producer.join();

  if (failure)
    std::rethrow_exception(failure);
}

} // namespace

int main(int argc, char **argv) {
  try {
    if (argc != 2)
      throw std::invalid_argument("use producer-probe MODE < input");

    const std::string_view mode{argv[1]};

    int cpu{};

    std::size_t count{};

    std::uint64_t fixture_hash{};
    if (!(std::cin >> cpu >> count >> fixture_hash) || count == 0 ||
        count > 256)
      throw std::invalid_argument("invalid producer probe header");

    std::vector<row> rows(count);
    for (auto &item : rows)
      if (!(std::cin >> item.id >> item.planned) || item.id >= count ||
          item.planned < 0)
        throw std::invalid_argument("invalid producer probe offer");

    std::string extra;
    if (std::cin >> extra)
      throw std::invalid_argument("extra producer probe input");

    run_result result{.checksum = fixture_hash};
    run(mode, cpu, rows, result);
    std::cout << "{\"kind\":\"diagnostic-only\",\"mode\":\"" << mode
              << "\",\"cpu\":" << cpu << ",\"actual_cpu\":" << result.actual_cpu
              << ",\"affinity_verified\":" << std::boolalpha
              << result.affinity_verified
              << ",\"producer_thread_cpu_ns\":" << result.cpu_time_ns
              << ",\"context_switches\":" << result.switches
              << ",\"fixture_hash\":" << fixture_hash
              << ",\"checksum\":" << result.checksum << ",\"events\":[";

    for (std::size_t index = 0; index != rows.size(); ++index) {
      const auto &item = rows[index];
      if (index)
        std::cout << ',';

      std::cout << "{\"id\":" << item.id << ",\"planned_ns\":" << item.planned
                << ",\"begin_ns\":" << item.begin
                << ",\"prepared_ns\":" << item.prepared
                << ",\"wait_return_ns\":" << item.wait_return
                << ",\"submit_ns\":" << item.submit << '}';
    }

    std::cout << "]}\n";
  } catch (std::exception const &error) {
    std::cerr << "producer probe failed: " << error.what() << '\n';
    return 1;
  }

  return std::cout ? 0 : 1;
}

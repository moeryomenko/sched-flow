#pragma once

#include "producer_clock.hpp"

#include <chrono>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <immintrin.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <array>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace producer_diag {
using tick = std::int64_t;
using clock = std::chrono::steady_clock;

inline auto thread_context_switches() noexcept -> std::array<tick, 2> {
  rusage usage{};
  if (::getrusage(RUSAGE_THREAD, &usage) != 0)
    return {-1, -1};
  return {usage.ru_nvcsw, usage.ru_nivcsw};
}

inline auto thread_schedstat() noexcept -> std::array<tick, 3> {
  std::ifstream input("/proc/thread-self/schedstat");

  std::array<tick, 3> values{-1, -1, -1};
  if (!(input >> values[0] >> values[1] >> values[2]))
    return {-1, -1, -1};

  return values;
}

template <typename Sleep>
inline void sleep_absolute(timespec absolute, Sleep sleep) {
  int status{};
  do {
    status = sleep(absolute);
  } while (status == EINTR);
  if (status != 0)
    throw std::system_error(status, std::generic_category(),
                            "clock_nanosleep failed");
}

inline auto now() noexcept -> tick {
  timespec value{};
  if (::clock_gettime(CLOCK_MONOTONIC, &value) != 0 || value.tv_sec < 0 ||
      value.tv_sec > (INT64_MAX - value.tv_nsec) / 1'000'000'000)
    return -1;
  return static_cast<tick>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
}

inline auto observe() noexcept -> producer_clock::observation {
  const auto before = now();

  const auto steady = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          clock::now().time_since_epoch())
                          .count();

  const auto after = now();

  return {before, after, steady};
}

inline auto thread_cpu() noexcept -> tick {
  timespec value{};
  if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) != 0 ||
      value.tv_sec < 0 ||
      value.tv_sec > (INT64_MAX - value.tv_nsec) / 1'000'000'000)
    return -1;
  return static_cast<tick>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
}

struct row {
  tick planned{}, begin{-1}, prepared{-1}, wait_return{-1};
  producer_clock::observation conversion{-1, -1, 0};
  tick target_steady{}, submit_before{-1}, legacy_submit{-1}, submit_after{-1};
  tick entry{-1}, returned{-1}, end{-1};
  tick spin_begin{-1}, spin_end{-1};
  bool attempted{};
};

struct capture {
  bool enabled = std::getenv("SCHED_FLOW_PRODUCER_DIAG") != nullptr;
  bool cpu_sample = std::getenv("SCHED_FLOW_PRODUCER_CPU_SAMPLE") != nullptr;
  std::vector<row> rows;
  std::size_t count{};
  long tid{-1};
  long timer_slack{-1};
  tick cpu_start{-1}, cpu_finish{-1};
  std::array<tick, 2> switches_start{-1, -1}, switches_finish{-1, -1};
  std::array<tick, 3> schedstat_start{-1, -1, -1}, schedstat_finish{-1, -1, -1};
  producer_clock::observation start{-1, -1, 0}, finish{-1, -1, 0};
  std::string pacing{"sleep-until"};
  tick spin_window{};

  explicit capture(std::size_t count) : rows(enabled ? count : 0) {
    if (const auto *arm = std::getenv("SCHED_FLOW_PRODUCER_PACING")) {
      pacing = arm;

      if (!enabled)
        throw std::invalid_argument("diagnostic pacing requires capture");

      if (pacing != "sleep-until" && pacing != "clock-nanosleep" &&
          pacing != "hybrid" && pacing != "spin-only")
        throw std::invalid_argument("unknown producer pacing arm");
    }
    if (pacing == "hybrid") {
      const auto *window = std::getenv("SCHED_FLOW_PRODUCER_SPIN_NS");
      if (!window)
        throw std::invalid_argument("hybrid pacing requires spin window");

      char *end{};
      errno = 0;
      spin_window = std::strtoll(window, &end, 10);
      if (errno || end == window || *end != '\0' ||
          (spin_window != 5'000 && spin_window != 10'000 &&
           spin_window != 25'000 && spin_window != 50'000 &&
           spin_window != 100'000 && spin_window != 200'000))
        throw std::invalid_argument("unsupported hybrid spin window");
    }
  }

  void begin_thread() noexcept {
    if (enabled || cpu_sample) {
      tid = ::syscall(SYS_gettid);
      if (enabled)
        timer_slack = ::prctl(PR_GET_TIMERSLACK);
      start = observe();
      cpu_start = thread_cpu();
      switches_start = thread_context_switches();

      if (enabled)
        schedstat_start = thread_schedstat();
    }
  }
  void begin(std::size_t index, tick planned) noexcept {
    if (enabled) {
      count = index + 1;
      rows[index].planned = planned;
      rows[index].begin = now();
    }
  }
  void before_wait(clock::time_point target) noexcept {
    if (enabled) {
      auto &item = rows[count - 1];

      item.prepared = now();
      item.target_steady = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               target.time_since_epoch())
                               .count();
      item.conversion = observe();
    }
  }
  void wait_until(clock::time_point target) {
    if (pacing == "sleep-until") {
      std::this_thread::sleep_until(target);
      return;
    }

    const auto steady_target =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            target.time_since_epoch())
            .count();

    const auto conversion = observe();

    const auto mapped = producer_clock::deadline(conversion, steady_target);
    if (!mapped)
      throw std::runtime_error("steady to monotonic deadline overflow");

    const auto deadline = mapped->lower + (mapped->upper - mapped->lower) / 2;

    auto sleep_target = deadline;
    if (pacing == "hybrid") {
      const auto hybrid_target =
          producer_clock::subtract(deadline, spin_window);
      if (!hybrid_target)
        throw std::runtime_error("hybrid deadline underflow");

      sleep_target = *hybrid_target;
    }
    if (pacing != "spin-only" && sleep_target > now()) {
      timespec absolute{sleep_target / 1'000'000'000,
                        sleep_target % 1'000'000'000};
      sleep_absolute(absolute, [](timespec target) {
        return ::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target,
                                 nullptr);
      });
    }
    if (pacing == "hybrid" || pacing == "spin-only") {
      auto &item = rows[count - 1];

      item.spin_begin = now();

      while (now() < deadline)
        _mm_pause();

      item.spin_end = now();
    }
  }
  void wait_return() noexcept {
    if (enabled)
      rows[count - 1].wait_return = now();
  }
  void before_submit_stamp() noexcept {
    if (enabled)
      rows[count - 1].submit_before = now();
  }
  void after_submit_stamp(tick legacy) noexcept {
    if (enabled) {
      rows[count - 1].legacy_submit = legacy;
      rows[count - 1].submit_after = now();
    }
  }
  void entry() noexcept {
    if (enabled) {
      rows[count - 1].attempted = true;
      rows[count - 1].entry = now();
    }
  }
  void returned() noexcept {
    if (enabled)
      rows[count - 1].returned = now();
  }
  void end() noexcept {
    if (enabled)
      rows[count - 1].end = now();
  }
  void end_thread() noexcept {
    if (enabled || cpu_sample) {
      cpu_finish = thread_cpu();
      switches_finish = thread_context_switches();

      if (enabled)
        schedstat_finish = thread_schedstat();

      finish = observe();
    }
  }
};

inline auto valid(capture const &data) -> bool {
  if (data.tid < 0 || data.count > data.rows.size() ||
      !producer_clock::deadline(data.start, data.start.steady) ||
      !producer_clock::deadline(data.finish, data.finish.steady) ||
      data.start.mono_after > data.finish.mono_before)
    return false;

  tick previous = data.start.mono_after;

  std::optional<tick> origin;

  for (std::size_t index = 0; index != data.count; ++index) {
    const auto &item = data.rows[index];

    const auto current_origin =
        producer_clock::subtract(item.target_steady, item.planned);
    if (!current_origin || (origin && *origin != *current_origin) ||
        !producer_clock::deadline(item.conversion, item.target_steady) ||
        previous > item.begin || item.begin > item.prepared ||
        item.prepared > item.conversion.mono_before ||
        item.conversion.mono_after > item.wait_return ||
        item.wait_return > item.submit_before ||
        item.submit_before > item.submit_after ||
        item.submit_after > item.end || item.end > data.finish.mono_before)
      return false;

    if (item.attempted &&
        (item.submit_after > item.entry || item.entry > item.returned ||
         item.returned > item.end))
      return false;

    if ((item.spin_begin == -1) != (item.spin_end == -1) ||
        (item.spin_begin >= 0 &&
         (item.spin_begin > item.spin_end || item.spin_end > item.wait_return)))
      return false;

    if (!item.attempted &&
        (index + 1 != data.count || item.entry != -1 || item.returned != -1))
      return false;

    origin = current_origin;
    previous = item.end;
  }

  return true;
}

inline auto first_line(char const *path) -> std::string {
  std::ifstream input(path);

  std::string result;
  std::getline(input, result);

  return result.empty() ? "unavailable" : result;
}

inline auto process_start() -> std::string {
  const auto stat = first_line("/proc/self/stat");

  const auto end = stat.rfind(')');
  if (end == std::string::npos)
    return "unavailable";

  std::istringstream fields(stat.substr(end + 1));

  std::string value;
  for (int field = 3; field <= 22; ++field)
    if (!(fields >> value))
      return "unavailable";

  return value;
}

inline auto namespace_id(char const *path) -> std::uint64_t {
  struct stat value{};

  return ::stat(path, &value) == 0 ? static_cast<std::uint64_t>(value.st_ino)
                                   : 0;
}

inline void write_observation(char const *tag,
                              producer_clock::observation value) {
  std::cerr << tag << ',' << value.mono_before << ',' << value.steady << ','
            << value.mono_after << '\n';
}

inline void write(capture const &data, tick window, std::size_t offer_count,
                  std::uint64_t fixture_hash, int cpu) {
  if (!data.enabled && !data.cpu_sample)
    return;

  if (!data.enabled) {
    std::cerr << "producer_diag_cpu_sample," << data.cpu_start << ','
              << data.cpu_finish << '\n';
    std::cerr << "producer_diag_context_switches," << data.switches_start[0]
              << ',' << data.switches_start[1] << ',' << data.switches_finish[0]
              << ',' << data.switches_finish[1] << '\n';

    return;
  }

  std::cerr << "producer_diag_meta," << ::getpid() << ',' << data.tid << ','
            << first_line("/proc/sys/kernel/random/boot_id") << ','
            << namespace_id("/proc/self/ns/pid") << ','
            << namespace_id("/proc/self/ns/time") << ',' << process_start()
            << ',' << cpu << ',' << fixture_hash << ',' << window << ','
            << offer_count << ',' << data.rows.size() << ',' << data.count
            << ',' << data.timer_slack << ',' << data.cpu_start << ','
            << data.cpu_finish << ',' << valid(data) << ',' << data.pacing
            << ',' << data.spin_window << '\n';
  std::cerr << "producer_diag_cpu_sample," << data.cpu_start << ','
            << data.cpu_finish << '\n';
  write_observation("producer_diag_start", data.start);
  write_observation("producer_diag_finish", data.finish);
  std::cerr << "producer_diag_context_switches," << data.switches_start[0]
            << ',' << data.switches_start[1] << ',' << data.switches_finish[0]
            << ',' << data.switches_finish[1] << '\n';
  std::cerr << "producer_diag_schedstat," << data.schedstat_start[0] << ','
            << data.schedstat_start[1] << ',' << data.schedstat_start[2] << ','
            << data.schedstat_finish[0] << ',' << data.schedstat_finish[1]
            << ',' << data.schedstat_finish[2] << '\n';

  for (std::size_t index = 0; index != data.count; ++index) {
    const auto &item = data.rows[index];
    std::cerr << "producer_diag_row," << index << ',' << item.planned << ','
              << item.begin << ',' << item.prepared << ','
              << item.conversion.mono_before << ',' << item.conversion.steady
              << ',' << item.conversion.mono_after << ',' << item.target_steady
              << ',' << item.wait_return << ',' << item.submit_before << ','
              << item.legacy_submit << ',' << item.submit_after << ','
              << item.entry << ',' << item.returned << ',' << item.end << ','
              << item.attempted << ',' << item.spin_begin << ','
              << item.spin_end << '\n';
  }
}
} // namespace producer_diag

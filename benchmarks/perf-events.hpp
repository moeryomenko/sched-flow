#pragma once

#include <array>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace benchmark_perf {

struct event {
  char const *name;
  char const *unit;
  std::uint32_t type;
  std::uint64_t selector;
  int fd = -1;
  int error = 0;
};

constexpr auto hardware = PERF_TYPE_HARDWARE;
constexpr auto software = PERF_TYPE_SOFTWARE;

inline auto open_counter(event const &item, pid_t pid, bool inherit_on_exec) {
#ifdef SYS_perf_event_open
  perf_event_attr attr{};

  attr.size = sizeof(attr);
  attr.type = item.type;
  attr.config = item.selector;
  attr.disabled = 1;
  attr.enable_on_exec = inherit_on_exec;
  attr.inherit = inherit_on_exec;
  attr.exclude_kernel = 1;
  attr.exclude_hv = 1;
  attr.read_format =
      PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
  return static_cast<int>(
      ::syscall(SYS_perf_event_open, &attr, pid, -1, -1, PERF_FLAG_FD_CLOEXEC));
#else
  (void)item;
  (void)pid;
  (void)inherit_on_exec;
  errno = ENOSYS;
  return -1;
#endif
}

inline void record(std::FILE *output, event &item) {
  std::fprintf(output, "{\"event\":\"%s\",\"unit\":\"%s\"", item.name,
               item.unit);
  if (item.fd < 0) {
    std::fprintf(output, ",\"open_errno\":%d}", item.error);
    return;
  }

  if (item.error != 0) {
    std::fprintf(output, ",\"read_errno\":%d}", item.error);
    ::close(item.fd);
    item.fd = -1;

    return;
  }

  std::array<std::uint64_t, 3> values{};

  ssize_t size;
  do {
    size = ::read(item.fd, values.data(), sizeof(values));
  } while (size < 0 && errno == EINTR);
  auto const error = errno;
  ::close(item.fd);
  item.fd = -1;
  if (size == static_cast<ssize_t>(sizeof(values))) {
    std::fprintf(output, ",\"reading\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 "]}",
                 values[0], values[1], values[2]);
  } else {
    std::fprintf(output, ",\"read_errno\":%d}", size < 0 ? error : EIO);
  }
}

inline auto events() {
  return std::array{
      event{"cycles", "count", hardware, PERF_COUNT_HW_CPU_CYCLES},
      event{"ref-cycles", "count", hardware, PERF_COUNT_HW_REF_CPU_CYCLES},
      event{"instructions", "count", hardware, PERF_COUNT_HW_INSTRUCTIONS},
      event{"branches", "count", hardware, PERF_COUNT_HW_BRANCH_INSTRUCTIONS},
      event{"branch-misses", "count", hardware, PERF_COUNT_HW_BRANCH_MISSES},
      event{"cache-references", "count", hardware,
            PERF_COUNT_HW_CACHE_REFERENCES},
      event{"cache-misses", "count", hardware, PERF_COUNT_HW_CACHE_MISSES},
      event{"context-switches", "count", software,
            PERF_COUNT_SW_CONTEXT_SWITCHES},
      event{"cpu-migrations", "count", software, PERF_COUNT_SW_CPU_MIGRATIONS},
      event{"minor-faults", "count", software, PERF_COUNT_SW_PAGE_FAULTS_MIN},
      event{"major-faults", "count", software, PERF_COUNT_SW_PAGE_FAULTS_MAJ},
      event{"task-clock", "ns", software, PERF_COUNT_SW_TASK_CLOCK},
  };
}

class thread_capture {
public:
  thread_capture() = default;
  thread_capture(thread_capture const &) = delete;
  thread_capture &operator=(thread_capture const &) = delete;

  ~thread_capture() {
    for (auto const &item : counters_)
      if (item.fd >= 0)
        ::close(item.fd);
  }

  void open() {
    for (auto &item : counters_) {
      item.fd = open_counter(item, 0, false);
      if (item.fd < 0)
        item.error = errno;
    }
  }

  void start() { control(PERF_EVENT_IOC_ENABLE); }

  void stop() { control(PERF_EVENT_IOC_DISABLE); }

  void write(std::FILE *output) {
    std::fputc('[', output);

    for (auto &item : counters_) {
      if (&item != &counters_.front())
        std::fputc(',', output);

      record(output, item);
    }

    std::fputc(']', output);
  }

private:
  void control(unsigned long request) {
    for (auto &item : counters_)
      if (item.fd >= 0 && ::ioctl(item.fd, request, 0) < 0 && item.error == 0)
        item.error = errno;
  }

  decltype(events()) counters_ = events();
};

} // namespace benchmark_perf

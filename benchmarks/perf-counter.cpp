#include "perf-events.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

long long microseconds(timeval time) {
  return static_cast<long long>(time.tv_sec) * 1'000'000 + time.tv_usec;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 5 || std::strcmp(argv[1], "--output") ||
      std::strcmp(argv[3], "--")) {
    std::fputs(
        "usage: sched-flow-perf-counter --output FILE -- COMMAND [ARG...]\n",
        stderr);
    return 125;
  }

  auto *output = std::fopen(argv[2], "wx");
  if (!output) {
    std::perror("counter output");
    return 125;
  }

  int gate[2];
  if (::pipe(gate) < 0) {
    std::perror("counter startup pipe");

    std::fclose(output);

    return 125;
  }

  auto const child = ::fork();
  if (child < 0) {
    std::perror("counter fork");

    ::close(gate[0]);

    ::close(gate[1]);

    std::fclose(output);

    return 125;
  }
  if (child == 0) {
    ::close(gate[1]);

    ::close(::fileno(output));

    char start;

    ssize_t received;
    do {
      received = ::read(gate[0], &start, 1);
    } while (received < 0 && errno == EINTR);
    ::close(gate[0]);

    if (received != 1)
      ::_exit(125);

    ::execvp(argv[4], argv + 4);

    std::perror("benchmark exec");

    ::_exit(127);
  }

  ::close(gate[0]);

  auto counters = benchmark_perf::events();
  for (auto &item : counters) {
    item.fd = benchmark_perf::open_counter(item, child, true);
    if (item.fd < 0)
      item.error = errno;
  }

  std::signal(SIGPIPE, SIG_IGN);
  auto const start = std::chrono::steady_clock::now();

  ssize_t sent;
  do {
    sent = ::write(gate[1], "x", 1);
  } while (sent < 0 && errno == EINTR);
  ::close(gate[1]);

  int status = 0;

  rusage usage{};

  pid_t waited;
  do {
    waited = ::wait4(child, &status, 0, &usage);
  } while (waited < 0 && errno == EINTR);
  auto const elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - start);
  auto const result = sent != 1 || waited != child ? 125
                      : WIFEXITED(status)          ? WEXITSTATUS(status)
                      : WIFSIGNALED(status)        ? 128 + WTERMSIG(status)
                                                   : 125;

  std::fprintf(
      output,
      "{\"schema_version\":1,\"scope\":\"command-and-inherited-tasks\","
      "\"exclude_kernel_hypervisor\":true,\"wall_ns\":%lld,"
      "\"workload_exit\":%d,\"counters\":[",
      static_cast<long long>(elapsed.count()), result);

  bool first = true;
  for (auto &item : counters) {
    if (!first)
      std::fputc(',', output);

    benchmark_perf::record(output, item);

    first = false;
  }

  std::fputs("],\"resource_usage\":", output);
  if (waited == child) {
    std::fprintf(output,
                 "{\"user_us\":%lld,\"system_us\":%lld,\"peak_rss_kib\":%ld,"
                 "\"minor_faults\":%ld,\"major_faults\":%ld,"
                 "\"voluntary_switches\":%ld,\"involuntary_switches\":%ld}",
                 microseconds(usage.ru_utime), microseconds(usage.ru_stime),
                 usage.ru_maxrss, usage.ru_minflt, usage.ru_majflt,
                 usage.ru_nvcsw, usage.ru_nivcsw);
  } else {
    std::fputs("null", output);
  }

  std::fputs("}\n", output);
  if (std::fclose(output) != 0) {
    std::perror("counter report");
    return 125;
  }

  return result;
}

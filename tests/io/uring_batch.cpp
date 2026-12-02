#include "baseline.hpp"
#include "ring.hpp"

#include <sched-flow/linux_uring.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <optional>
#include <source_location>
#include <span>
#include <string_view>
#include <thread>
#include <variant>

namespace {
using namespace sched_flow;
using namespace sched_flow::io;
using namespace sched_flow::io::linux_uring;
using namespace std::chrono_literals;
using time = sched_flow::io::uring::clock;
using sched_flow::io::uring::stopped;
constexpr auto requests = 4;

void check(bool value,
           std::source_location where = std::source_location::current()) {
  if (!value) {
    std::fprintf(stderr, "%s:%u check failed (errno=%d)\n", where.file_name(),
                 where.line(), errno);
    std::abort();
  }
}

struct fixture {
  const bool retire;
  bool fail_setup{};
  const std::thread::id owner = std::this_thread::get_id();
  std::array<int, requests> gates{};
  std::latch batch_entered{1};
  std::latch enter_kernel{1};
  std::latch caller_at_park{1};
  std::latch control_published{1};
  std::atomic<unsigned> waits{}, data_cqes{}, wake_cqes{}, cancels{};
  std::atomic<bool> in_wait{};
  std::atomic<bool> reads_staged{}, helper_exited{};
  bool park_checked{};
  time::time_point enter{}, kernel_enter{}, waited{}, cancel_submitted{};
};
// Set before the helper exists and cleared after joining it.
fixture *active{};

struct result {
  using value =
      std::variant<std::monostate, transfer_result, io_error, stopped, bool>;
  value terminal;
  time::time_point delivered{};
};

struct receiver {
  using receiver_concept = execution::receiver_t;
  result *out;
  inplace_stop_token token{};
  struct env {
    inplace_stop_token token;
    auto query(get_stop_token_t) const noexcept { return token; }
  };
  auto get_env() const noexcept { return env{token}; }
  void set_value(transfer_result value) && noexcept { deliver(value); }
  void set_value() && noexcept { deliver(true); }
  void set_error(io_error error) && noexcept { deliver(error); }
  void set_stopped() && noexcept { deliver(stopped{}); }

  void deliver(result::value value) noexcept {
    check(std::this_thread::get_id() == active->owner &&
          !out->terminal.index());
    out->terminal = value;
    out->delivered = time::now();
  }
};

void release_gate(int fd) {
  constexpr std::uint64_t one = 1;
  check(::write(fd, &one, sizeof(one)) == sizeof(one));
}
} // namespace

extern "C" int __real_io_uring_queue_init_params(unsigned, io_uring *,
                                                 io_uring_params *) noexcept;
extern "C" int
__wrap_io_uring_queue_init_params(unsigned entries, io_uring *ring,
                                  io_uring_params *params) noexcept {
  if (active && active->fail_setup &&
      std::this_thread::get_id() != active->owner)
    return -ENOMEM;
  return __real_io_uring_queue_init_params(entries, ring, params);
}

extern "C" void __real_io_uring_queue_exit(io_uring *) noexcept;
extern "C" void __wrap_io_uring_queue_exit(io_uring *ring) noexcept {
  __real_io_uring_queue_exit(ring);
  if (active && std::this_thread::get_id() != active->owner)
    active->helper_exited.store(true);
}

extern "C" int __real_io_uring_wait_cqe_timeout(io_uring *, io_uring_cqe **,
                                                __kernel_timespec *) noexcept;
extern "C" int
__wrap_io_uring_wait_cqe_timeout(io_uring *ring, io_uring_cqe **entry,
                                 __kernel_timespec *timeout) noexcept {
  if (active && std::this_thread::get_id() == active->owner &&
      active->reads_staged && !active->park_checked) {
    active->park_checked = true;
    active->batch_entered.wait();
    active->caller_at_park.count_down();
    // Publish after the caller park check but before its one-CQE syscall.
    active->control_published.wait();
  }
  return __real_io_uring_wait_cqe_timeout(ring, entry, timeout);
}

// Link real regular-file reads behind test-only eventfd gates. The gate
// success CQEs are skipped; all reported data CQEs come from the real READs.
extern "C" int __real_io_uring_submit(io_uring *) noexcept;
extern "C" int __wrap_io_uring_submit(io_uring *ring) noexcept {
  if (!active || std::this_thread::get_id() == active->owner)
    return __real_io_uring_submit(ring);
  const auto head = ring->sq.sqe_head;
  const auto tail = ring->sq.sqe_tail;
  auto at = [&](unsigned i) -> io_uring_sqe & {
    return ring->sq.sqes[i & ring->sq.ring_mask];
  };
  bool reads = false;
  for (auto i = head; i != tail; ++i) {
    auto &entry = at(i);
    if (entry.opcode == IORING_OP_ASYNC_CANCEL &&
        entry.addr & sched_flow::io::uring::native_id_bit) {
      if (active->cancels.fetch_add(1, std::memory_order_relaxed) == 0)
        active->cancel_submitted = time::now();
      check(active->waits.load() == 1 && !active->in_wait.load());
    }
    if (entry.opcode == IORING_OP_READ) {
      reads = true;
      if (active->retire) {
        const auto gate = entry.off;
        const auto id = entry.user_data;
        check(gate < requests);
        io_uring_prep_poll_add(&entry, active->gates[gate], POLLIN);
        entry.user_data = id;
      }
    }
  }
  if (!reads || active->retire) {
    const auto submitted = __real_io_uring_submit(ring);
    if (reads) {
      check(submitted == requests);
      active->reads_staged.store(true);
    }
    return submitted;
  }

  check(tail - head == requests);
  for (unsigned i = 0; i != requests; ++i)
    check(io_uring_get_sqe(ring) != nullptr);
  for (unsigned i = requests; i-- != 0;) {
    const auto &read = at(head + i);
    const auto gate = read.off;
    check(read.opcode == IORING_OP_READ && gate < requests);
    at(head + 2 * i + 1) = read;
    auto &poll = at(head + 2 * i);
    poll = {};
    io_uring_prep_poll_add(&poll, active->gates[gate], POLLIN);
    poll.flags = IOSQE_IO_LINK | IOSQE_CQE_SKIP_SUCCESS;
    poll.user_data = 40 + i;
  }
  const auto submitted = __real_io_uring_submit(ring);
  check(submitted == 2 * requests);
  active->reads_staged.store(true);
  return submitted;
}

extern "C" int __real_io_uring_wait_cqes_min_timeout(io_uring *,
                                                     io_uring_cqe **, unsigned,
                                                     __kernel_timespec *,
                                                     unsigned,
                                                     sigset_t *) noexcept;
extern "C" int __wrap_io_uring_wait_cqes_min_timeout(
    io_uring *ring, io_uring_cqe **entry, unsigned count,
    __kernel_timespec *timeout, unsigned delay, sigset_t *mask) noexcept {
  if (!active || count == 2)
    return __real_io_uring_wait_cqes_min_timeout(ring, entry, count, timeout,
                                                 delay, mask);
  check(std::this_thread::get_id() != active->owner && count == requests);
  check(active->waits.fetch_add(1) == 0);
  active->in_wait.store(true);
  active->enter = time::now();
  active->batch_entered.count_down();
  if (active->retire)
    active->enter_kernel.wait();
  active->kernel_enter = time::now();
  const auto rc = __real_io_uring_wait_cqes_min_timeout(ring, entry, count,
                                                        timeout, delay, mask);
  active->waited = time::now();
  unsigned head;
  io_uring_for_each_cqe(ring, head, *entry) {
    if ((*entry)->user_data & sched_flow::io::uring::native_id_bit)
      active->data_cqes.fetch_add(1);
    else
      active->wake_cqes.fetch_add(1);
  }
  active->in_wait.store(false);
  return rc;
}

namespace {
void run(bool retire) {
  fixture state{.retire = retire};
  active = &state;
  for (auto &gate : state.gates) {
    gate = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    check(gate >= 0);
  }
  {
    const polling_options options{.minimum_wait = {requests, 1ms},
                                  .separate_batch_issuer = true};
    using namespace sched_flow::io::uring;
    auto started =
        file_context::start_polling(baseline_release, baseline_build, options);
    check(started.has_value());
    auto &context = *started;
    const auto caps = context.polling();
    check(!caps.sqpoll && !caps.iopoll && caps.batch_issuer_threads == 1 &&
          caps.batch_sq_entries == 32 && caps.batch_cq_entries == 64 &&
          caps.batch_bridge_entries == 64 && caps.minimum_wait.delay == 1ms &&
          caps.minimum_wait.completions == requests);
    char name[] = "./sched-flow-batch-XXXXXX";
    const auto fd = ::mkostemp(name, O_CLOEXEC);
    const std::array input{'a', 'b', 'c', 'd'};
    check(fd >= 0 && ::unlink(name) == 0 &&
          ::write(fd, input.data(), input.size()) ==
              static_cast<ssize_t>(input.size()));
    auto file = context.adopt_file(fd).value();
    std::array<std::byte, requests> bytes{};
    std::array<result, requests> transfers{};
    inplace_stop_source stop;
    const auto file_deadline = time::now() + 250ms;
    auto make = [&](unsigned i) {
      return execution::connect(
          read_exactly_at(file, std::span{bytes}.subspan(i, 1), i,
                          {.deadline = retire && i == 1
                                           ? std::optional{file_deadline}
                                           : std::nullopt}),
          receiver{&transfers[i],
                   i == 0 ? stop.get_token() : inplace_stop_token{}});
    };
    auto first = make(0);
    auto second = make(1);
    auto third = make(2);
    auto fourth = make(3);
    result control, closed;
    inplace_stop_source already_stopped;
    check(already_stopped.request_stop());
    auto probe =
        execution::connect(read_exactly_at(file, {}, 0),
                           receiver{&control, already_stopped.get_token()});
    auto closing = execution::connect(close(file), receiver{&closed});
    const auto limit = time::now() + 3s;
    std::latch open_data{1};
    time::time_point control_offer;
    std::jthread producer([&] {
      state.caller_at_park.wait();
      control_offer = time::now();
      if (retire)
        check(stop.request_stop());
      execution::start(probe);
      state.control_published.count_down();
      if (!retire) {
        open_data.wait();
        for (const int gate : state.gates)
          release_gate(gate);
      }
    });
    execution::start(first);
    execution::start(second);
    execution::start(third);
    execution::start(fourth);

    // The test observes the ordinary caller owner adopting a remote command
    // via its receiver while the data issuer is still inside the batch wait.
    while (!control.terminal.index() && time::now() < limit)
      context.wait_until(std::min(limit, time::now() + 20ms));
    check(std::holds_alternative<stopped>(control.terminal) && state.in_wait);
    if (retire) {
      while (time::now() < file_deadline)
        context.wait_until(file_deadline);
      context.poll();
      execution::start(closing);
      context.poll();
      check(!closed.terminal.index() && bytes == decltype(bytes){});
      for (const auto &result : transfers)
        check(!result.terminal.index());
      state.enter_kernel.count_down();
    } else {
      open_data.count_down();
    }
    auto finished = [&] {
      for (auto &result : transfers)
        if (!result.terminal.index())
          return false;
      return true;
    };
    while (!finished() && time::now() < limit)
      context.wait_until(std::min(limit, time::now() + 20ms));
    check(finished());
    if (!retire)
      execution::start(closing);
    while (!closed.terminal.index() && time::now() < limit)
      context.wait_until(std::min(limit, time::now() + 20ms));
    check(std::holds_alternative<bool>(closed.terminal));
    check(::fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    producer.join();
    for (unsigned i = 0; i != requests; ++i) {
      const auto &result = transfers[i].terminal;
      if (retire) {
        const auto expected = i == 0   ? stop_reason::requested
                              : i == 1 ? stop_reason::deadline
                                       : stop_reason::shutdown;
        const auto *error = std::get_if<io_error>(&result);
        check(error && error->stop == expected && !error->confirmed_bytes &&
              bytes[i] == std::byte{} &&
              transfers[i].delivered <= closed.delivered);
      } else {
        check(std::get<transfer_result>(result).bytes == 1 &&
              bytes[i] == static_cast<std::byte>(input[i]));
      }
    }
    check(state.waits == 1 && state.park_checked);
    if (retire)
      check(state.cancels == requests &&
            state.waited <= state.cancel_submitted);
    else
      check(state.data_cqes > 1);

    auto ns = [](auto duration) {
      return static_cast<long long>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(duration)
              .count());
    };
    std::printf("%s batch_calls=%u batch_cqes=%u wake_cqes=%u cancels=%u "
                "wait_ns=%lld kernel_wait_ns=%lld offer_to_control_ns=%lld "
                "control_to_wait_return_ns=%lld "
                "wait_return_to_cancel_ns=%lld\n",
                retire ? "retire" : "native", state.waits.load(),
                state.data_cqes.load(), state.wake_cqes.load(),
                state.cancels.load(), ns(state.waited - state.enter),
                ns(state.waited - state.kernel_enter),
                ns(control.delivered - control_offer),
                ns(state.waited - control.delivered),
                retire ? ns(state.cancel_submitted - state.waited) : -1LL);
  }
  check(state.helper_exited);
  active = nullptr;
  for (const int fd : state.gates)
    check(::close(fd) == 0);
}
} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  const std::string_view mode{argv[1]};
  if (mode == "setup-failure") {
    fixture state{.retire = false, .fail_setup = true};
    active = &state;
    using namespace sched_flow::io::uring;
    auto refused = file_context::start_polling(
        baseline_release, baseline_build,
        {.minimum_wait = {requests, 1ms}, .separate_batch_issuer = true});
    check(!refused && refused.error() == std::errc::not_enough_memory);
    active = nullptr;
    return 0;
  }
  check(mode == "native" || mode == "retire");
  run(mode == "retire");
}

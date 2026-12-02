#include "baseline.hpp"
#include "poll/batch_issuer.hpp"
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
#include <semaphore>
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
  std::atomic<bool> helper_exited{};
  bool park_checked{};
  time::time_point enter{}, kernel_enter{}, waited{}, cancel_submitted{};
};
// Set before the helper exists and cleared after joining it.
fixture *active{};

struct park_fixture {
  const bool before_arm;
  const bool idle_close;
  const std::thread::id owner = std::this_thread::get_id();
  std::latch at_boundary{1};
  std::latch resume{1};
  std::counting_semaphore<> progress{0};
  unsigned events{}, writes{};
  bool wait_checked{};

  void pause() noexcept {
    at_boundary.count_down();
    resume.wait();
  }
};
park_fixture *park{};

struct grant_fixture {
  std::array<int, requests> gates{};
  std::latch at_first_wait{1}, resume_first_wait{1};
  std::latch at_selection{1}, resume_selection{1};
  std::counting_semaphore<> progress{0};
  unsigned wake_reads{}, reads_at_first_wait{}, reads_at_selection{};
  unsigned owner_writes{}, native_waits{};
  bool first_wait{}, selection_paused{};
  bool staged{};
};
grant_fixture *selection{};

struct reverse_fixture {
  const std::string_view mode;
  const std::thread::id owner = std::this_thread::get_id();
  std::array<int, 2> gates{-1, -1};
  std::latch at_submit{1}, allow_submit{1};
  std::latch accepted_wait{1}, at_owner_wait{1};
  std::latch at_delayed_write{1}, external_stop_written{1}, allow_write{1};
  std::counting_semaphore<> progress{0};
  std::atomic<unsigned> helper_writes{}, cancels{};
  unsigned timed_waits{};
  bool force_before{}, force_after{}, before_checked{}, after_checked{};
  bool submitted{}, waiting_reported{}, helper_exited{};
};
reverse_fixture *reverse{};
thread_local bool reverse_helper{};

struct short_fixture {
  const std::thread::id owner = std::this_thread::get_id();
  std::array<int, 2> gates{};
  std::latch staged{1}, first_enter{1}, suffix_enter{1}, release_suffix{1};
  std::counting_semaphore<> progress{0};
  unsigned cancels{};
};
short_fixture *short_submit{};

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
    check(std::this_thread::get_id() ==
              (reverse ? reverse->owner : active->owner) &&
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

namespace sched_flow::io::uring {
void test_before_reverse_park() noexcept {
  if (!reverse || !reverse->force_before)
    return;
  reverse->force_before = false;
  reverse->before_checked = true;
  const auto writes = reverse->helper_writes.load();
  if (reverse->mode == "reverse-ack-before" ||
      reverse->mode == "reverse-quiet-ack") {
    reverse->allow_submit.count_down();
    reverse->accepted_wait.wait();
    check(!reverse->progress.try_acquire());
  } else {
    release_gate(reverse->gates[0]);
    reverse->progress.acquire();
  }
  check(reverse->helper_writes == writes);
}

void test_after_reverse_progress() noexcept {
  if (reverse)
    reverse->progress.release();
}
} // namespace sched_flow::io::uring

namespace sched_flow::io::uring::poll {
void test_before_batch_selection() noexcept {
  if (selection && selection->first_wait && !selection->selection_paused &&
      selection->wake_reads > selection->reads_at_first_wait) {
    selection->selection_paused = true;
    selection->reads_at_selection = selection->wake_reads;
    selection->at_selection.count_down();
    selection->resume_selection.wait();
  }
}
} // namespace sched_flow::io::uring::poll

extern "C" int __real_io_uring_get_events(io_uring *) noexcept;
extern "C" int __wrap_io_uring_get_events(io_uring *ring) noexcept {
  // The first GETEVENTS is the startup poll validation.
  if (park && park->before_arm && ++park->events == 2)
    park->pause();
  return __real_io_uring_get_events(ring);
}

extern "C" int __real___io_uring_get_cqe(io_uring *, io_uring_cqe **, unsigned,
                                         unsigned, sigset_t *) noexcept;
extern "C" int __wrap___io_uring_get_cqe(io_uring *ring, io_uring_cqe **cqe,
                                         unsigned submit, unsigned wait,
                                         sigset_t *mask) noexcept {
  if (park && !park->before_arm && wait == 1 && !park->wait_checked) {
    park->wait_checked = true;
    park->pause();
  }
  if (selection && selection->staged && wait == 1 && !selection->first_wait) {
    selection->first_wait = true;
    selection->reads_at_first_wait = selection->wake_reads;
    selection->at_first_wait.count_down();
    selection->resume_first_wait.wait();
  }
  if (reverse_helper && wait == 1 && reverse->submitted &&
      !reverse->waiting_reported) {
    reverse->waiting_reported = true;
    reverse->accepted_wait.count_down();
  }
  return __real___io_uring_get_cqe(ring, cqe, submit, wait, mask);
}

extern "C" ssize_t __real_read(int, void *, size_t);
extern "C" ssize_t __wrap_read(int fd, void *value, size_t size) {
  const auto received = __real_read(fd, value, size);
  if (selection && received == sizeof(std::uint64_t))
    ++selection->wake_reads; // Only the helper reads an eventfd in this case.
  return received;
}

extern "C" ssize_t __real_write(int, const void *, size_t);
extern "C" ssize_t __wrap_write(int fd, const void *value, size_t size) {
  if (reverse_helper && size == sizeof(std::uint64_t) &&
      reverse->helper_writes.fetch_add(1) == 0 &&
      reverse->mode == "reverse-delayed-stop") {
    reverse->at_delayed_write.count_down();
    reverse->allow_write.wait();
  }
  const auto written = __real_write(fd, value, size);
  if (park && written == sizeof(std::uint64_t)) {
    check(std::this_thread::get_id() == park->owner);
    ++park->writes;
    if (park->idle_close)
      park->resume.count_down();
  }
  if (selection && written == sizeof(std::uint64_t) &&
      std::ranges::find(selection->gates, fd) == selection->gates.end())
    ++selection->owner_writes;
  return written;
}

extern "C" int __real_io_uring_queue_init_params(unsigned, io_uring *,
                                                 io_uring_params *) noexcept;
extern "C" int
__wrap_io_uring_queue_init_params(unsigned entries, io_uring *ring,
                                  io_uring_params *params) noexcept {
  reverse_helper = reverse && std::this_thread::get_id() != reverse->owner;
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
  if (reverse_helper)
    reverse->helper_exited = true;
}

extern "C" int __real_io_uring_wait_cqe_timeout(io_uring *, io_uring_cqe **,
                                                __kernel_timespec *) noexcept;
extern "C" int
__wrap_io_uring_wait_cqe_timeout(io_uring *ring, io_uring_cqe **entry,
                                 __kernel_timespec *timeout) noexcept {
  if (reverse && std::this_thread::get_id() == reverse->owner) {
    ++reverse->timed_waits;
    if (reverse->force_after) {
      reverse->force_after = false;
      reverse->after_checked = true;
      if (reverse->mode == "reverse-delayed-stop" ||
          reverse->mode == "reverse-quiet-ack") {
        if (reverse->mode == "reverse-delayed-stop")
          release_gate(reverse->gates[1]);
        else
          reverse->at_owner_wait.count_down();
        reverse->external_stop_written.wait();
      } else {
        if (reverse->mode == "reverse-ack-after")
          reverse->allow_submit.count_down();
        else
          release_gate(reverse->gates[0]);
        reverse->progress.acquire();
      }
      const auto waited =
          __real_io_uring_wait_cqe_timeout(ring, entry, timeout);
      check(waited == 0);
      return waited;
    }
  }
  if (active && std::this_thread::get_id() == active->owner &&
      !active->park_checked) {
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
  using sched_flow::io::uring::native_id_bit;
  if (short_submit && std::this_thread::get_id() != short_submit->owner) {
    auto &sq = ring->sq;
    const unsigned head = sq.sqe_head, tail = sq.sqe_tail;
    auto at = [&](unsigned i) -> io_uring_sqe & {
      return sq.sqes[i & sq.ring_mask];
    };
    if (head != tail && at(head).opcode == IORING_OP_READ) {
      check(tail - head == short_submit->gates.size());
      for (unsigned i = head; i != tail; ++i) {
        auto &read = at(i);
        const auto id = read.user_data;
        const auto gate = read.off;
        check(read.opcode == IORING_OP_READ &&
              gate < short_submit->gates.size());
        io_uring_prep_poll_add(&read, short_submit->gates[gate], POLLIN);
        read.user_data = id;
      }
      short_submit->staged.count_down();
      short_submit->first_enter.wait();
      sq.sqe_tail = head + 1;
      const auto count = __real_io_uring_submit(ring);
      sq.sqe_tail = tail;
      check(count == 1);
      return count;
    }
    if (head != tail && (at(head).user_data & native_id_bit) &&
        at(head).opcode == IORING_OP_POLL_ADD) {
      short_submit->suffix_enter.count_down();
      short_submit->release_suffix.wait();
    }
    for (unsigned i = head; i != tail; ++i)
      if (at(i).opcode == IORING_OP_ASYNC_CANCEL &&
          (at(i).addr & native_id_bit))
        ++short_submit->cancels;
  }
  if (reverse_helper) {
    for (auto i = ring->sq.sqe_head; i != ring->sq.sqe_tail; ++i) {
      auto &sqe = ring->sq.sqes[i & ring->sq.ring_mask];
      if (sqe.opcode == IORING_OP_READ) {
        if (!reverse->submitted) {
          reverse->at_submit.count_down();
          reverse->allow_submit.wait();
          reverse->submitted = true;
        }
        const auto id = sqe.user_data;
        check(sqe.off < reverse->gates.size() && reverse->gates[sqe.off] >= 0);
        io_uring_prep_poll_add(&sqe, reverse->gates[sqe.off], POLLIN);
        sqe.user_data = id;
      }
      if (sqe.opcode == IORING_OP_ASYNC_CANCEL && (sqe.addr & native_id_bit))
        reverse->cancels.fetch_add(1);
    }
  }
  if (selection) {
    for (auto i = ring->sq.sqe_head; i != ring->sq.sqe_tail; ++i) {
      auto &read = ring->sq.sqes[i & ring->sq.ring_mask];
      if (read.opcode == IORING_OP_READ) {
        const auto gate = read.off;
        const auto id = read.user_data;
        check(gate < requests);
        io_uring_prep_poll_add(&read, selection->gates[gate], POLLIN);
        read.user_data = id;
        selection->staged = true;
      }
    }
  }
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
    if (entry.opcode == IORING_OP_ASYNC_CANCEL && entry.addr & native_id_bit) {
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
    if (reads)
      check(submitted == requests);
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
  if (selection && count == requests) {
    check(selection->selection_paused && selection->native_waits++ == 0);
    // Keep all four data polls pending until the fresh grant's wake was
    // drained. The sole grant must still get here without another permit.
    check(selection->wake_reads == selection->reads_at_selection + 1);
    for (const int gate : selection->gates)
      release_gate(gate);
  }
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
void run_ack_short() {
  using namespace sched_flow::io::uring;
  short_fixture state;
  short_submit = &state;
  for (auto &gate : state.gates) {
    gate = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    check(gate >= 0);
  }
  {
    poll::batch_issuer issuer{
        [](void *out) noexcept {
          static_cast<short_fixture *>(out)->progress.release();
        },
        &state,
        {requests, 1ms}};
    polling_capabilities caps;
    check(issuer.start(caps) == 0);
    for (unsigned i = 0; i != state.gates.size(); ++i) {
      io_uring_sqe read{};
      io_uring_prep_read(&read, -1, nullptr, 1, i);
      read.user_data = native_id_bit | (19u + i);
      check(issuer.commit(read) == i + 1);
    }
    issuer.flush();
    state.staged.wait();
    check(!issuer.await_publication(2));
    state.first_enter.count_down();
    state.suffix_enter.wait();
    check(issuer.published(1) && !issuer.published(2));
    check(!state.progress.try_acquire()); // Ticket one cannot satisfy two.
    check(issuer.await_publication(1));   // Publication beat registration.
    check(!issuer.await_publication(2));  // Rearm while suffix is pending.
    state.release_suffix.count_down();
    state.progress.acquire(); // Neither target can complete until canceled.
    check(issuer.published(2));
    check(!issuer.await_publication(0));
    for (unsigned i = 0; i != state.gates.size(); ++i) {
      io_uring_sqe cancel{};
      io_uring_prep_cancel64(&cancel, native_id_bit | (19u + i), 0);
      cancel.user_data = native_id_bit | (25u + i);
      check(issuer.commit(cancel) == i + 3);
    }
    issuer.flush();
    // Independent completion wakes retire both targets and both cancels.
    std::array<bool, 4> seen{};
    for (unsigned count = 0; count != seen.size();) {
      poll::batch_issuer::completion cqe{};
      if (!issuer.consume(cqe)) {
        state.progress.acquire();
        continue;
      }
      const auto id = cqe.id & ~native_id_bit;
      check((id >= 19 && id <= 20) || (id >= 25 && id <= 26));
      const unsigned index = id < 25 ? id - 19 : id - 23;
      check(!seen[index] && !cqe.flags &&
            cqe.result == (id < 25 ? -ECANCELED : 0));
      seen[index] = true;
      ++count;
    }
  }
  check(state.cancels == 2);
  short_submit = nullptr;
  for (const int gate : state.gates)
    check(::close(gate) == 0);
  std::puts(
      "short submission: below threshold quiet, rearm woke, 4 CQEs retired");
}

void run_reverse(std::string_view mode) {
  reverse_fixture state{.mode = mode};
  reverse = &state;
  {
    auto started = file_context::start_polling(
        sched_flow::io::uring::baseline_release,
        sched_flow::io::uring::baseline_build,
        {.minimum_wait = {requests, 1ms}, .separate_batch_issuer = true});
    check(started.has_value());
    auto &context = *started;
    if (mode != "reverse-idle") {
      const bool completion = mode.starts_with("reverse-completion");
      const bool before = mode.ends_with("-before");
      const bool delayed = mode == "reverse-delayed-stop";
      const bool quiet = mode == "reverse-quiet-ack";
      state.gates[0] = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
      if (delayed) {
        state.gates[1] = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        check(state.gates[1] >= 0);
      }
      char name[] = "./sched-flow-reverse-XXXXXX";
      const auto fd = ::mkostemp(name, O_CLOEXEC);
      check(state.gates[0] >= 0 && fd >= 0 && ::unlink(name) == 0);
      auto file = context.adopt_file(fd).value();
      result transferred, unrelated, closed;
      inplace_stop_source stop;
      std::array<std::byte, 1> bytes{}, other_bytes{};
      auto reading =
          execution::connect(read_exactly_at(file, std::span{bytes}, 0),
                             receiver{&transferred, stop.get_token()});
      auto other =
          execution::connect(read_exactly_at(file, std::span{other_bytes}, 1),
                             receiver{&unrelated});
      execution::start(reading);
      if (delayed)
        execution::start(other);
      context.poll();
      state.at_submit.wait();
      if (completion || delayed) {
        state.allow_submit.count_down();
        state.accepted_wait.wait();
        check(!state.progress.try_acquire() && state.helper_writes == 0);
      } else if (!quiet) {
        check(stop.request_stop()); // Target not yet published to the kernel.
      }
      context.poll();
      context.poll();
      check(!transferred.terminal.index() && state.cancels == 0);
      std::optional<std::jthread> stopper;
      if (delayed || quiet) {
        stopper.emplace([&] {
          (delayed ? state.at_delayed_write : state.at_owner_wait).wait();
          check(stop.request_stop());
          state.external_stop_written.count_down();
        });
      }

      state.force_before = before || quiet;
      state.force_after = !before;
      const auto until = time::now() + 2s;
      while (!state.before_checked && !state.after_checked &&
             time::now() < until)
        context.wait_until(until);
      check(state.before_checked || state.after_checked);
      if (before)
        check(state.timed_waits == 0);
      else if (quiet)
        // An ordinary ACK arrived during the park check. The same turn
        // still entered the kernel and only the independent stop woke it.
        check(state.before_checked && state.after_checked &&
              state.timed_waits == 1 && state.helper_writes == 0);
      else
        check(state.helper_writes != 0);
      if (delayed) {
        // The native caller wait has already returned on external stop
        // while the claimed helper write is still blocked before syscall.
        check(!state.allow_write.try_wait() && state.cancels == 0);
        context.poll();
        const auto *received =
            std::get_if<transfer_result>(&unrelated.terminal);
        check(received && received->bytes == 1);
        state.allow_write.count_down();
      }
      if (stopper)
        stopper->join();
      while (!transferred.terminal.index() && time::now() < until)
        context.wait_until(until);
      if (completion) {
        check(std::get<transfer_result>(transferred.terminal).bytes == 1);
      } else {
        const auto *error = std::get_if<io_error>(&transferred.terminal);
        // The data gate never opens, even during retirement.
        check(error && error->stop == stop_reason::requested &&
              !error->confirmed_bytes && bytes[0] == std::byte{} &&
              state.cancels == 1);
      }
      auto closing = execution::connect(close(file), receiver{&closed});
      execution::start(closing);
      while (!closed.terminal.index() && time::now() < until)
        context.wait_until(until);
      check(std::holds_alternative<bool>(closed.terminal));
      check(::fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    }
  }
  check(state.helper_exited);
  if (mode == "reverse-idle")
    check(state.timed_waits == 0 && state.helper_writes == 0);
  for (const int gate : state.gates)
    if (gate >= 0)
      check(::close(gate) == 0);
  reverse = nullptr;
}

void run_grant_selection() {
  using namespace sched_flow::io::uring;
  using sched_flow::io::uring::poll::batch_issuer;

  grant_fixture state;
  selection = &state;
  for (auto &gate : state.gates) {
    gate = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    check(gate >= 0);
  }
  {
    batch_issuer issuer{[](void *out) noexcept {
                          static_cast<grant_fixture *>(out)->progress.release();
                        },
                        &state,
                        {requests, 1ms}};
    polling_capabilities caps;
    check(issuer.start(caps) == 0);
    for (unsigned i = 0; i != requests; ++i) {
      io_uring_sqe read{};
      // The submit wrapper turns these reads into pending native polls so
      // only a deliberately granted batch can release their completions.
      io_uring_prep_read(&read, -1, nullptr, 1, i);
      read.user_data = native_id_bit | (19u + i);
      check(issuer.commit(read).has_value());
    }
    issuer.flush();

    state.at_first_wait.wait();
    issuer.begin_turn();
    issuer.permit(time::now() + 1s);
    issuer.inhibit();
    issuer.begin_turn(); // Advance the epoch while the old wake is pending.
    state.resume_first_wait.count_down();

    // Hold the helper after arming and its final CQ check, before it
    // selects a wait. The old wake has already been drained.
    state.at_selection.wait();
    const auto prior_writes = state.owner_writes;
    issuer.permit(time::now() + 1s);
    issuer.permit(time::now() - 1s); // Must not overwrite the valid cutoff.
    check(state.owner_writes == prior_writes + 1);
    state.resume_selection.count_down();
    for (unsigned count = 0; count != requests;) {
      batch_issuer::completion event{};
      if (issuer.consume(event)) {
        check(!event.flags && event.result == POLLIN);
        ++count;
      } else {
        state.progress.acquire();
      }
    }
  }
  check(state.native_waits == 1);
  selection = nullptr;
  for (const int gate : state.gates)
    check(::close(gate) == 0);
}

void run_park(std::string_view mode) {
  using namespace sched_flow::io::uring;
  using sched_flow::io::uring::poll::batch_issuer;

  park_fixture state{.before_arm = mode == "publish-before-park",
                     .idle_close = mode == "idle-close"};
  park = &state;
  {
    batch_issuer issuer{[](void *out) noexcept {
                          static_cast<park_fixture *>(out)->progress.release();
                        },
                        &state,
                        {requests, 1ms}};
    polling_capabilities caps;
    check(issuer.start(caps) == 0);
    state.at_boundary.wait();
    issuer.begin_turn();
    issuer.permit(time::now() + 1s);
    issuer.permit(time::now() + 1s);
    check(state.writes == 0); // No data wait can use a permission yet.
    issuer.inhibit();
    issuer.permit(time::now() + 1s);
    check(state.writes == 0);

    if (!state.idle_close) {
      char name[] = "./sched-flow-park-XXXXXX";
      const auto fd = ::mkostemp(name, O_CLOEXEC);
      constexpr char value = 'a';
      check(fd >= 0 && ::unlink(name) == 0 && __real_write(fd, &value, 1) == 1);
      char received{};
      io_uring_sqe read{};
      io_uring_prep_read(&read, fd, &received, 1, 0);
      read.user_data = native_id_bit | 19;
      const auto first = issuer.commit(read);
      issuer.flush();
      char second_received{};
      io_uring_prep_read(&read, fd, &second_received, 1, 0);
      read.user_data = native_id_bit | 20;
      const auto second = issuer.commit(read);
      issuer.flush();
      // These two publications either precede the arm or share one wake.
      check(state.writes == (state.before_arm ? 0u : 1u));
      state.resume.count_down();
      for (unsigned count = 0; count != 2;) {
        batch_issuer::completion event{};
        if (issuer.consume(event)) {
          check((event.id == (native_id_bit | 19) ||
                 event.id == (native_id_bit | 20)) &&
                !event.flags && event.result == 1);
          ++count;
        } else {
          state.progress.acquire();
        }
      }
      check(first && second && issuer.published(*first) &&
            issuer.published(*second));
      check(received == value && second_received == value);
      check(::close(fd) == 0);
    }
  }
  if (state.idle_close)
    check(state.writes == 1); // No external traffic can rescue retirement.
  park = nullptr;
}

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
  if (mode == "ack-short") {
    run_ack_short();
    return 0;
  }
  if (mode.starts_with("reverse-")) {
    run_reverse(mode);
    return 0;
  }
  if (mode == "grant-selection") {
    run_grant_selection();
    return 0;
  }
  if (mode == "publish-before-park" || mode == "publish-after-park" ||
      mode == "idle-close") {
    run_park(mode);
    return 0;
  }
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

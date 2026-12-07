#include "native.hpp"
#include <sched-flow/memory/resource.hpp>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace sched_flow::io;
using namespace sched_flow::io::uring;

void check(bool value, const char *reason) {
  if (!value) {
    std::fprintf(stderr, "%s\n", reason);
    std::abort();
  }
}

template <typename Result>
Result const &outcome(std::optional<transfer_outcome> const &value) {
  if (value) {
    if (const auto *result = std::get_if<Result>(&*value))
      return *result;
  }

  check(false, "unexpected transfer outcome");

  std::abort();
}

// Each enter consumes only the prefix the test permits. Completion injection
// is independent of submission, including the order of target and cancel.
class scripted_port : public native_port {
public:
  registration_table *registrations() noexcept override { return fixed; }

  bool post(command &record) noexcept override {
    if (!commands.reserve())
      return false;

    commands.publish(record);

    return true;
  }

  std::optional<std::uint64_t> commit(io_uring_sqe const &sqe,
                                      bool) noexcept override {
    if (std::exchange(refuse_commit, false))
      return std::nullopt;

    check(prepared < entries.size(), "script exhausted");
    entries[prepared++] = sqe;

    return progress.ticket(prepared - submitted);
  }

  bool published(std::uint64_t ticket) const noexcept override {
    return progress.published(ticket);
  }

  void wake() noexcept override { ++wakes; }

  struct enter_result {
    unsigned consumed;
    int status;
  };

  void enter(enter_result result) {
    check(result.consumed <= prepared - submitted,
          "submit exceeded pending suffix");
    const auto pending = prepared - submitted;
    submitted += result.consumed;
    progress.observe(pending, prepared - submitted, result.status);
  }

  void submit(unsigned count) { enter({count, static_cast<int>(count)}); }

  void finish(native_service &service, unsigned index, int result) const {
    check(index < submitted, "test completed an unsubmitted SQE");
    service.complete(entries[index].user_data, 0, result);
  }

  std::array<io_uring_sqe, 32> entries{};
  registration_table *fixed{};
  mailbox commands{2};
  submission_progress progress;
  unsigned prepared = 0;
  unsigned submitted = 0;
  unsigned wakes = 0;
  bool refuse_commit{};
};

struct observations {
  std::optional<transfer_outcome> transfer;
  unsigned closes = 0;
};

void transfer_done(void *context, transfer_outcome outcome) noexcept {
  auto &value = static_cast<observations *>(context)->transfer;

  check(!value.has_value(), "duplicate transfer delivery");

  value = outcome;
}

void close_done(void *context, std::optional<io_error> error) noexcept {
  check(!error, "unexpected close error");

  ++static_cast<observations *>(context)->closes;
}

void drain(native_service &service, phase current) {
  for (unsigned i = 0; i != 32; ++i)
    if (!service.service_one(current))
      return;

  check(false, "service phase did not quiesce");
}

void adopt(scripted_port &port) {
  while (port.commands.service_one()) {
  }
}

void callback_acknowledgement_uses_only_the_port() {
  class pausing_port final : public scripted_port {
  public:
    void wake() noexcept override {
      if (std::this_thread::get_id() == owner) {
        scripted_port::wake();
        return;
      }

      entered.count_down();
      resume.wait();
      finished.count_down();
    }

    const std::thread::id owner = std::this_thread::get_id();
    std::latch entered{1};
    std::latch resume{1};
    std::latch finished{1};
  } port;
  device_group device{{1, 4}, {&port}};
  native_service service{port, device};

  native_resource file;
  check(service.attach(file, {61, descriptor_kind::ordinary}), "attach file");

  sched_flow::inplace_stop_source source;
  check(source.request_stop(), "could not request precommit stop");

  std::array<std::byte, 4> payload{};

  observations result;
  native_transfer op{file,    mutable_buffer{payload},
                     0,       transfer_done,
                     &result, {.stop_token = source.get_token()}};
  check(service.post(op) == start_result::accepted, "could not post transfer");

  adopt(port);

  drain(service, phase::control);

  check(!result.transfer && port.prepared == 0,
        "precommit stop touched the kernel or was delivered during control");
  // This delivery pass queues callback retirement, after which the
  // retirement lane enters the port wake. It can race this first pass.
  drain(service, phase::delivery);

  port.entered.wait();
  // The control acknowledgement is visible while the detached port
  // notification is paused. Keep every object alive through the test.
  drain(service, phase::delivery);

  static_cast<void>(outcome<stopped>(result.transfer));

  check(!port.finished.try_wait(), "acknowledgement wake was not paused");
  port.resume.count_down();
  port.finished.wait();

  service.request_cleanup(file);
  drain(service, phase::control);

  port.submit(1);
  port.finish(service, 0, 0);
  check(service.quiescent(), "resource did not retire after stop delivery");
}

void retirement_and_exhaustion() {
  scripted_port port;
  device_group device{{2, 8}, {&port}};
  native_service service{port,
                         device,
                         {.operations = 2,
                          .native_requests = 1,
                          .resources = 2,
                          .payloads = 2,
                          .timers = 1,
                          .deliveries = 2,
                          .close_waiters = 2}};

  native_resource first;

  native_resource second;

  check(service.attach(first, {40, descriptor_kind::ordinary}), "attach first");
  check(service.attach(second, {41, descriptor_kind::direct}), "attach second");

  observations first_result;

  observations second_result;

  std::array<std::byte, 4> a{}, b{};
  native_transfer one{first, mutable_buffer{a}, 0, transfer_done,
                      &first_result};

  native_transfer two{second, mutable_buffer{b}, 0, transfer_done,
                      &second_result};

  native_close release_first{first, close_done, &first_result};

  native_close release_second{second, close_done, &second_result};

  native_close extra{first, close_done, &first_result};
  check(service.reserve(release_first) && service.reserve(release_second) &&
            !service.reserve(extra),
        "close waiters did not have a separate bounded account");
  check(service.post(one) == start_result::accepted &&
            service.post(two) == start_result::accepted,
        "initial transfers rejected");

  check(!port.commands.reserve(), "ordinary mailbox not exhausted");

  service.start(release_first);

  check(first_result.closes == 0, "started close completed before adoption");

  adopt(port);

  drain(service, phase::admission);

  check(port.prepared == 1 && port.entries[0].fd == 41,
        "close did not prevent the uncommitted first transfer");

  drain(service, phase::control);
  drain(service, phase::delivery);
  drain(service, phase::control);

  check(port.prepared == 2 && port.entries[1].opcode == IORING_OP_CLOSE,
        "close did not obtain its management lane");
  port.enter({.consumed = 0, .status = -EINTR});
  service.stop(two);
  drain(service, phase::control);

  check(port.prepared == 2, "committed but unsubmitted target was canceled");
  port.submit(1);

  drain(service, phase::control);
  drain(service, phase::admission);

  check(port.prepared == 3 &&
            port.entries[2].opcode == IORING_OP_ASYNC_CANCEL &&
            port.entries[2].addr == port.entries[0].user_data,
        "stop did not commit an independent cancellation");
  port.submit(1);

  drain(service, phase::control);

  check(port.prepared == 3, "partial submission replayed a record");
  port.finish(service, 1, 0);
  drain(service, phase::delivery);

  check(first_result.closes == 1, "reserved close did not finish");

  service.start(release_second);

  port.submit(1);
  port.finish(service, 0, -ECANCELED);
  drain(service, phase::control);
  drain(service, phase::delivery);

  check(!second_result.transfer && port.prepared == 3,
        "target result prematurely retired its cancel reference");
  port.finish(service, 2, -ENOENT);
  drain(service, phase::delivery);

  check(outcome<io_error>(second_result.transfer).stop ==
            stop_reason::requested,
        "cancel completion lost target result");

  drain(service, phase::control);
  check(port.prepared == 4 && port.entries[3].opcode == IORING_OP_CLOSE &&
            port.entries[3].file_index == 42 &&
            !(port.entries[3].flags & IOSQE_FIXED_FILE),
        "invalid direct close or close failed to resume");
  port.submit(1);
  port.finish(service, 3, 0);
  drain(service, phase::delivery);
  check(second_result.closes == 1 && service.quiescent(),
        "direct close did not retire");
  check(service.reserve(extra), "retired close did not free waiter quota");
  service.start(extra);

  check(first_result.closes == 2 && port.prepared == 4,
        "tombstone did not close inline without another SQE");
}

void shared_device_turn() {
  scripted_port large_port;

  scripted_port small_port;
  device_group device{{2, 8}, {&large_port, &small_port}};
  native_service large_owner{large_port, device, {.bypass_limit = 1}};
  native_service small_owner{small_port, device, {.owner_index = 1}};

  native_resource large_file;

  native_resource small_file;
  check(large_owner.attach(large_file, {50, descriptor_kind::ordinary}) &&
            small_owner.attach(small_file, {51, descriptor_kind::ordinary}),
        "attach shared device resources");

  std::array<std::byte, 8> big_buffer{};

  std::array<std::byte, 4> a{}, b{}, c{};

  observations big_result, a_result, b_result, c_result;
  native_transfer a_read{small_file, mutable_buffer{a}, 0, transfer_done,
                         &a_result};
  native_transfer b_read{small_file, mutable_buffer{b}, 4, transfer_done,
                         &b_result};
  native_transfer c_read{small_file, mutable_buffer{c}, 8, transfer_done,
                         &c_result};

  native_transfer big_read{large_file,  mutable_buffer{big_buffer},
                           0,           transfer_done,
                           &big_result, {.traffic = traffic_class::background}};

  auto enqueue = [](native_service &owner, scripted_port &port,
                    native_transfer &op) {
    check(owner.post(op) == start_result::accepted, "post shared device");

    adopt(port);

    drain(owner, phase::admission);
  };
  enqueue(small_owner, small_port, a_read);
  small_port.submit(1);

  enqueue(large_owner, large_port, big_read);

  check(!large_port.prepared, "large target exceeded shared device bytes");

  enqueue(small_owner, small_port, b_read);
  small_port.submit(1);

  drain(large_owner, phase::admission); // Age reaches the bypass bound.
  check(!large_port.prepared, "turn took a partial device permit");
  const auto prior_wakes = large_port.wakes;

  small_port.finish(small_owner, 0, 4);
  drain(small_owner, phase::delivery);

  check(large_port.wakes > prior_wakes,
        "peer missed shared release notification");

  enqueue(small_owner, small_port, c_read);

  check(small_port.prepared == 2, "younger shard consumed the reserved turn");
  small_port.finish(small_owner, 1, 4);
  drain(small_owner, phase::delivery);

  drain(large_owner, phase::admission);

  check(large_port.prepared == 1 && large_port.entries[0].len == 8,
        "large legal request missed its capacity release turn");
  large_port.submit(1);

  large_owner.stop(big_read);
  drain(large_owner, phase::control);

  check(large_port.prepared == 2, "large target has no cancellation record");
  large_port.submit(1);
  large_port.finish(large_owner, 1, -EALREADY);
  drain(large_owner, phase::delivery);

  check(!big_result.transfer, "cancel result substituted for the target");

  large_port.finish(large_owner, 0, 6);
  drain(large_owner, phase::delivery);

  check(outcome<transfer_result>(big_result.transfer).bytes == 6,
        "late stop replaced successful short-some result");

  drain(small_owner, phase::admission);

  check(small_port.prepared == 3, "turn failed to release shared device");
  small_port.submit(1);
  small_port.finish(small_owner, 2, 4);
  drain(small_owner, phase::delivery);

  large_owner.request_cleanup(large_file);

  small_owner.request_cleanup(small_file);

  drain(large_owner, phase::control);

  drain(small_owner, phase::control);

  large_port.submit(1);

  small_port.submit(1);

  large_port.finish(large_owner, 2, 0);

  small_port.finish(small_owner, 3, 0);
  check(large_owner.quiescent() && small_owner.quiescent(),
        "preexisting cleanup failed without a waiter");
}

void file_admission_under_small_backlog() {
  constexpr unsigned small_bytes = 4;

  constexpr unsigned active_small = 3;
  constexpr unsigned large_bytes = active_small * small_bytes;

  constexpr unsigned bypass_limit = 3;
  constexpr unsigned small_count =
      active_small + 2 + bypass_limit + active_small + 1;

  scripted_port port;

  device_group::account account;
  // Leave operation slots free: byte pressure makes the large read ineligible.
  device_group device{{active_small + 1, large_bytes}, port, account};
  native_service service{port, device, {.bypass_limit = bypass_limit}};

  native_resource small_file, large_file;
  check(service.attach(small_file, {52, descriptor_kind::ordinary},
                       positional_file{large_bytes}) &&
            service.attach(large_file, {53, descriptor_kind::ordinary},
                           positional_file{large_bytes}),
        "attach ordinary FILE admission fixtures");

  std::array<std::array<std::byte, small_bytes>, small_count> small_buffers{};

  std::array<observations, small_count> small_results{};

  std::array<std::optional<native_transfer>, small_count> small_reads{};

  std::array<std::byte, large_bytes> large_buffer{};

  observations large_result;
  native_transfer large_read{
      large_file,    mutable_buffer{large_buffer},          0, transfer_done,
      &large_result, {.traffic = traffic_class::background}};

  unsigned posted = 0;
  const auto post_small = [&] {
    check(posted < small_count, "small FILE script exhausted");
    auto &read = small_reads[posted].emplace(
        small_file, mutable_buffer{small_buffers[posted]},
        std::uint64_t{posted} * small_bytes, transfer_done,
        &small_results[posted]);

    check(service.post(read) == start_result::accepted, "post small FILE read");

    adopt(port);

    ++posted;
  };
  const auto finish_small = [&](unsigned sqe_index) {
    const auto &sqe = port.entries[sqe_index];

    const auto request = sqe.off / small_bytes;
    check(sqe.opcode == IORING_OP_READ && sqe.fd == 52 &&
              sqe.off % small_bytes == 0 && request < posted &&
              sqe.len == small_bytes && !(sqe.flags & IOSQE_FIXED_FILE),
          "small FILE SQE did not match a posted read");
    check(!small_results[request].transfer,
          "small FILE read already completed");

    port.finish(service, sqe_index, small_bytes);
    drain(service, phase::delivery);

    check(outcome<transfer_result>(small_results[request].transfer).bytes ==
              small_bytes,
          "small FILE read did not complete");
  };
  const auto check_usage = [&](unsigned operations, unsigned bytes) {
    const auto usage = account.usage();

    check(usage.operations == operations && usage.bytes == bytes,
          "FILE device operation/byte charges differ from active reads");
  };

  for (unsigned i = 0; i != active_small; ++i)
    post_small();

  drain(service, phase::admission);

  check(port.prepared == active_small, "small FILE reads did not fill bytes");
  port.submit(active_small);
  check_usage(active_small, large_bytes);

  check(service.post(large_read) == start_result::accepted,
        "post large FILE read");

  adopt(port);

  post_small();
  post_small();

  drain(service, phase::admission);

  check(port.prepared == active_small,
        "large FILE read bypassed byte pressure");
  check_usage(active_small, large_bytes);

  // Before the bypass bound, each release admits one small read. Post
  // another before every release so the ready backlog never runs dry.
  for (unsigned i = 0; i != bypass_limit; ++i) {
    post_small();

    finish_small(i);

    check_usage(active_small - 1, large_bytes - small_bytes);

    drain(service, phase::admission);

    check(port.prepared == active_small + i + 1,
          "small FILE replacement did not admit before the bypass bound");
    check_usage(active_small, large_bytes);

    port.submit(1);
  }

  constexpr unsigned admitted_small = active_small + bypass_limit;
  // The protected turn spans multiple releases. Younger reads could fit,
  // but must wait; the account must equal only the remaining finite work.
  for (unsigned remaining = active_small; remaining != 0; --remaining) {
    post_small();

    finish_small(admitted_small - remaining);

    check_usage(remaining - 1, (remaining - 1) * small_bytes);
    if (remaining > 1) {
      drain(service, phase::admission);

      check(port.prepared == admitted_small && !large_result.transfer,
            "FILE turn admitted work before the large read fit");

      check_usage(remaining - 1, (remaining - 1) * small_bytes);
    }
  }

  drain(service, phase::admission);

  const auto &large_sqe = port.entries[admitted_small];
  check(port.prepared == admitted_small + 1 &&
            large_sqe.opcode == IORING_OP_READ && large_sqe.fd == 53 &&
            large_sqe.len == large_bytes &&
            !(large_sqe.flags & IOSQE_FIXED_FILE),
        "large FILE read missed its full capacity-release opportunity");
  check_usage(1, large_bytes);

  port.submit(1);

  post_small();

  drain(service, phase::admission);

  check(port.prepared == admitted_small + 1,
        "small FILE read admitted while the large read held all bytes");
  port.finish(service, admitted_small, large_bytes);
  drain(service, phase::delivery);

  check(outcome<transfer_result>(large_result.transfer).bytes == large_bytes,
        "large FILE read did not complete");

  check_usage(0, 0);

  for (unsigned retired = admitted_small; retired < posted;) {
    const auto admitted = std::min(active_small, posted - retired);

    drain(service, phase::admission);

    check(port.prepared == retired + admitted + 1,
          "younger FILE backlog did not resume after the large read");
    check_usage(admitted, admitted * small_bytes);

    port.submit(admitted);
    for (unsigned remaining = admitted; remaining != 0; --remaining) {
      finish_small(retired + 1);
      ++retired;

      check_usage(remaining - 1, (remaining - 1) * small_bytes);
    }
  }

  service.request_cleanup(small_file);
  service.request_cleanup(large_file);
  drain(service, phase::control);

  check(port.prepared == posted + 3 &&
            port.entries[posted + 1].opcode == IORING_OP_CLOSE &&
            port.entries[posted + 2].opcode == IORING_OP_CLOSE,
        "FILE admission cleanup did not commit both closes");
  port.submit(2);
  port.finish(service, posted + 1, 0);
  port.finish(service, posted + 2, 0);

  check_usage(0, 0);

  check(service.quiescent(), "FILE admission left native obligations");

  std::puts("scripted ordinary FILE: sustained small backlog, protected large "
            "admission, and complete permit retirement passed");
}

void precommit_deadline_and_close_recovery() {
  scripted_port port;
  device_group device{{1, 4}, {&port}};
  native_service service{port, device};

  native_resource file;
  check(service.attach(file, {60, descriptor_kind::ordinary}), "attach file");

  std::array<std::byte, 5> payload{};

  observations timeout_result, impossible_result;
  native_transfer timeout{
      file,
      mutable_buffer{payload}.first(4),
      0,
      transfer_done,
      &timeout_result,
      {.deadline = sched_flow::io::uring::clock::time_point::min()}};
  native_transfer impossible{file, mutable_buffer{payload}, 0, transfer_done,
                             &impossible_result};
  check(service.post(timeout) == start_result::accepted &&
            service.post(impossible) == start_result::accepted,
        "could not post precommit validation probes");

  adopt(port);

  drain(service, phase::deadlines);
  drain(service, phase::control);
  drain(service, phase::admission);
  drain(service, phase::delivery);

  const auto timeout_error = outcome<io_error>(timeout_result.transfer);

  const auto impossible_error = outcome<io_error>(impossible_result.transfer);

  check(!port.prepared && timeout_error.stop == stop_reason::deadline &&
            timeout_error.effects == effect_state::none &&
            timeout_error.identity.native_id == 0 &&
            impossible_error.code == std::errc::value_too_large &&
            impossible_error.effects == effect_state::none,
        "precommit deadline or impossible fit incurred a native effect");

  std::optional<io_error> close_error;

  auto capture_error =
      +[](void *context, std::optional<io_error> error) noexcept {
        *static_cast<std::optional<io_error> *>(context) = error;
      };
  native_close release{file, capture_error, &close_error};
  check(service.reserve(release), "could not reserve recovery test close");
  service.start(release);
  drain(service, phase::control);

  port.submit(1);
  port.finish(service, 0, -ECANCELED);
  drain(service, phase::delivery);
  const auto recovery = service.take_recovery(file);
  check(close_error && close_error->operation == operation_kind::close &&
            close_error->code == std::errc::operation_canceled && recovery &&
            recovery->number == 60 &&
            recovery->kind == descriptor_kind::ordinary &&
            !service.take_recovery(file) && port.prepared == 1 &&
            service.quiescent(),
        "failed close was recorded as reclaimed, replayed or lost");
}

void durability_fences() {
  scripted_port port;
  device_group device{{2, 8}, {&port}};
  native_service service{port, device};

  native_resource file;
  check(
      service.attach(file, {62, descriptor_kind::ordinary}, positional_file{4}),
      "attach durability test file");
  auto enqueue = [&](native_transfer &op) {
    check(service.post(op) == start_result::accepted, "post durability work");

    adopt(port);
  };

  std::array<std::byte, 6> payload{};

  std::array<std::byte, 2> disjoint{};

  observations write, abandoned, shared, all, younger, read, orphan, closing;
  native_transfer exact{file,   const_buffer{payload}, 0, transfer_done,
                        &write, {.exact = true}};
  native_transfer data_fence{
      file, operation_kind::sync_data, transfer_done, &abandoned, {}};
  native_transfer data_peer{
      file, operation_kind::sync_data, transfer_done, &shared, {}};
  native_transfer all_fence{
      file, operation_kind::sync_all, transfer_done, &all, {}};
  native_transfer later_write{file,     const_buffer{payload}.first(1),
                              32,       transfer_done,
                              &younger, {.priority = 255}};
  native_transfer independent_read{file, mutable_buffer{disjoint}, 64,
                                   transfer_done, &read};

  std::optional<native_transfer> orphan_waiter;

  orphan_waiter.emplace(file, operation_kind::sync_all, transfer_done, &orphan,
                        transfer_options{});
  for (auto *op : {&exact, &data_fence, &data_peer, &all_fence, &later_write,
                   &independent_read, &*orphan_waiter})
    enqueue(*op);

  drain(service, phase::admission);

  check(
      port.prepared == 2 && port.entries[0].opcode == IORING_OP_WRITE &&
          port.entries[0].off == 0 && port.entries[1].opcode == IORING_OP_READ,
      "fence passed an accepted unsubmitted write or blocked a disjoint read");
  port.submit(2);
  port.finish(service, 1, 2);
  port.finish(service, 0, 2);
  drain(service, phase::admission);

  check(port.prepared == 3 && port.entries[2].opcode == IORING_OP_WRITE &&
            port.entries[2].off == 2 && port.entries[2].len == 4,
        "fence did not preserve the earlier write's suffix");
  port.submit(1);
  port.finish(service, 2, 4);
  drain(service, phase::delivery);

  check(outcome<transfer_result>(write.transfer).bytes == payload.size(),
        "fence lost confirmed write progress");

  drain(service, phase::admission);
  check(port.prepared == 4 && port.entries[3].opcode == IORING_OP_FSYNC &&
            port.entries[3].fsync_flags == IORING_FSYNC_DATASYNC,
        "data epoch submitted the wrong native operation");
  port.submit(1);

  service.stop(data_fence);
  drain(service, phase::control);
  drain(service, phase::delivery);
  drain(service, phase::admission);

  check(port.prepared == 4 && !shared.transfer && !younger.transfer,
        "canceling one waiter submitted a cancel or released its fence");

  const auto stopped_waiter = outcome<io_error>(abandoned.transfer);

  check(stopped_waiter.stop == stop_reason::requested &&
            stopped_waiter.code == std::errc::operation_canceled &&
            stopped_waiter.effects == effect_state::unknown &&
            stopped_waiter.identity.native_id == port.entries[3].user_data,
        "committed waiter stop lost synchronization identity or effects");
  port.finish(service, 3, 0);
  drain(service, phase::delivery);

  static_cast<void>(outcome<transfer_result>(shared.transfer));

  drain(service, phase::admission);

  check(port.prepared == 5 && port.entries[4].opcode == IORING_OP_FSYNC &&
            port.entries[4].fsync_flags == 0,
        "sync_all did not select full metadata synchronization");
  port.submit(1);
  port.finish(service, 4, -EIO);
  drain(service, phase::delivery);

  const auto error = outcome<io_error>(all.transfer);

  check(error.code == std::errc::io_error &&
            error.operation == operation_kind::sync_all &&
            error.confirmed_bytes == 0 &&
            error.effects == effect_state::unknown &&
            error.identity.native_id == port.entries[4].user_data,
        "native synchronization error lost epoch metadata");

  drain(service, phase::admission);

  check(port.prepared == 6 && port.entries[5].opcode == IORING_OP_WRITE &&
            port.entries[5].off == 32,
        "failed native synchronization did not release younger writes");
  port.submit(1);
  port.finish(service, 5, 1);
  drain(service, phase::delivery);
  drain(service, phase::admission);

  check(port.prepared == 7 && port.entries[6].opcode == IORING_OP_FSYNC,
        "same-mode fences merged across a write or sync failure became sticky");
  port.submit(1);

  service.stop(*orphan_waiter);
  drain(service, phase::control);
  drain(service, phase::delivery);

  check(outcome<io_error>(orphan.transfer).stop == stop_reason::requested,
        "last committed waiter did not detach");

  orphan_waiter.reset();

  native_transfer uncommitted{
      file, operation_kind::sync_data, transfer_done, &closing, {}};
  enqueue(uncommitted);

  service.request_cleanup(file);
  drain(service, phase::control);

  check(port.prepared == 7, "close passed a submitted orphaned epoch");
  port.finish(service, 6, 0);
  drain(service, phase::admission);
  drain(service, phase::delivery);

  check(outcome<io_error>(closing.transfer).stop == stop_reason::shutdown &&
            port.prepared == 7,
        "close did not retire an uncommitted fence without a native request");

  drain(service, phase::control);

  check(port.prepared == 8 && port.entries[7].opcode == IORING_OP_CLOSE,
        "close did not resume after orphaned epoch retirement");
  port.submit(1);
  port.finish(service, 7, 0);
  check(service.quiescent(), "durability test left native obligations");
}

void sticky_write_failure() {
  scripted_port port;
  device_group device{{2, 8}, {&port}};
  native_service service{port, device};

  native_resource file;
  check(
      service.attach(file, {63, descriptor_kind::ordinary}, positional_file{4}),
      "attach sticky failure test file");
  auto enqueue = [&](native_transfer &op) {
    check(service.post(op) == start_result::accepted, "post sticky test work");

    adopt(port);
  };

  const std::array<std::byte, 6> payload{};

  observations write, pending_sync, later_sync, younger;
  native_transfer fence{
      file, operation_kind::sync_data, transfer_done, &pending_sync, {}};
  native_transfer after{file, const_buffer{payload}.first(1), 32, transfer_done,
                        &younger};
  {
    native_transfer exact{file,   const_buffer{payload}, 0, transfer_done,
                          &write, {.exact = true}};
    enqueue(exact);
    enqueue(fence);
    enqueue(after);

    drain(service, phase::admission);

    port.submit(1);
    port.finish(service, 0, 4);
    drain(service, phase::admission);

    port.submit(1);
    port.finish(service, 1, -ENOSPC);
    drain(service, phase::delivery);
  }
  drain(service, phase::admission);
  drain(service, phase::delivery);

  const auto &failure = outcome<io_error>(write.transfer);

  const auto same_failure = [&](std::optional<transfer_outcome> const &value) {
    const auto &saved = outcome<io_error>(value);

    return saved.code == std::errc::no_space_on_device &&
           saved.operation == operation_kind::write &&
           saved.confirmed_bytes == 4 &&
           saved.effects == effect_state::unknown &&
           saved.identity == failure.identity && saved.stop == failure.stop;
  };
  check(
      port.prepared == 3 && port.entries[2].opcode == IORING_OP_WRITE &&
          port.entries[2].off == 32 && same_failure(pending_sync.transfer),
      "covered failure waited for a nonexistent CQE or lost write attribution");
  port.submit(1);
  port.finish(service, 2, 1);
  drain(service, phase::delivery);

  native_transfer later{
      file, operation_kind::sync_all, transfer_done, &later_sync, {}};
  enqueue(later);

  drain(service, phase::admission);
  drain(service, phase::delivery);

  check(port.prepared == 3 && same_failure(later_sync.transfer),
        "sticky failure did not survive write destruction and subsequent "
        "success");

  service.request_cleanup(file);
  drain(service, phase::control);

  port.submit(1);
  port.finish(service, 3, 0);
  check(service.quiescent(), "sticky failure test left native obligations");
}
struct registration_script {
  __u64 live_file{};
  __u64 retired_file{};
  __u64 live_buffer{};
  __u64 retired_buffer{};
  int insertion_error{};
  int removal_error{};
  int buffer_error{};
  int unregister_error{};
  bool cloned{};
};
std::array<registration_script, 2> registrations;
int clone_error{};

void fixed_generations_and_retirement() {
  using namespace sched_flow::memory;
  auto owned_file = [] {
    char path[] = "./sched-flow-retirement-XXXXXX";
    const int fd = ::mkostemp(path, O_CLOEXEC);
    check(fd >= 0 && ::unlink(path) == 0, "could not own temporary descriptor");

    auto close = [](std::FILE *file) { std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(close)> file{::fdopen(fd, "r+"), close};
    check(file != nullptr, "could not create process-owned fixture");

    return file;
  };
  const auto ordinary = owned_file();
  const auto replacement = owned_file();

  const int ordinary_fd = ::fileno(ordinary.get());

  const int replacement_fd = ::fileno(replacement.get());

  root_account root;
  unit_slot first{root}, second{root};

  scheduler_resource backing;
  std::vector<std::byte, allocator<std::byte>> bytes(
      8, std::byte{0x5a}, allocator<std::byte>{backing});
  check(backing.fixed_available() &&
            backing.origin(bytes.data()) == allocation_origin::slab,
        "fixed registration fixture did not use slab backing");

  std::array<std::byte, 8> other{};
  const std::array requests{reserve_request{&first, bytes, 8},
                            reserve_request{&second, other, 8}};

  std::array<reservation, 2> reserved;
  check(root.configure(16, 1, 2).has_value() &&
            root.try_reserve(requests, reserved).has_value(),
        "could not allocate fixed registration fixtures");
  auto access = reserved[0].materialize();
  auto other_access = reserved[1].materialize();

  auto region = access.slice(2, 4, access_mode::read_write);
  auto slice = access.slice(3, 2, access_mode::read_only);
  check(region && slice, "fixture slices unavailable");

  io_uring ring_a{}, ring_b{};

  ring_b.ring_fd = 1;

  const fixed_config config{.files = 1, .buffers = 1};
  registration_table primary{ring_a, config}, foreign{ring_b, config};
  check(primary.initialize() == 0 && foreign.initialize() == 0,
        "script table initialization failed");

  scripted_port port;

  port.fixed = &primary;

  device_group device{{2, 16}, {&port}};
  native_service service{port, device};

  native_resource file, next;
  check(service.attach(file, {ordinary_fd, descriptor_kind::ordinary}) &&
            service.attach(next, {replacement_fd, descriptor_kind::ordinary}),
        "attach fixed registration fixtures");
  const auto file_key = primary.register_file(0, file);
  const auto buffer_key = primary.register_buffer(0, *region);
  const auto other_key = foreign.register_buffer(0, *region);
  check(file_key && buffer_key && other_key && *buffer_key != *other_key &&
            !foreign.remove_file(*file_key) &&
            !foreign.update_buffer(*buffer_key, *region) &&
            !foreign.register_file(0, next),
        "a registration crossed its ring");

  auto &script = registrations[0];
  script.buffer_error = -ENOMEM;
  const auto failed_buffer = primary.update_buffer(*buffer_key, other_access);
  check(!failed_buffer && failed_buffer.error() == std::errc::not_enough_memory,
        "failed buffer update changed the reported result");

  observations first_result, read_only_result;
  native_transfer read_only{
      file, *buffer_key,   *slice,           operation_kind::read,
      0,    transfer_done, &read_only_result};
  native_transfer write{
      file, *buffer_key,   std::move(*slice), operation_kind::write,
      0,    transfer_done, &first_result};
  check(service.post(read_only) == start_result::accepted &&
            service.post(write) == start_result::accepted,
        "fixed operations not accepted");

  adopt(port);

  drain(service, phase::admission);
  drain(service, phase::delivery);
  check(outcome<io_error>(read_only_result.transfer).code ==
                std::errc::permission_denied &&
            port.prepared == 1 &&
            port.entries[0].opcode == IORING_OP_WRITE_FIXED &&
            port.entries[0].buf_index == 0 &&
            port.entries[0].fd == ordinary_fd && port.entries[0].len == 2 &&
            port.entries[0].addr ==
                reinterpret_cast<std::uintptr_t>(bytes.data() + 3) &&
            !(port.entries[0].flags & IOSQE_FIXED_FILE),
        "fixed transfer used the wrong bounds, access mode or SQE");
  port.submit(1);

  service.stop(write);
  drain(service, phase::control);

  port.submit(1);
  port.finish(service, 0, 2);
  drain(service, phase::delivery);

  check(!first_result.transfer && !first.idle() &&
            std::all_of(
                bytes.begin(), bytes.end(),
                [](std::byte value) { return value == std::byte{0x5a}; }) &&
            !primary.remove_buffer(*buffer_key) &&
            !primary.update_file(*file_key, next),
        "target alone allowed registration or transfer retirement");
  port.finish(service, 1, -ENOENT);
  drain(service, phase::delivery);

  check(outcome<transfer_result>(first_result.transfer).bytes == 2,
        "valid fixed write lost to postcommit stop");

  const auto updated = primary.update_buffer(*buffer_key, other_access);
  check(updated && !primary.remove_buffer(*buffer_key) &&
            !primary.remove_buffer(*updated),
        "stale or overlapping buffer update accepted");

  region->reset();

  access.reset();

  check(foreign.remove_buffer(*other_key).has_value(),
        "foreign table lost independent registration");
  foreign.complete(std::exchange(registrations[1].retired_buffer, 0), 0, 0);

  check(
      !first.idle() &&
          backing.origin(bytes.data()) == allocation_origin::slab &&
          std::all_of(bytes.begin(), bytes.end(),
                      [](std::byte value) { return value == std::byte{0x5a}; }),
      "old backing released before its own tag");

  primary.complete(std::exchange(script.retired_buffer, 0), 0, 0);

  check(first.idle(), "tag did not release old registration backing");

  script.insertion_error = -EBADF;
  const auto failed_file = primary.update_file(*file_key, next);
  check(!failed_file && failed_file.error() == std::errc::bad_file_descriptor &&
            !primary.remove_file(*file_key) && !primary.register_file(0, next),
        "failed replacement reused a retiring fixed-file slot");

  service.request_cleanup(file);
  drain(service, phase::control);

  check(port.prepared == 2, "numeric close passed an outstanding fixed tag");

  primary.complete(std::exchange(script.retired_file, 0), 0, 0);
  const auto next_key = primary.register_file(0, next);
  check(next_key && *next_key != *file_key, "slot did not advance generation");

  observations ordinary_read;
  native_transfer using_slot{next, mutable_buffer{other}.first(2), 0,
                             transfer_done, &ordinary_read};
  check(service.post(using_slot) == start_result::accepted,
        "fixed file request rejected");

  adopt(port);

  drain(service, phase::admission);
  check(port.prepared == 3 && port.entries[2].opcode == IORING_OP_READ &&
            port.entries[2].fd == 0 &&
            (port.entries[2].flags & IOSQE_FIXED_FILE),
        "fixed-file SQE did not use ring-local index");
  port.submit(1);
  port.finish(service, 2, 2);
  drain(service, phase::delivery);

  std::optional<io_error> failed_close;

  const auto capture_error =
      +[](void *context, std::optional<io_error> error) noexcept {
        *static_cast<std::optional<io_error> *>(context) = error;
      };
  native_close release{next, capture_error, &failed_close};
  check(service.reserve(release), "could not reserve fixed close");
  script.removal_error = -ENOMEM;
  service.start(release);
  drain(service, phase::control);
  check(port.prepared == 5 && port.entries[3].fd == ordinary_fd &&
            port.entries[4].fd == replacement_fd &&
            port.entries[4].opcode == IORING_OP_CLOSE &&
            !(port.entries[4].flags & IOSQE_FIXED_FILE),
        "fixed cleanup closed an index as a descriptor");
  port.submit(2);
  port.finish(service, 3, 0);
  port.finish(service, 4, 0);
  drain(service, phase::delivery);
  check(service.quiescent() && failed_close &&
            failed_close->code == std::errc::not_enough_memory &&
            !primary.remove_file(*next_key),
        "failed fixed close reported reclamation or permitted stale reuse");

  other_access.reset();

  primary.seal();

  foreign.seal();
  script.buffer_error = -EINTR;
  check(primary.shutdown() == registration_shutdown::draining &&
            !script.retired_buffer && !second.idle(),
        "interrupted shutdown lost or altered the buffer registration");
  check(primary.shutdown() == registration_shutdown::draining && !second.idle(),
        "shutdown released backing without a release tag");
  primary.complete(std::exchange(script.retired_buffer, 0), 0, 0);
  check(second.idle() && primary.shutdown() == registration_shutdown::draining,
        "shutdown did not retain the quarantined file");
  primary.complete(std::exchange(script.retired_file, 0), 0, 0);
  check(primary.shutdown() == registration_shutdown::complete &&
            foreign.shutdown() == registration_shutdown::complete,
        "fixed tables failed to close after all registration tags");

  std::puts("scripted FIXED retirement: ring isolation, delayed tags and "
            "cancel, failed updates, and teardown retry passed");
}

void clone_access_retirement(registration_table &source, fixed_buffer original,
                             registration_table &destination,
                             fixed_buffer copied,
                             sched_flow::memory::buffer_lease const &lease) {
  const auto close = [](std::FILE *file) { std::fclose(file); };
  std::unique_ptr<std::FILE, decltype(close)> fixture{std::tmpfile(), close};
  check(fixture != nullptr, "could not create access-retirement fixture");
  const native_descriptor fd{::fileno(fixture.get()),
                             descriptor_kind::ordinary};

  scripted_port first, second;

  first.fixed = &source;
  second.fixed = &destination;

  device_group first_device{{2, 32}, {&first}};

  device_group second_device{{2, 32}, {&second}};

  native_service first_service{first, first_device};

  native_service second_service{second, second_device};

  native_resource first_file, second_file;
  check(first_service.attach(first_file, fd) &&
            second_service.attach(second_file, fd),
        "could not attach access-retirement fixtures");

  observations active, accepted, rejected, retry;
  native_transfer writer{
      first_file, original,      lease,  operation_kind::read,
      0,          transfer_done, &active};

  native_transfer before_commit{
      second_file, copied,        lease,    operation_kind::read,
      0,           transfer_done, &accepted};
  native_transfer while_canceling{
      second_file, copied,        lease,    operation_kind::read,
      0,           transfer_done, &rejected};
  native_transfer after_cancel{
      second_file, copied,        lease, operation_kind::read,
      0,           transfer_done, &retry};

  const auto enqueue = [](native_service &service, scripted_port &port,
                          native_transfer &op) {
    check(service.post(op) == start_result::accepted, "could not post access");

    adopt(port);
  };
  enqueue(first_service, first, writer);

  first.refuse_commit = true;

  check(!first_service.service_one(phase::admission) && !first.prepared,
        "could not model an unavailable SQ slot");

  enqueue(second_service, second, before_commit);
  drain(second_service, phase::admission);

  check(second.prepared == 1, "failed commitment leaked an access claim");
  second.submit(1);
  second.finish(second_service, 0, 0);
  drain(second_service, phase::delivery);

  static_cast<void>(outcome<transfer_result>(accepted.transfer));

  drain(first_service, phase::admission);

  check(first.prepared == 1, "source could not acquire after retry");
  first.submit(1);

  first_service.stop(writer);
  first_service.request_cleanup(first_file);
  drain(first_service, phase::control);

  check(first.prepared == 2 &&
            first.entries[1].opcode == IORING_OP_ASYNC_CANCEL,
        "fixed cancel was not independently committed");
  first.submit(1);
  first.finish(first_service, 0, -ECANCELED);
  drain(first_service, phase::delivery);
  drain(first_service, phase::control);

  enqueue(second_service, second, while_canceling);
  drain(second_service, phase::admission);
  drain(second_service, phase::delivery);

  check(!active.transfer && first.prepared == 2 && second.prepared == 1 &&
            outcome<io_error>(rejected.transfer).code ==
                std::errc::device_or_resource_busy,
        "target CQE released access before cancel CQE and delivery");
  first.finish(first_service, 1, -ENOENT);
  drain(first_service, phase::delivery);

  check(outcome<io_error>(active.transfer).stop == stop_reason::requested,
        "cancel did not settle the earlier operation");

  enqueue(second_service, second, after_cancel);
  drain(second_service, phase::admission);

  check(second.prepared == 2, "cancellation delivery did not release access");
  second.submit(1);
  second.finish(second_service, 1, 0);
  drain(second_service, phase::delivery);

  static_cast<void>(outcome<transfer_result>(retry.transfer));

  second_service.request_cleanup(second_file);

  drain(first_service, phase::control);

  drain(second_service, phase::control);

  first.submit(1);

  second.submit(1);

  first.finish(first_service, 2, 0);

  second.finish(second_service, 2, 0);
  check(first_service.quiescent() && second_service.quiescent(),
        "modeled accesses left outstanding close obligations");

  std::puts(
      "scripted CLONE access: failed SQ commitment and cancel retirement");
}

void clone_failure_and_delayed_release() {
  using namespace sched_flow::memory;

  root_account root;
  unit_slot slot{root};

  std::array<std::byte, 8> bytes{};
  const std::array requests{reserve_request{&slot, bytes, bytes.size()}};

  std::array<reservation, 1> reserved;
  check(root.configure(8, 1, 1) && root.try_reserve(requests, reserved),
        "could not allocate model clone fixture");
  auto lease = reserved[0].materialize();

  io_uring ring_a{}, ring_b{};

  ring_b.ring_fd = 1;

  const fixed_config config{.buffers = 1};
  registration_table source{ring_a, config}, destination{ring_b, config};
  check(source.initialize() == 0 && destination.initialize(true) == 0,
        "model clone table initialization failed");
  const auto original = source.register_buffer(0, lease);
  check(original.has_value(), "model clone source registration failed");

  for (const int error : {EOPNOTSUPP, ENOMEM}) {
    clone_error = -error;
    check(destination.clone_buffers_from(source) == error &&
              !destination.cloned_buffer(0) && !registrations[1].cloned,
          "failed native clone published a table or token");
  }
  check(destination.clone_buffers_from(source) == 0, "could not retry clone");
  const auto copied = destination.cloned_buffer(0);
  check(copied && *copied != *original, "retry published no local generation");
  clone_access_retirement(source, *original, destination, *copied, lease);
  lease.reset();

  check(source.remove_buffer(*original).has_value() &&
            source.shutdown() == registration_shutdown::draining,
        "source did not wait for delayed release tag");
  registrations[1].unregister_error = -EINTR;
  check(destination.shutdown() == registration_shutdown::draining &&
            registrations[1].cloned && !slot.idle(),
        "interrupted clone unregistration released a live table");
  check(destination.shutdown() == registration_shutdown::complete &&
            !registrations[1].cloned && !slot.idle(),
        "destination release discharged a source tag obligation");
  source.complete(std::exchange(registrations[0].retired_buffer, 0), 0, 0);
  check(source.shutdown() == registration_shutdown::complete && slot.idle(),
        "source tag and clone unregistration did not jointly release backing");

  std::puts(
      "scripted CLONE: injected ENOMEM/EOPNOTSUPP and EINTR, delayed tag");
}
} // namespace

// Link wraps model registration syscalls and delay the old-resource CQEs.
// The native transfer and cancellation path is exercised by scripted_port.
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_register_files_sparse(io_uring *, unsigned count) noexcept {
  return count == 1 ? 0 : -EINVAL;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_register_buffers_sparse(io_uring *, unsigned count) noexcept {
  return count == 1 ? 0 : -EINVAL;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_register_files_update_tag(io_uring *ring, unsigned index,
                                          const int *fds, const __u64 *tags,
                                          unsigned count) noexcept {
  check(index == 0 && count == 1, "invalid file update range");

  auto &state = registrations[static_cast<std::size_t>(ring->ring_fd)];

  if (*fds == -1) {
    if (state.removal_error)
      return std::exchange(state.removal_error, 0);

    check(state.live_file && !state.retired_file && !tags,
          "invalid file removal");
    state.retired_file = std::exchange(state.live_file, 0);
  } else {
    if (state.insertion_error)
      return std::exchange(state.insertion_error, 0);

    check(*fds >= 0 && tags && *tags && !state.live_file,
          "file insertion wrote an occupied slot");
    state.live_file = *tags;
  }

  return 1;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_register_buffers_update_tag(io_uring *ring, unsigned index,
                                            const iovec *iov, const __u64 *tags,
                                            unsigned count) noexcept {
  check(index == 0 && count == 1 && tags && bool(iov->iov_base) == bool(*tags),
        "invalid buffer update range");

  auto &state = registrations[static_cast<std::size_t>(ring->ring_fd)];

  if (state.buffer_error)
    return std::exchange(state.buffer_error, 0);

  check(!state.retired_buffer, "buffer replaced before old release CQE");
  state.retired_buffer = std::exchange(state.live_buffer, *tags);

  return 1;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_unregister_files(io_uring *ring) noexcept {
  const auto &state = registrations[static_cast<std::size_t>(ring->ring_fd)];
  return state.live_file || state.retired_file ? -EBUSY : 0;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_unregister_buffers(io_uring *ring) noexcept {
  auto &state = registrations[static_cast<std::size_t>(ring->ring_fd)];

  if (state.unregister_error)
    return std::exchange(state.unregister_error, 0);
  if (state.live_buffer || state.retired_buffer)
    return -EBUSY;
  state.cloned = false;

  return 0;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_clone_buffers(io_uring *dst, io_uring *src) noexcept {
  check(dst->ring_fd == 1 && src->ring_fd == 0 &&
            registrations[0].live_buffer && !registrations[1].live_buffer &&
            !registrations[1].cloned,
        "clone did not use an empty destination and live source");

  if (clone_error)
    return std::exchange(clone_error, 0);

  registrations[1].cloned = true;

  return 0;
}

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view{argv[1]} == "file-admission") {
    shared_device_turn();

    file_admission_under_small_backlog();

    return 0;
  }

  callback_acknowledgement_uses_only_the_port();

  retirement_and_exhaustion();

  shared_device_turn();

  precommit_deadline_and_close_recovery();

  durability_fences();

  sticky_write_failure();

  fixed_generations_and_retirement();

  clone_failure_and_delayed_release();
}

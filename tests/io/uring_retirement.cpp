#include "native.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>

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
  bool post(command &record) noexcept override {
    if (!commands.reserve())
      return false;
    commands.publish(record);
    return true;
  }

  std::optional<std::uint64_t> commit(io_uring_sqe const &sqe,
                                      bool) noexcept override {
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
  mailbox commands{2};
  submission_progress progress;
  unsigned prepared = 0;
  unsigned submitted = 0;
  unsigned wakes = 0;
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
} // namespace

int main() {
  callback_acknowledgement_uses_only_the_port();
  retirement_and_exhaustion();
  shared_device_turn();
  precommit_deadline_and_close_recovery();
  durability_fences();
  sticky_write_failure();
}

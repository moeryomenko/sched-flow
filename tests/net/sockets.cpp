#include "sockets.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <thread>

namespace {
std::atomic<bool> hold_next_metadata{};
std::atomic<bool> release_metadata{};
std::atomic<int> held_descriptor{-1};
std::atomic<int> tracked_close{-1};
std::atomic<unsigned> close_calls{};
std::thread::id owner_thread;
std::array<std::uint64_t, 3> zero_copy_ids{};
unsigned zero_copy_submissions{};
unsigned zero_copy_results{};
unsigned promised_notifications{};
unsigned zero_copy_notifications{};
} // namespace

// GNU-compatible linker wrappers require these exact names.
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_getsockname(int, sockaddr *, socklen_t *) noexcept;

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_getsockname(int fd, sockaddr *address, socklen_t *size) noexcept {
  if (hold_next_metadata.exchange(false, std::memory_order_acq_rel)) {
    if (std::this_thread::get_id() == owner_thread) {
      std::fputs("metadata syscall ran on the I/O owner\n", stderr);
      std::abort();
    }
    held_descriptor.store(fd, std::memory_order_release);

    release_metadata.wait(false, std::memory_order_acquire);
  }
  return __real_getsockname(fd, address, size);
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_close(int) noexcept;

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_close(int fd) noexcept {
  if (fd == tracked_close.load(std::memory_order_relaxed))
    close_calls.fetch_add(1, std::memory_order_relaxed);

  return __real_close(fd);
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *);

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) {
  auto const &sq = ring->sq;

  for (auto index = sq.sqe_head; index != sq.sqe_tail; ++index) {
    const auto &sqe = sq.sqes[index & sq.ring_mask];

    if (sqe.opcode == IORING_OP_SEND_ZC) {
      if (zero_copy_submissions == zero_copy_ids.size())
        std::abort();

      zero_copy_ids[zero_copy_submissions++] = sqe.user_data;
    }
  }

  return __real_io_uring_submit(ring);
}

extern "C" unsigned
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_peek_batch_cqe(io_uring *, io_uring_cqe **, unsigned);

extern "C" unsigned
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_peek_batch_cqe(io_uring *ring, io_uring_cqe **entries,
                               unsigned count) {
  const auto found = __real_io_uring_peek_batch_cqe(ring, entries, count);
  for (auto *entry : std::span{entries, found}) {
    if (entry->user_data == 0 ||
        std::ranges::find(zero_copy_ids, entry->user_data) ==
            zero_copy_ids.end())
      continue;
    if (entry->flags & IORING_CQE_F_NOTIF) {
      ++zero_copy_notifications;
    } else {
      ++zero_copy_results;
      if (entry->flags & IORING_CQE_F_MORE)
        ++promised_notifications;
    }
  }
  return found;
}

namespace {
using namespace sched_flow;
using namespace sched_flow::net;
using namespace sched_flow::net::linux_native;
using namespace std::chrono_literals;

constexpr auto loopback = ipv4_address{{127, 0, 0, 1}};

void check(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

void complete(void *context, outcome value) noexcept {
  auto &slot = *static_cast<std::optional<outcome> *>(context);

  check(!slot, "duplicate completion");

  slot = std::move(value);
}

template <class T> auto result_of(std::optional<outcome> &value) -> T & {
  if (value) {
    if (auto *result = std::get_if<T>(&*value))
      return *result;
    if (const auto *error = std::get_if<io::io_error>(&*value))
      std::fprintf(stderr, "unexpected op=%d error=%d confirmed=%lu\n",
                   static_cast<int>(error->operation), error->code.value(),
                   static_cast<unsigned long>(error->confirmed_bytes));
  }
  check(false, "unexpected socket outcome");

  std::abort();
}

struct fixture {
  struct work final : io::uring::owner_work {
    bool service_one(io::uring::phase) noexcept override { return false; }
    bool pending() noexcept override { return true; }
    auto deadline() noexcept
        -> std::optional<io::uring::clock::time_point> override {
      return limit;
    }
    io::uring::clock::time_point limit{};
  };

  explicit fixture(io::uring::ring_config config = {}) : ring(config) {}

  io::uring::ring_owner ring;
  socket_service service{ring,
                         {.operations = 12,
                          .lane_depth = 3,
                          .stream_segment_bytes = 4,
                          .datagram_bytes = 65535,
                          .native_requests = 3}};

  ~fixture() {
    for (auto result = ring.try_close();
         result != io::uring::close_result::closed; result = ring.try_close())
      check(result == io::uring::close_result::native_pending,
            "ring teardown retained an obligation");
  }

  void drive(auto done) {
    const auto until = io::uring::clock::now() + 2s;
    while (!done() && io::uring::clock::now() < until)
      turn(until);

    check(done(), "socket operation did not settle");
  }

  void turn(io::uring::clock::time_point limit = io::uring::clock::now()) {
    work external;

    external.limit = limit;

    static_cast<void>(ring.run_one(external));
  }

  auto post(operation op, std::optional<outcome> &result)
      -> io::request_identity {
    auto posted = service.post(std::move(op), complete, &result);
    check(posted.has_value(), "socket operation was not accepted");

    return *posted;
  }

  template <class T> auto run(operation op) -> T {
    std::optional<outcome> result;
    post(std::move(op), result);
    drive([&] { return result.has_value(); });
    return std::move(result_of<T>(result));
  }

  void close_socket(socket_handle const &socket) {
    std::optional<outcome> result;
    close_waiter waiter{socket, complete, &result};
    waiter.start();

    drive([&] { return result.has_value(); });
    result_of<std::monostate>(result);
  }
};

void bundle_cq_budget(io::uring::baseline_pin pin) {
  {
    // Two wake completions plus two for each of the three active targets.
    // Fit the ordinary path exactly, leaving no send continuation reserve.
    fixture f{{.entries = 8, .commands = 128, .budgets = {}, .cq_entries = 8}};

    const auto ordinary_only = f.ring.start_development_probe(false, true);
    check(ordinary_only && !ordinary_only->bundles,
          "bundle selected without reserving continuation CQ credits");
  }
  {
    fixture f{{.entries = 8, .commands = 128, .budgets = {}, .cq_entries = 16}};

    const auto funded = f.ring.start_development_probe(false, true);
    check(funded && funded->bundles,
          "named host rejected a ring with enough bundle completion credits");
  }
  {
    fixture f;

    const auto incompatible = f.ring.start_development_probe(true, true);
    check(incompatible && !incompatible->bundles,
          "bundle selected together with SEND_ZC");
  }
  {
    fixture f{
        {.entries = 8, .commands = 128, .budgets = {}, .cq_entries = 512}};

    const auto ordinary_only = f.ring.start(pin, true);
    check(ordinary_only && !ordinary_only->bundles,
          "segmented bundle exceeded the available CQ credits");
  }
  {
    fixture f{
        {.entries = 8, .commands = 128, .budgets = {}, .cq_entries = 1024}};

    const auto funded = f.ring.start(pin, true);
    check(funded && funded->bundles && f.ring.send_bundle_capacity() == 512,
          "named host did not fund a bounded segmented bundle");
  }
}

void tcp_ordering_and_half_close(fixture &f, bool prefer_zero_copy = false) {
  auto listener = f.run<socket_handle>(listen({loopback, 0}, 4));
  auto server = f.run<endpoint>(local_endpoint(listener));
  auto client = f.run<socket_handle>(make_tcp_socket(address_family::ipv4));

  std::optional<outcome> accepted;
  f.post(accept(listener), accepted);
  f.run<std::monostate>(connect(client, server));
  f.drive([&] { return accepted.has_value(); });
  auto peer = std::move(result_of<accepted_socket>(accepted));

  check(peer.peer == f.run<endpoint>(local_endpoint(client)),
        "accepted peer metadata differed from the client endpoint");
  f.close_socket(listener);

  const std::array first{std::byte{1}, std::byte{2}, std::byte{3},
                         std::byte{4}, std::byte{5}, std::byte{6}};

  const std::array next{std::byte{7}, std::byte{8}};

  std::array<std::byte, 8> bytes{};

  std::optional<outcome> sent, second, shut, received;
  f.post(send_all(client, first, {}, prefer_zero_copy), sent);
  f.post(send_some(client, next), second);
  f.post(shutdown_send(client), shut);
  const auto late = f.service.post(send_some(client, next), complete, &sent);
  check(!late && late.error().code == std::errc::broken_pipe,
        "pending shutdown allowed a later useful send");

  f.post(receive_exactly(peer.socket, bytes), received);
  f.drive([&] { return sent && second && shut && received; });
  result_of<std::monostate>(shut);

  check(result_of<io::transfer_result>(sent).bytes == first.size() &&
            result_of<io::transfer_result>(second).bytes == next.size() &&
            result_of<io::transfer_result>(received).bytes == bytes.size() &&
            std::ranges::equal(first, std::span{bytes}.first<6>()) &&
            std::ranges::equal(next, std::span{bytes}.last<2>()),
        "a suffix was replayed, interleaved or overtaken by shutdown");
  auto end = f.run<io::transfer_result>(receive_some(peer.socket, bytes));

  check(end.bytes == 0 && end.end == io::end_condition::end_of_stream,
        "peer did not observe TCP EOF after ordered shutdown");

  check(f.run<io::transfer_result>(send_some(peer.socket, next)).bytes ==
            next.size(),
        "peer could not send back after TCP half-close");
  auto short_read = f.run<io::transfer_result>(receive_some(client, bytes));
  check(short_read.bytes == next.size() &&
            short_read.end == io::end_condition::none &&
            std::ranges::equal(next, std::span{bytes}.first<2>()),
        "positive short receive inferred EOF or lost bytes");
  check(f.run<io::transfer_result>(send_some(peer.socket, next)).bytes ==
            next.size(),
        "short exact-read test could not write a prefix");
  f.run<std::monostate>(shutdown_send(peer.socket));
  auto incomplete = f.run<io::io_error>(receive_exactly(client, bytes));

  check(incomplete.code == io::make_error_code(io::file_errc::unexpected_eof) &&
            incomplete.confirmed_bytes == next.size() &&
            incomplete.effects == io::effect_state::confirmed_prefix,
        "receive_exactly dropped the prefix or succeeded on EOF");
}

void tcp_owned_zero_copy(fixture &f) {
  auto listener = f.run<socket_handle>(listen({loopback, 0}, 4));
  auto server = f.run<endpoint>(local_endpoint(listener));
  auto client = f.run<socket_handle>(make_tcp_socket(address_family::ipv4));

  std::optional<outcome> accepted;
  f.post(accept(listener), accepted);
  f.run<std::monostate>(connect(client, server));
  f.drive([&] { return accepted.has_value(); });
  auto peer = std::move(result_of<accepted_socket>(accepted));

  f.close_socket(listener);

  memory::root_account account;
  account.configure(64, 64, 1).value();
  memory::unit_slot slot{account};

  alignas(64) std::array<std::byte, 64> backing{std::byte{0x42}};
  const std::array request{memory::reserve_request{&slot, backing, 1, 64}};

  std::array<memory::reservation, 1> reservation;
  account.try_reserve(request, reservation).value();
  auto writable = reservation[0].materialize();
  auto lease = memory::const_buffer_lease::slice(writable, 0, 1).value();
  writable.reset();

  std::array<std::byte, 1> bytes{};

  std::optional<outcome> sent, received;
  f.post(send_owned(client, std::move(lease), {}, true), sent);

  check(!slot.idle(), "queued TCP send released its payload lease");

  f.post(receive_exactly(peer.socket, bytes), received);
  f.drive([&] { return sent && received; });
  check(result_of<io::transfer_result>(sent).bytes == 1 && slot.idle() &&
            bytes[0] == std::byte{0x42},
        "TCP owned send lost bytes or retained its lease beyond completion");

  f.close_socket(client);
  f.close_socket(peer.socket);
}

void failed_connect(fixture &f) {
  auto bound = f.run<socket_handle>(make_tcp_socket(address_family::ipv4));
  f.run<std::monostate>(bind(bound, {loopback, 0}));
  auto socket = f.run<socket_handle>(make_tcp_socket(address_family::ipv4));
  const auto target = f.run<endpoint>(local_endpoint(bound));
  const auto error = f.run<io::io_error>(connect(socket, target));

  check(error.code == std::errc::connection_refused,
        "connect did not preserve the refusal");

  std::optional<outcome> ignored;
  check(!f.service.post(connect(socket, target), complete, &ignored),
        "failed socket was reused for connect");
}

void datagrams(fixture &f) {
  auto sender = f.run<socket_handle>(make_udp_socket(address_family::ipv4));
  auto receiver = f.run<socket_handle>(make_udp_socket(address_family::ipv4));
  f.run<std::monostate>(bind(receiver, {loopback, 0}));
  const auto destination = f.run<endpoint>(local_endpoint(receiver));

  std::array<std::byte, 2> bytes{};

  check(f.run<io::transfer_result>(send_to(sender, {}, destination)).bytes == 0,
        "empty UDP datagram did not send");
  const auto source = f.run<endpoint>(local_endpoint(sender));
  auto empty = f.run<datagram_result>(receive_from(receiver, {}));

  check(empty.copied_bytes == 0 && empty.original_bytes == 0 &&
            !empty.truncated && empty.peer.port() == source.port() &&
            empty.peer.ipv4() && *empty.peer.ipv4() == loopback,
        "empty message was not delivered with peer metadata");

  const std::array data{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4},
                        std::byte{5}};
  check(f.run<io::transfer_result>(send_to(sender, data, destination)).bytes ==
            data.size(),
        "UDP transfer was split by the stream byte limit");
  auto partial = f.run<datagram_result>(receive_from(receiver, bytes));
  check(partial.copied_bytes == bytes.size() &&
            partial.original_bytes == data.size() && partial.truncated &&
            std::ranges::equal(bytes, std::span{data}.first<2>()),
        "UDP truncation did not retain the copied and original sizes");

  std::array<std::byte, 65536> oversized{};

  std::optional<outcome> rejected;
  const auto posted = f.service.post(send_to(sender, oversized, destination),
                                     complete, &rejected);
  check(!posted && posted.error().code == std::errc::message_size &&
            posted.error().effects == io::effect_state::none && !rejected,
        "oversized UDP message was accepted or partially sent");
}

void sigpipe_and_close(fixture &f) {
  std::array<int, 2> descriptors{-1, -1};
  check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0,
                     descriptors.data()) == 0,
        "could not create process-owned socketpair");
  auto socket = f.run<socket_handle>(adopt_stream(descriptors[0]));
  check(::close(descriptors[1]) == 0, "could not close socketpair peer");

  const std::array data{std::byte{1}};
  const auto failure = f.run<io::io_error>(send_some(socket, data));
  f.close_socket(socket);
  check(failure.code == std::errc::broken_pipe &&
            failure.confirmed_bytes == 0 &&
            ::fcntl(descriptors[0], F_GETFD) == -1 && errno == EBADF,
        "broken send did not report EPIPE or close the descriptor");
}

void accept_and_cancel_cleanup(fixture &f) {
  auto listener = f.run<socket_handle>(listen({loopback, 0}, 4));
  const auto target = f.run<endpoint>(local_endpoint(listener));

  std::optional<outcome> abandoned;
  const auto id = f.post(accept(listener), abandoned);
  f.turn(); // Submit the one-shot accept.
  check(!abandoned && f.service.cancel(id), "posted accept was not stopped");
  f.drive([&] { return abandoned.has_value(); });
  check(result_of<io::io_error>(abandoned).stop == io::stop_reason::requested,
        "committed accept did not retire cancellation");

  auto client = f.run<socket_handle>(make_tcp_socket(address_family::ipv4));
  f.run<std::monostate>(connect(client, target));

  const auto open_descriptors = [] {
    return std::ranges::distance(
        std::filesystem::directory_iterator{"/proc/self/fd"},
        std::filesystem::directory_iterator{});
  };
  const auto before = open_descriptors();
  {
    auto adopted = f.run<accepted_socket>(accept(listener));
    check(adopted.peer.port() == f.run<endpoint>(local_endpoint(client)).port(),
          "cancelled accept consumed the next connection");

    check(open_descriptors() == before + 1,
          "accept did not adopt exactly one descriptor");
  }

  check(open_descriptors() == before, "accepted descriptor was leaked");

  std::array<std::byte, 1> bytes{};
  check(f.run<io::transfer_result>(receive_some(client, bytes)).end ==
            io::end_condition::end_of_stream,
        "dropping an accepted handle leaked its connection");

  std::optional<outcome> pending;

  std::optional<outcome> closed;

  f.post(accept(listener), pending);
  f.turn();

  close_waiter close{listener, complete, &closed};
  close.start();

  check(!closed, "listener closed before the accept retired");
  f.drive([&] { return pending && closed; });
  result_of<std::monostate>(closed);

  check(result_of<io::io_error>(pending).stop == io::stop_reason::shutdown,
        "outstanding accept or listener close did not retire successfully");
}

void receive_lane_and_deadline(fixture &f) {
  std::array<int, 2> descriptors{-1, -1};
  check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0,
                     descriptors.data()) == 0,
        "could not create process-owned socketpair");
  auto receiver = f.run<socket_handle>(adopt_stream(descriptors[0]));
  auto sender = f.run<socket_handle>(adopt_stream(descriptors[1]));

  std::array<std::byte, 2> bytes{};

  std::optional<outcome> pending, extra;
  auto id = f.post(receive_some(receiver, bytes), pending);
  check(!f.service.claim_receive_lane(receiver),
        "receive stream claimed a busy lane");
  check(f.service.cancel(id), "queued receive could not be stopped");
  f.drive([&] { return pending.has_value(); });
  result_of<stopped>(pending);

  {
    auto lane = f.service.claim_receive_lane(receiver).value();
    const auto raw =
        f.service.post(receive_some(receiver, bytes), complete, &extra);
    check(!raw && raw.error().code == std::errc::device_or_resource_busy,
          "raw receive entered a claimed stream lane");

    pending.reset();
    f.post(receive_some(lane, bytes, io::uring::clock::now()), pending);
    f.drive([&] { return pending.has_value(); });
    const auto &expired = result_of<io::io_error>(pending);

    check(expired.code == std::errc::timed_out &&
              expired.stop == io::stop_reason::deadline &&
              expired.effects == io::effect_state::none &&
              expired.identity.native_id == 0,
          "expired receive committed a native request");

    const std::array data{std::byte{1}};

    pending.reset();
    f.post(receive_some(lane, bytes), pending);
    f.turn(); // A receive has to wait on this empty direction.
    f.run<io::transfer_result>(send_some(sender, data));
    f.drive([&] { return pending.has_value(); });
    check(result_of<io::transfer_result>(pending).bytes == data.size() &&
              bytes[0] == data[0],
          "receive readiness did not preserve the queued request");
  }

  check(!f.service.post(receive_some(receiver, bytes), complete, &extra),
        "dropping a stream claim silently restored raw receive");
}
void receive_pressure_preserves_send_credit(fixture &f) {
  std::array<socket_handle, 3> receivers, senders;

  std::array<std::array<std::byte, 1>, 3> bytes{};

  std::array<std::optional<outcome>, 3> received;

  std::array<io::request_identity, 3> ids{};
  for (std::size_t i = 0; i != receivers.size(); ++i) {
    std::array<int, 2> pair{-1, -1};
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0,
                       pair.data()) == 0,
          "could not create sockets for receive credit test");
    receivers[i] = f.run<socket_handle>(adopt_stream(pair[0]));
    senders[i] = f.run<socket_handle>(adopt_stream(pair[1]));
    ids[i] = f.post(receive_some(receivers[i], bytes[i]), received[i]);
  }
  f.turn();
  f.turn();

  memory::root_account account;
  account.configure(64, 64, 1).value();
  memory::unit_slot slot{account};

  alignas(64) std::array<std::byte, 64> backing{std::byte{1}};
  const std::array request{memory::reserve_request{&slot, backing, 1, 64}};

  std::array<memory::reservation, 1> reservation;
  account.try_reserve(request, reservation).value();
  auto writable = reservation[0].materialize();
  auto lease = memory::const_buffer_lease::slice(writable, 0, 1).value();
  writable.reset();

  std::optional<outcome> sent;
  f.post(send_owned(senders[0], std::move(lease)), sent);

  check(!slot.idle(), "queued send did not retain its payload lease");

  f.drive([&] { return received[0] && sent; });
  check(result_of<io::transfer_result>(sent).bytes == 1 && slot.idle() &&
            bytes[0][0] == std::byte{1},
        "receive pressure blocked send or its payload lease was not retired");

  for (std::size_t i = 1; i != ids.size(); ++i)
    check(f.service.cancel(ids[i]), "pending receive did not accept stop");

  f.drive([&] { return received[1] && received[2]; });
}

void held_metadata_preserves_progress_and_close(fixture &f) {
  auto inspected = f.run<socket_handle>(make_udp_socket(address_family::ipv4));
  auto sender = f.run<socket_handle>(make_udp_socket(address_family::ipv4));
  auto recipient = f.run<socket_handle>(make_udp_socket(address_family::ipv4));
  f.run<std::monostate>(bind(recipient, {loopback, 0}));
  const auto target = f.run<endpoint>(local_endpoint(recipient));

  owner_thread = std::this_thread::get_id();

  hold_next_metadata.store(true, std::memory_order_release);

  std::optional<outcome> metadata, first, second;
  close_waiter close_a{inspected, complete, &first};
  close_waiter close_b{inspected, complete, &second};
  f.post(local_endpoint(inspected), metadata);
  f.drive([] { return held_descriptor.load(std::memory_order_acquire) >= 0; });

  const auto fd = held_descriptor.load(std::memory_order_acquire);
  tracked_close.store(fd, std::memory_order_relaxed);

  close_a.start();

  close_b.start();
  check(f.run<io::transfer_result>(send_to(sender, {}, target)).bytes == 0 &&
            !metadata && !first && !second && ::fcntl(fd, F_GETFD) >= 0 &&
            close_calls.load(std::memory_order_relaxed) == 0,
        "held metadata blocked an unrelated native operation");
  release_metadata.store(true, std::memory_order_release);
  release_metadata.notify_one();

  f.drive([&] { return first && second && metadata; });
  result_of<endpoint>(metadata);

  result_of<std::monostate>(first);

  result_of<std::monostate>(second);

  f.close_socket(inspected);
  check(::fcntl(fd, F_GETFD) == -1 && errno == EBADF &&
            close_calls.load(std::memory_order_relaxed) == 1,
        "waiters or a late close repeated descriptor reclamation");
  tracked_close.store(-1, std::memory_order_relaxed);
}
} // namespace

int main(int argc, char **argv) try {
  if (argc == 4 && std::string_view{argv[1]} == "bundle-cq-budget") {
    bundle_cq_budget({argv[2], argv[3]});
    return 0;
  }

  std::optional<io::uring::baseline_pin> pin;

  const bool zero_copy = argc == 2 && std::string_view{argv[1]} == "zero-copy";
  if (argc != 1 && !zero_copy) {
    if (argc != 4 || std::string_view{argv[1]} != "pinned") {
      std::fprintf(stderr, "usage: %s [zero-copy | pinned RELEASE BUILD]\n",
                   argv[0]);
      return 2;
    }
    pin.emplace(argv[2], argv[3]);
  }
  check(std::signal(SIGPIPE, SIG_DFL) != SIG_ERR,
        "could not restore default SIGPIPE action");
  fixture f;

  const auto started =
      pin ? f.ring.start(*pin) : f.ring.start_development_probe(zero_copy);
  if (!started) {
    std::fprintf(stderr, "ring startup: stage=%d errno=%d opcode=%d\n",
                 static_cast<int>(started.error().stage),
                 started.error().native_error, started.error().opcode);
    if (zero_copy && started.error().stage == io::uring::startup_stage::setup &&
        (started.error().native_error == ENOSYS ||
         started.error().native_error == EPERM ||
         started.error().native_error == EACCES))
      return 77;
    return 1;
  }
  check(started->development == !pin, "incorrect ring startup provenance");

  if (zero_copy) {
    tcp_ordering_and_half_close(f, true);
    tcp_owned_zero_copy(f);

    if (!started->zero_copy_send) {
      check(zero_copy_submissions == 0, "disabled profile submitted SEND_ZC");

      std::puts("SEND_ZC unavailable; copied TCP fallback passed");

      return 77;
    }

    check(zero_copy_submissions == 3 && zero_copy_results == 3 &&
              zero_copy_notifications == promised_notifications,
          "expected two borrowed suffix requests and one owning request to "
          "retire all promised CQEs");
    std::printf("development loopback: %u SEND_ZC results, %u notifications\n",
                zero_copy_results, zero_copy_notifications);

    return 0;
  }

  tcp_ordering_and_half_close(f);
  failed_connect(f);
  datagrams(f);
  sigpipe_and_close(f);
  accept_and_cancel_cleanup(f);
  receive_lane_and_deadline(f);
  receive_pressure_preserves_send_credit(f);
  held_metadata_preserves_progress_and_close(f);
} catch (std::exception const &error) {
  std::fprintf(stderr, "socket test failed: %s\n", error.what());
  return 1;
}

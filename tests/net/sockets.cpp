#include "sockets.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <string_view>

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

  io::uring::ring_owner ring{{}};
  socket_service service{ring,
                         {.operations = 12,
                          .lane_depth = 3,
                          .stream_segment_bytes = 4,
                          .datagram_bytes = 65535,
                          .native_requests = 3}};

  explicit fixture(std::optional<io::uring::baseline_pin> pin = {}) {
    const auto started =
        pin ? ring.start(*pin) : ring.start_development_probe();
    if (!started) {
      std::fprintf(stderr, "ring startup: stage=%d errno=%d opcode=%d\n",
                   static_cast<int>(started.error().stage),
                   started.error().native_error, started.error().opcode);
      std::abort();
    }
    check(started->development == !pin, "incorrect ring startup provenance");
  }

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
};

void tcp_ordering_and_half_close(fixture &f) {
  auto listener = f.service.listen({loopback, 0}, 4).value();
  auto server = f.service.local_endpoint(listener).value();
  auto client = f.service.make_tcp_socket(address_family::ipv4).value();
  std::optional<outcome> accepted;
  f.post(accept(listener), accepted);
  f.run<std::monostate>(connect(client, server));
  f.drive([&] { return accepted.has_value(); });
  auto peer = std::move(result_of<accepted_socket>(accepted));
  check(peer.peer == f.service.local_endpoint(client).value(),
        "accepted peer metadata differed from the client endpoint");
  check(f.service.close(listener).has_value(), "listener close failed");

  const std::array first{std::byte{1}, std::byte{2}, std::byte{3},
                         std::byte{4}, std::byte{5}, std::byte{6}};
  const std::array next{std::byte{7}, std::byte{8}};
  std::array<std::byte, 8> bytes{};
  std::optional<outcome> sent, second, shut, received;
  f.post(send_all(client, first), sent);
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
  check(incomplete.code == std::errc::no_message_available &&
            incomplete.confirmed_bytes == next.size() &&
            incomplete.effects == io::effect_state::confirmed_prefix,
        "receive_exactly dropped the prefix or succeeded on EOF");
}

void failed_connect(fixture &f) {
  auto bound = f.service.make_tcp_socket(address_family::ipv4).value();
  check(f.service.bind(bound, {loopback, 0}).has_value(),
        "could not reserve an unused TCP endpoint");
  auto socket = f.service.make_tcp_socket(address_family::ipv4).value();
  const auto target = f.service.local_endpoint(bound).value();
  const auto error = f.run<io::io_error>(connect(socket, target));
  check(error.code == std::errc::connection_refused,
        "connect did not preserve the refusal");
  std::optional<outcome> ignored;
  check(!f.service.post(connect(socket, target), complete, &ignored),
        "failed socket was reused for connect");
}

void datagrams(fixture &f) {
  auto sender = f.service.make_udp_socket(address_family::ipv4).value();
  auto receiver = f.service.make_udp_socket(address_family::ipv4).value();
  check(f.service.bind(receiver, {loopback, 0}).has_value(),
        "could not bind UDP receiver");
  const auto destination = f.service.local_endpoint(receiver).value();
  std::array<std::byte, 2> bytes{};
  check(f.run<io::transfer_result>(send_to(sender, {}, destination)).bytes == 0,
        "empty UDP datagram did not send");
  const auto source = f.service.local_endpoint(sender).value();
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
  auto socket = f.service.adopt_stream(descriptors[0]).value();
  check(::close(descriptors[1]) == 0, "could not close socketpair peer");
  const std::array data{std::byte{1}};
  const auto failure = f.run<io::io_error>(send_some(socket, data));
  check(failure.code == std::errc::broken_pipe &&
            failure.confirmed_bytes == 0 &&
            f.service.close(socket).has_value() &&
            ::fcntl(descriptors[0], F_GETFD) == -1 && errno == EBADF,
        "broken send did not report EPIPE or close the descriptor");
}

void accept_and_cancel_cleanup(fixture &f) {
  auto listener = f.service.listen({loopback, 0}, 4).value();
  const auto target = f.service.local_endpoint(listener).value();
  std::optional<outcome> abandoned;
  const auto id = f.post(accept(listener), abandoned);
  f.turn(); // Submit the one-shot accept.
  check(!abandoned && f.service.cancel(id), "posted accept was not stopped");
  f.drive([&] { return abandoned.has_value(); });
  check(result_of<io::io_error>(abandoned).stop == io::stop_reason::requested,
        "committed accept did not retire cancellation");

  auto client = f.service.make_tcp_socket(address_family::ipv4).value();
  f.run<std::monostate>(connect(client, target));
  const auto open_descriptors = [] {
    return std::ranges::distance(
        std::filesystem::directory_iterator{"/proc/self/fd"},
        std::filesystem::directory_iterator{});
  };
  const auto before = open_descriptors();
  {
    auto adopted = f.run<accepted_socket>(accept(listener));
    check(adopted.peer.port() == f.service.local_endpoint(client)->port(),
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
  check(f.service.close(listener, complete, &closed).has_value() && !closed,
        "listener closed before the accept retired");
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
  auto receiver = f.service.adopt_stream(descriptors[0]).value();
  auto sender = f.service.adopt_stream(descriptors[1]).value();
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
    receivers[i] = f.service.adopt_stream(pair[0]).value();
    senders[i] = f.service.adopt_stream(pair[1]).value();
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
} // namespace

int main(int argc, char **argv) try {
  std::optional<io::uring::baseline_pin> pin;
  if (argc != 1) {
    if (argc != 4 || std::string_view{argv[1]} != "pinned") {
      std::fprintf(stderr, "usage: %s [pinned RELEASE BUILD]\n", argv[0]);
      return 2;
    }
    pin.emplace(argv[2], argv[3]);
  }
  check(std::signal(SIGPIPE, SIG_DFL) != SIG_ERR,
        "could not restore default SIGPIPE action");
  fixture f{pin};
  tcp_ordering_and_half_close(f);
  failed_connect(f);
  datagrams(f);
  sigpipe_and_close(f);
  accept_and_cancel_cleanup(f);
  receive_lane_and_deadline(f);
  receive_pressure_preserves_send_credit(f);
} catch (std::exception const &error) {
  std::fprintf(stderr, "socket test failed: %s\n", error.what());
  return 1;
}

#include <sched-flow/linux_uring/net.hpp>
#include <sched-flow/memory.hpp>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef SCHED_FLOW_TEST_BUNDLE_EVENTS
#include <liburing.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <latch>
#include <list>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#ifdef SCHED_FLOW_TEST_BUNDLE_EVENTS
#ifdef IORING_RECVSEND_BUNDLE
namespace {
bool trace_bundles{};
bool constrain_next_bundle_send{};
struct traced_bundle {
  std::uint64_t id{};
  unsigned opcode{};
};
std::array<traced_bundle, 16> bundles{};
unsigned bundle_send_targets{};
unsigned bundle_send_more{};
unsigned bundle_send_final{};
unsigned bundle_receive_scatter{};
sched_flow::memory::unit_slot const *continuing_lease{};
struct send_group_trace {
  io_uring *owner{};
  unsigned group{};
  bool final_seen{};
  unsigned retired{};
  unsigned last_published{};
  unsigned last_removed{};
} traced_send;
} // namespace
#endif

// GNU-compatible linker wrappers require these exact names.
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_submit(io_uring *);
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_submit(io_uring *ring) {
#ifdef IORING_RECVSEND_BUNDLE
  if (trace_bundles) {
    const auto &sq = ring->sq;
    for (auto index = sq.sqe_head; index != sq.sqe_tail; ++index) {
      const auto &entry = sq.sqes[index & sq.ring_mask];
      if (!(entry.ioprio & IORING_RECVSEND_BUNDLE) ||
          (entry.opcode != IORING_OP_SEND && entry.opcode != IORING_OP_RECV))
        continue;
      if (std::ranges::find(bundles, entry.user_data, &traced_bundle::id) !=
          bundles.end())
        continue;
      if (entry.opcode == IORING_OP_SEND &&
          std::exchange(constrain_next_bundle_send, false)) {
        const int capacity = 4096;
        if (::setsockopt(entry.fd, SOL_SOCKET, SO_SNDBUF, &capacity,
                         sizeof(capacity)) != 0)
          std::abort();
      }
      auto slot = std::ranges::find(bundles, 0, &traced_bundle::id);
      if (slot == bundles.end())
        std::abort();

      *slot = {entry.user_data, entry.opcode};

      if (entry.opcode == IORING_OP_SEND) {
        if (traced_send.owner)
          std::abort();

        traced_send.owner = ring;
        traced_send.group = entry.buf_group;
        traced_send.final_seen = false;
        ++bundle_send_targets;
      }
    }
  }
#endif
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
#ifdef IORING_RECVSEND_BUNDLE
  if (!trace_bundles)
    return found;
  for (auto *entry : std::span{entries, found}) {
    const auto slot =
        std::ranges::find(bundles, entry->user_data, &traced_bundle::id);
    if (slot == bundles.end())
      continue;
    const bool more = entry->flags & IORING_CQE_F_MORE;
    std::printf("bundle %s result=%d flags=0x%x first=%u\n",
                slot->opcode == IORING_OP_SEND ? "SEND" : "RECV", entry->res,
                entry->flags, entry->flags >> IORING_CQE_BUFFER_SHIFT);
    if (slot->opcode == IORING_OP_SEND) {
      if (continuing_lease && continuing_lease->idle())
        std::abort();

      bundle_send_more += more;
      bundle_send_final += !more;
      traced_send.final_seen = !more;
    } else {
      bundle_receive_scatter += entry->res > 4096;
    }
    if (!more)
      *slot = {};
  }
#endif
  return found;
}

extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__real_io_uring_free_buf_ring(io_uring *, io_uring_buf_ring *, unsigned, int);
extern "C" int
// NOLINTNEXTLINE(bugprone-reserved-identifier)
__wrap_io_uring_free_buf_ring(io_uring *ring, io_uring_buf_ring *buffers,
                              unsigned entries, int group) {
#ifdef IORING_RECVSEND_BUNDLE
  if (traced_send.owner == ring &&
      traced_send.group == static_cast<unsigned>(group)) {
    std::uint16_t head{};
    if (!traced_send.final_seen ||
        (continuing_lease && continuing_lease->idle()) ||
        io_uring_buf_ring_head(ring, group, &head) != 0)
      std::abort();

    traced_send.last_published = buffers->tail;
    traced_send.last_removed = head;
    ++traced_send.retired;
    traced_send.owner = nullptr;

    std::printf("bundle SEND group retirement: published=%u removed=%u\n",
                traced_send.last_published, traced_send.last_removed);
  }
#endif
  return __real_io_uring_free_buf_ring(ring, buffers, entries, group);
}
#endif

namespace {
using namespace sched_flow;
using namespace sched_flow::net;
using namespace std::chrono_literals;

constexpr endpoint loopback{ipv4_address{{127, 0, 0, 1}}, 0};

void check(bool condition, char const *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

template <class T = std::monostate> struct result {
  std::optional<T> value;
  std::optional<io::io_error> error;
  bool stopped{};
  [[nodiscard]] bool ready() const noexcept {
    return value || error || stopped;
  }
};

template <class Token> struct environment {
  Token token;
  auto query(get_stop_token_t) const noexcept -> Token { return token; }
};

template <class T, class Token = inplace_stop_token> struct receiver {
  using receiver_concept = execution::receiver_t;
  result<T> *state;
  Token token{};
  auto get_env() const noexcept -> environment<Token> { return {token}; }
  void set_value(T value) && noexcept {
    state->value.emplace(std::move(value));
  }
  void set_value() && noexcept
    requires std::same_as<T, std::monostate>
  {
    state->value.emplace();
  }
  void set_error(io::io_error input) && noexcept { state->error = input; }
  void set_stopped() && noexcept { state->stopped = true; }
};

void drive(linux_uring_context &context, auto const &received) {
  const auto deadline = linux_uring_context::clock::now() + 2s;
  while (!received.ready() && linux_uring_context::clock::now() < deadline)
    context.run_one(linux_uring_context::clock::now() + 5ms);
  check(received.ready(), "public sender did not complete");
}

template <class T = std::monostate>
auto run(linux_uring_context &context, auto sender) -> T {
  result<T> received;

  auto state = execution::connect(std::move(sender), receiver<T>{&received});
  execution::start(state);
  drive(context, received);
  if (received.error)
    std::fprintf(stderr, "socket operation %d: error %d\n",
                 static_cast<int>(received.error->operation),
                 received.error->code.value());
  if (!received.value) {
    std::fputs("unexpected socket completion channel\n", stderr);
    std::abort();
  }
  return std::move(*received.value);
}

void tcp(linux_uring_context &context, bool prefer_zero_copy = false) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto client = run<socket_handle>(
      context, context.make_tcp_socket(address_family::ipv4));

  result<accepted_socket> incoming;
  auto accept_state = execution::connect(accept(listener),
                                         receiver<accepted_socket>{&incoming});
  execution::start(accept_state);

  run(context, connect(client, run<endpoint>(
                                   context, context.local_endpoint(listener))));

  drive(context, incoming);
  if (!incoming.value) {
    std::fputs("one-shot accept did not return a socket\n", stderr);
    std::abort();
  }
  auto server = std::move(*incoming.value);

  check(server.peer == run<endpoint>(context, context.local_endpoint(client)),
        "accepted peer did not match client");

  run(context, close(listener));

  std::array input{std::byte{1}, std::byte{2}, std::byte{3}};

  std::array<std::byte, 3> buffer{};

  check(run<io::transfer_result>(
            context, send_all(client, input,
                              {.deadline = {},
                               .prefer_zero_copy_send = prefer_zero_copy}))
                .bytes == input.size(),
        "send_all did not transfer its payload");
  run(context, shutdown_send(client));

  check(
      run<io::transfer_result>(context, receive_exactly(server.socket, buffer))
                  .bytes == buffer.size() &&
          buffer == input,
      "receive_exactly lost TCP bytes");
  check(run<io::transfer_result>(context, receive_some(server.socket, buffer))
                .end == io::end_condition::end_of_stream,
        "half-close did not reach peer");
  check(run<io::transfer_result>(context, send_some(server.socket, input))
                .bytes == input.size(),
        "half-close prevented reverse traffic");

  check(run<io::transfer_result>(context, receive_exactly(client, buffer))
                .bytes == buffer.size(),
        "reverse data did not reach client");

  std::array prefix{std::byte{0x42}};
  run<io::transfer_result>(context, send_all(server.socket, prefix));
  run(context, shutdown_send(server.socket));

  result<io::transfer_result> incomplete;
  auto exact = execution::connect(receive_exactly(client, buffer),
                                  receiver<io::transfer_result>{&incomplete});
  execution::start(exact);

  drive(context, incomplete);

  check(incomplete.error &&
            incomplete.error->code ==
                io::make_error_code(io::file_errc::unexpected_eof) &&
            incomplete.error->operation == io::operation_kind::receive &&
            incomplete.error->confirmed_bytes == 1 &&
            incomplete.error->effects == io::effect_state::confirmed_prefix &&
            incomplete.error->identity.valid() &&
            incomplete.error->stop == io::stop_reason::none &&
            buffer.front() == prefix.front(),
        "premature EOF did not preserve the portable error and byte prefix");

  run(context, close(server.socket));

  run(context, close(client));
}

void queued_one_shot(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  const auto local = run<endpoint>(context, context.local_endpoint(listener));

  std::array<socket_handle, 2> peers;
  for (auto &peer : peers) {
    peer = run<socket_handle>(context,
                              context.make_tcp_socket(address_family::ipv4));

    run(context, connect(peer, local));
  }
  for (auto const &peer : peers) {
    auto accepted = run<accepted_socket>(context, accept(listener));

    check(accepted.peer == run<endpoint>(context, context.local_endpoint(peer)),
          "one-shot accept lost the peer with multiple connections queued");
    run(context, close(accepted.socket));

    run(context, close(peer));
  }

  run(context, close(listener));
}

void direct_accept(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 8));
  const auto local = run<endpoint>(context, context.local_endpoint(listener));
  {
    inplace_stop_source stop;
    stop.request_stop();

    result<direct_accept_result> cancelled;
    auto waiting = execution::connect(
        accept_direct(listener),
        receiver<direct_accept_result>{&cancelled, stop.get_token()});
    execution::start(waiting);

    drive(context, cancelled);

    check(cancelled.stopped, "pre-commit direct accept did not stop");
  }
  {
    inplace_stop_source stop;

    result<direct_accept_result> cancelled;
    auto waiting = execution::connect(
        accept_direct(listener),
        receiver<direct_accept_result>{&cancelled, stop.get_token()});
    execution::start(waiting);

    context.run_one(linux_uring_context::clock::now());

    check(!cancelled.ready(), "idle direct accept did not stay live");

    stop.request_stop();

    drive(context, cancelled);

    check(cancelled.error &&
              cancelled.error->code == std::errc::operation_canceled &&
              cancelled.error->stop == io::stop_reason::requested &&
              cancelled.error->effects == io::effect_state::unknown,
          "committed direct cancel did not retire both native requests");
  }

  std::array<direct_accept_result, 3> batches;

  std::array<std::array<socket_handle, 2>, 3> peers;
  for (std::size_t round = 0; round != batches.size(); ++round) {
    for (auto &peer : peers[round]) {
      peer = run<socket_handle>(context,
                                context.make_tcp_socket(address_family::ipv4));

      run(context, connect(peer, local));
    }

    batches[round] =
        run<direct_accept_result>(context, accept_direct(listener));

    check(batches[round].size == 2 && !batches[round].tail_error,
          "two queued peers did not fill the finite accept batch");
    for (auto const &accepted : batches[round].sockets)
      check(accepted.socket && !accepted.peer,
            "direct accept fabricated peer metadata");
  }

  {
    std::array<socket_handle, 4> waiting;
    for (auto &peer : waiting) {
      peer = run<socket_handle>(context,
                                context.make_tcp_socket(address_family::ipv4));

      run(context, connect(peer, local));
    }

    auto full = run<direct_accept_result>(context, accept_direct(listener));

    check(full.size == 2 && full.tail_error &&
              full.tail_error->code ==
                  std::errc::too_many_files_open_in_system &&
              full.tail_error->effects == io::effect_state::unknown,
          "direct accept did not preserve the accepted sockets and ENFILE");

    auto remaining = run<accepted_socket>(context, accept(listener));

    check(remaining.peer ==
              run<endpoint>(context, context.local_endpoint(waiting.back())),
          "the exhausted range affected more than one overflow peer");
    run(context, close(remaining.socket));

    for (std::size_t i = 0; i != full.size; ++i)
      run(context, close(full.sockets[i].socket));

    for (auto const &peer : waiting)
      run(context, close(peer));
  }

  result<direct_accept_result> closing;
  auto pending = execution::connect(accept_direct(listener),
                                    receiver<direct_accept_result>{&closing});
  execution::start(pending);

  context.run_one(linux_uring_context::clock::now());

  run(context, close(listener));

  drive(context, closing);

  check(closing.error && closing.error->stop == io::stop_reason::shutdown,
        "listener close did not retire the idle direct batch");

  for (std::size_t round = 0; round != batches.size(); ++round) {
    for (std::size_t i = 0; i != peers[round].size(); ++i) {
      const auto &peer = peers[round][i];
      auto const &accepted = batches[round].sockets[i].socket;
      const std::array payload{
          static_cast<std::byte>(round * peers[round].size() + i)};
      run<io::transfer_result>(context, send_all(peer, payload));

      std::array<std::byte, 1> bytes{};
      const auto received =
          run<io::transfer_result>(context, receive_exactly(accepted, bytes));
      check(received.bytes == 1 && bytes == payload,
            "slot reuse or listener close changed a delivered socket");

      run(context, close(accepted));

      const auto eof =
          run<io::transfer_result>(context, receive_some(peer, bytes));

      check(eof.end == io::end_condition::end_of_stream,
            "direct accept left a socket reference after close");

      run(context, close(peer));
    }
  }

  std::puts("DIRECT native: idle cancellation, 3 full batches, range reuse "
            "with 6 retained sockets and payloads after listener close, "
            "and native ENFILE with a partial result");
}

auto tcp_streams(linux_uring_context &context) -> received_chunk {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto address = run<endpoint>(context, context.local_endpoint(listener));
  auto accepts = run<accept_stream>(context, open_accept_stream(listener));

  result<accepted_socket> raw_accept;
  auto raw = execution::connect(accept(listener),
                                receiver<accepted_socket>{&raw_accept});
  execution::start(raw);

  drive(context, raw_accept);

  check(raw_accept.error &&
            raw_accept.error->code == std::errc::device_or_resource_busy,
        "raw accept was not excluded by the accept stream");

  inplace_stop_source stop;

  result<std::optional<accepted_socket>> cancelled;
  auto first = execution::connect(
      next(accepts),
      receiver<std::optional<accepted_socket>>{&cancelled, stop.get_token()});
  execution::start(first);

  result<std::optional<accepted_socket>> duplicate;
  auto second = execution::connect(
      next(accepts), receiver<std::optional<accepted_socket>>{&duplicate});
  execution::start(second);

  drive(context, duplicate);

  check(duplicate.error &&
            duplicate.error->code == std::errc::device_or_resource_busy,
        "second pending next was not rejected");

  check(stop.request_stop(), "could not cancel pending accept consumer");

  drive(context, cancelled);

  check(cancelled.stopped, "accept next did not detach");

  auto client = run<socket_handle>(
      context, context.make_tcp_socket(address_family::ipv4));
  run(context, connect(client, address));

  auto accepted = run<std::optional<accepted_socket>>(context, next(accepts));
  check(accepted && accepted->peer ==
                        run<endpoint>(context, context.local_endpoint(client)),
        "accept stream lost the accepted connection or its peer");
  auto abandoned_client = run<socket_handle>(
      context, context.make_tcp_socket(address_family::ipv4));

  const auto count_descriptors = [] {
    return std::ranges::distance(
        std::filesystem::directory_iterator("/proc/self/fd"),
        std::filesystem::directory_iterator{});
  };
  const auto without_queued = count_descriptors();

  run(context, connect(abandoned_client, address));

  const auto limit = linux_uring_context::clock::now() + 2s;
  while (count_descriptors() == without_queued &&
         linux_uring_context::clock::now() < limit)
    context.run_one(linux_uring_context::clock::now() + 5ms);

  check(count_descriptors() == without_queued + 1,
        "accept stream did not prefetch a second accepted descriptor");

  run(context, close(accepts));

  check(count_descriptors() == without_queued - 1,
        "closing accept stream did not close its undelivered descriptor");

  run(context, close(abandoned_client));

  check(!run<std::optional<accepted_socket>>(context, next(accepts)),
        "closed accept stream did not report end");

  auto receives =
      run<receive_stream>(context, open_receive_stream(accepted->socket));

  std::array<std::byte, 1> raw_buffer{};

  result<io::transfer_result> raw_receive;
  auto borrowing =
      execution::connect(receive_some(accepted->socket, raw_buffer),
                         receiver<io::transfer_result>{&raw_receive});
  execution::start(borrowing);

  drive(context, raw_receive);

  check(raw_receive.error &&
            raw_receive.error->code == std::errc::device_or_resource_busy,
        "raw receive was not excluded by the receive stream");

  inplace_stop_source stop_read;

  result<std::optional<received_chunk>> detached;
  auto reading = execution::connect(next(receives),
                                    receiver<std::optional<received_chunk>>{
                                        &detached, stop_read.get_token()});
  execution::start(reading);

  context.run_one(linux_uring_context::clock::now());

  std::jthread notifier([&] {
    check(stop_read.request_stop(),
          "could not cancel pending receive consumer");
  });

  drive(context, detached);

  check(detached.stopped, "receive next did not detach");

  std::array first_payload{std::byte{1}};
  run<io::transfer_result>(context, send_all(client, first_payload));

  auto first_chunk =
      run<std::optional<received_chunk>>(context, next(receives));
  check(first_chunk && first_chunk->bytes().size() == 1 &&
            first_chunk->bytes().front() == first_payload.front(),
        "receive stream lost data after consumer stop");

  // Use the claimed socket's independent send lane while a receive chunk is
  // retained and a second next is pending.
  std::array reply{std::byte{0x65}};

  memory::root_account account;
  check(account.configure(reply.size(), 1, 1).has_value(),
        "could not configure owned send account");
  memory::unit_slot unit{account};

  memory::reservation reservation;

  const memory::reserve_request request{&unit, reply, reply.size()};
  check(account.try_reserve(std::span{&request, 1}, std::span{&reservation, 1})
            .has_value(),
        "could not reserve owned send payload");
  auto lease = memory::const_buffer_lease::slice(reservation.materialize(), 0,
                                                 reply.size());
  check(lease.has_value(), "could not take owned send lease");

  result<io::transfer_result> sent;
  auto sending =
      execution::connect(send_owned(accepted->socket, std::move(*lease),
                                    {.prefer_zero_copy_send = true}),
                         receiver<io::transfer_result>{&sent});

  check(!unit.idle(), "connected send did not retain its payload");

  result<std::optional<received_chunk>> received;
  auto receiving = execution::connect(
      next(receives), receiver<std::optional<received_chunk>>{&received});
  execution::start(receiving);
  execution::start(sending);

  std::array<std::byte, 1> echo{};
  check(
      run<io::transfer_result>(context, receive_exactly(client, echo)).bytes ==
              echo.size() &&
          echo == reply,
      "owned send on the stream socket did not reach its peer");

  std::array second_payload{std::byte{2}};
  run<io::transfer_result>(context, send_all(client, second_payload));
  run(context, shutdown_send(client));

  drive(context, sent);

  check(sent.value && sent.value->bytes == reply.size() && unit.idle(),
        "owned send completion did not establish payload reuse");

  drive(context, received);

  check(received.value.has_value(), "second next did not deliver a value");
  auto second_chunk = std::move(*received.value);
  check(second_chunk && second_chunk->bytes().size() == 1 &&
            second_chunk->bytes().front() == second_payload.front(),
        "receive stream lost ordering or reused a live chunk");

  for (int i = 0; i != 2; ++i)
    check(!run<std::optional<received_chunk>>(context, next(receives)),
          "receive stream did not replay EOF");

  run(context, close(receives));

  run(context, close(client));

  check(first_chunk->bytes().front() == first_payload.front() &&
            second_chunk->bytes().front() == second_payload.front(),
        "close invalidated delivered chunk leases");

  return *first_chunk;
}

void stream_queued_data_precedes_reset(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto address = run<endpoint>(context, context.local_endpoint(listener));
  const int peer = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  check(peer >= 0, "could not create process-local peer");

  sockaddr_in target{};
  target.sin_family = AF_INET;
  target.sin_port = htons(address.port());
  target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  check(::connect(peer, reinterpret_cast<sockaddr const *>(&target),
                  sizeof(target)) == 0,
        "could not connect process-local peer");

  auto connection = run<accepted_socket>(context, accept(listener));

  auto stream =
      run<receive_stream>(context, open_receive_stream(connection.socket));

  constexpr std::byte sent{0x73};
  check(::send(peer, &sent, sizeof(sent), MSG_NOSIGNAL) == sizeof(sent),
        "could not send the stream prefix");
  // Drive the independent stream with no next consumer before sending RST.
  context.run_one(linux_uring_context::clock::now() + 10ms);
  context.run_one(linux_uring_context::clock::now() + 10ms);

  constexpr linger abortive{1, 0};
  check(::setsockopt(peer, SOL_SOCKET, SO_LINGER, &abortive,
                     sizeof(abortive)) == 0 &&
            ::close(peer) == 0,
        "could not reset process-local peer");
  context.run_one(linux_uring_context::clock::now() + 10ms);
  context.run_one(linux_uring_context::clock::now() + 10ms);

  auto bytes = run<std::optional<received_chunk>>(context, next(stream));
  check(bytes && bytes->bytes().size() == 1 && bytes->bytes().front() == sent,
        "terminal reset took precedence over queued TCP data");

  std::optional<io::io_error> terminal;

  for (int i = 0; i != 2; ++i) {
    result<std::optional<received_chunk>> finished;
    auto reading = execution::connect(
        next(stream), receiver<std::optional<received_chunk>>{&finished});
    execution::start(reading);

    drive(context, finished);

    check(finished.error &&
              finished.error->code == std::errc::connection_reset &&
              (!terminal || terminal->identity == finished.error->identity),
          "receive stream did not replay the same terminal error");
    terminal = finished.error;
  }

  run(context, close(stream));

  run(context, close(listener));
}

void stream_leases_bound_buffer_reuse(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto client = run<socket_handle>(
      context, context.make_tcp_socket(address_family::ipv4));
  run(context, connect(client, run<endpoint>(
                                   context, context.local_endpoint(listener))));
  auto connection = run<accepted_socket>(context, accept(listener));

  auto stream =
      run<receive_stream>(context, open_receive_stream(connection.socket));

  // Every context has eight ordinary buffer IDs. Keep a copied lease for
  // each while successive receives verify that no live storage is overwritten.
  std::array<std::optional<received_chunk>, 8> held;
  for (std::size_t i = 0; i != held.size(); ++i) {
    const std::array payload{static_cast<std::byte>(i)};
    run<io::transfer_result>(context, send_all(client, payload));

    auto current = run<std::optional<received_chunk>>(context, next(stream));
    check(current && current->bytes().size() == 1 &&
              current->bytes().front() == payload.front(),
          "one-shot receive did not deliver the expected byte");
    held[i] = current;
  }
  for (std::size_t i = 0; i != held.size(); ++i)
    check(held[i]->bytes().front() == static_cast<std::byte>(i),
          "provided buffer reused before its lease was released");

  const std::array pending{std::byte{0x31}};
  run<io::transfer_result>(context, send_all(client, pending));

  result<std::optional<received_chunk>> resumed;
  auto reading = execution::connect(
      next(stream), receiver<std::optional<received_chunk>>{&resumed});
  execution::start(reading);

  context.run_one(linux_uring_context::clock::now() + 10ms);

  check(!resumed.ready(), "full buffer pool did not suspend the stream");

  std::jthread returner(
      [first = std::move(held.front())]() mutable { first.reset(); });

  drive(context, resumed);

  check(resumed.value && *resumed.value &&
            (*resumed.value)->bytes().front() == pending.front(),
        "returning the last lease did not make its ID reusable");

  run(context, close(stream));

  run(context, close(client));

  run(context, close(listener));
}

void incremental_fragments(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto client = run<socket_handle>(
      context, context.make_tcp_socket(address_family::ipv4));
  run(context, connect(client, run<endpoint>(
                                   context, context.local_endpoint(listener))));
  auto server = run<accepted_socket>(context, accept(listener));

  auto stream =
      run<receive_stream>(context, open_receive_stream(server.socket));

  std::array<std::optional<received_chunk>, 4> fragments;
  for (std::size_t i = 0; i != fragments.size(); ++i) {
    const std::array data{static_cast<std::byte>(i + 1)};
    run<io::transfer_result>(context, send_all(client, data));

    fragments[i] = run<std::optional<received_chunk>>(context, next(stream));

    check(fragments[i] && fragments[i]->bytes().size() == 1 &&
              fragments[i]->bytes().front() == data.front(),
          "native incremental receive did not deliver an exact slice");
    if (i)
      check(fragments[i]->bytes().data() ==
                fragments.front()->bytes().data() + i,
            "incremental receives did not share the publication cursor");
  }

  const std::array excess{std::byte{0xf0}};
  run<io::transfer_result>(context, send_all(client, excess));

  for (unsigned attempt = 0; attempt != 2; ++attempt) {
    result<std::optional<received_chunk>> terminal;
    auto reading = execution::connect(
        next(stream), receiver<std::optional<received_chunk>>{&terminal});
    execution::start(reading);

    drive(context, terminal);

    check(terminal.error &&
              terminal.error->code == std::errc::no_buffer_space &&
              terminal.error->effects == io::effect_state::unknown,
          "fragment exhaustion did not give a sticky error");
  }
  // The provider must close even though the application did not call close.
  std::array<std::byte, 1> input{};
  const auto eof = run<io::transfer_result>(
      context,
      receive_some(client, input,
                   {.deadline = linux_uring_context::clock::now() + 1s}));

  check(eof.end == io::end_condition::end_of_stream,
        "exhaustion did not close the socket");

  for (std::size_t i = 0; i != fragments.size(); ++i)
    check(fragments[i]->bytes().front() == static_cast<std::byte>(i + 1),
          "fragment exhaustion invalidated a previously delivered slice");

  run(context, close(stream));
  check(!run<std::optional<received_chunk>>(context, next(stream)),
        "explicit close after failure did not discard the terminal condition");

  run(context, close(client));

  run(context, close(listener));
}

void incremental_reuse_after_cancel(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  const auto endpoint =
      run<net::endpoint>(context, context.local_endpoint(listener));
  const auto connect_stream = [&] {
    auto peer = run<socket_handle>(
        context, context.make_tcp_socket(address_family::ipv4));
    run(context, connect(peer, endpoint));

    auto server = run<accepted_socket>(context, accept(listener));

    return std::pair{
        std::move(peer),
        run<receive_stream>(context, open_receive_stream(server.socket))};
  };

  std::array<std::optional<received_chunk>, 8> retained;
  for (std::size_t i = 0; i != retained.size(); ++i) {
    auto [peer, stream] = connect_stream();

    const std::array data{static_cast<std::byte>(i)};
    run<io::transfer_result>(context, send_all(peer, data));

    retained[i] = run<std::optional<received_chunk>>(context, next(stream));
    check(retained[i] && retained[i]->bytes().size() == 1 &&
              retained[i]->bytes().front() == data.front(),
          "receive before cancellation lost the slice");
    // Close with BUF_MORE outstanding and no peer EOF. The old ID must
    // survive cancellation and group drain while any slice remains.
    run(context, close(stream));

    run(context, close(peer));
  }

  auto [peer, stream] = connect_stream();

  const std::array data{std::byte{0xfa}};
  run<io::transfer_result>(context, send_all(peer, data));

  result<std::optional<received_chunk>> waiting;
  auto reading = execution::connect(
      next(stream), receiver<std::optional<received_chunk>>{&waiting});
  execution::start(reading);

  auto copy = retained.front();
  retained.front().reset();

  context.run_one(linux_uring_context::clock::now());

  check(!waiting.ready() && copy->bytes().front() == std::byte{0},
        "group drain or dropping a nonfinal lease made an ID reusable");
  copy.reset();

  drive(context, waiting);

  check(waiting.value && *waiting.value &&
            (*waiting.value)->bytes().front() == data.front(),
        "last lease release did not resume the paused receive");

  for (std::size_t i = 1; i < retained.size(); ++i)
    check(retained[i]->bytes().front() == static_cast<std::byte>(i),
          "rearmed receive overwrote a held slice");

  run(context, close(stream));

  run(context, close(peer));

  run(context, close(listener));
}

void udp_and_stop(linux_uring_context &context) {
  auto sender = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));
  auto receiver_socket = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));

  inplace_stop_source stop_setup;
  check(stop_setup.request_stop(), "could not set up a pre-stopped bind");

  result<> skipped_bind;
  auto binding = execution::connect(
      context.bind(receiver_socket, loopback),
      receiver<std::monostate>{&skipped_bind, stop_setup.get_token()});
  execution::start(binding);

  drive(context, skipped_bind);

  check(skipped_bind.stopped &&
            run<endpoint>(context, context.local_endpoint(receiver_socket))
                    .port() == 0,
        "pre-stopped bind changed the socket address");
  run(context, context.bind(receiver_socket, loopback));
  auto target = run<endpoint>(context, context.local_endpoint(receiver_socket));
  check(run<io::transfer_result>(context, send_to(sender, {}, target)).bytes ==
            0,
        "empty datagram was not sent");

  auto empty = run<datagram_result>(context, receive_from(receiver_socket, {}));

  check(empty.original_bytes == 0 && !empty.truncated,
        "empty datagram was not received");

  std::array bytes{std::byte{4}, std::byte{5}, std::byte{6}};

  std::array<std::byte, 1> buffer{};

  check(
      run<io::transfer_result>(context, send_to(sender, bytes, target)).bytes ==
          bytes.size(),
      "datagram was split");

  auto short_message =
      run<datagram_result>(context, receive_from(receiver_socket, buffer));
  check(short_message.truncated && short_message.copied_bytes == 1 &&
            short_message.original_bytes == bytes.size() &&
            buffer[0] == bytes[0],
        "datagram truncation metadata was lost");

  inplace_stop_source stop;

  result<datagram_result> cancelled;
  auto waiting = execution::connect(
      receive_from(receiver_socket, buffer),
      receiver<datagram_result>{&cancelled, stop.get_token()});
  std::jthread submitter([&] { execution::start(waiting); });
  submitter.join();

  context.run_one(linux_uring_context::clock::now());
  // The token publishes remotely while the manual owner handles retirement.
  std::jthread notifier([&] { static_cast<void>(stop.request_stop()); });

  drive(context, cancelled);

  check(cancelled.stopped ||
            (cancelled.error &&
             cancelled.error->stop == io::stop_reason::requested),
        "receiver stop did not cancel the receive");

  result<datagram_result> pre_stopped;
  auto unstarted = execution::connect(
      receive_from(receiver_socket, buffer),
      receiver<datagram_result>{&pre_stopped, stop.get_token()});
  execution::start(unstarted);

  drive(context, pre_stopped);

  check(pre_stopped.stopped, "pre-stopped receive did not deliver stopped");

  run(context, close(receiver_socket));

  run(context, close(sender));
}

struct callback_probe {
  std::latch invoked{1};
  std::latch resume{1};
  std::latch deregistering{1};
  std::atomic<bool> returning{};
  std::atomic<bool> deregistered{};
};

struct held_stop_token {
  inplace_stop_token token;
  callback_probe *probe;

  bool stop_possible() const noexcept { return token.stop_possible(); }
  bool stop_requested() const noexcept { return token.stop_requested(); }
  bool operator==(held_stop_token const &) const noexcept = default;

  template <class Callback> struct callback_type {
    callback_type(held_stop_token token, Callback callback) noexcept
        : probe(token.probe), registration(std::in_place, token.token,
                                           invocation{callback, probe}) {}

    ~callback_type() {
      probe->deregistering.count_down();
      registration.reset(); // Waits for the remote invocation to return.
      probe->deregistered.store(true, std::memory_order_release);
    }

  private:
    struct invocation {
      Callback callback;
      callback_probe *probe;

      void operator()() const noexcept {
        callback(); // Publish the real socket stop before pausing this call.
        probe->invoked.count_down();
        probe->resume.wait();
        probe->returning.store(true, std::memory_order_release);
      }
    };

    callback_probe *probe;
    std::optional<inplace_stop_callback<invocation>> registration;
  };
};

void close_during_remote_stop_callback(linux_uring_context &context) {
  auto socket = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));
  auto unrelated = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));
  auto sender = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));
  run(context, context.bind(socket, loopback));
  const auto address = run<endpoint>(context, context.local_endpoint(socket));

  inplace_stop_source stop;

  callback_probe probe;

  std::array<std::byte, 1> buffer{};

  result<datagram_result> read;

  struct read_receiver {
    using receiver_concept = execution::receiver_t;
    result<datagram_result> *state;
    held_stop_token token;
    std::thread::id owner;

    auto get_env() const noexcept -> environment<held_stop_token> {
      return {token};
    }
    void set_value(datagram_result) && noexcept {
      check(false, "cancelled receive returned a datagram");
    }
    void set_stopped() && noexcept {
      check(false, "committed receive used the pre-commit stopped channel");
    }
    void set_error(io::io_error error) && noexcept {
      check(std::this_thread::get_id() == owner,
            "stopped receive completed off the owner");

      check(token.probe->deregistered.load(std::memory_order_acquire),
            "receive completed before callback deregistration");

      check(!state->ready(), "receive completed more than once");
      state->error = error;
    }
  };

  auto waiting = execution::connect(receive_from(socket, buffer),
                                    read_receiver{&read,
                                                  {stop.get_token(), &probe},
                                                  std::this_thread::get_id()});

  inplace_stop_source close_stop;
  check(close_stop.request_stop(), "could not prepare pre-stopped close token");

  result<> first, second;
  auto a = execution::connect(
      close(socket), receiver<std::monostate>{&first, close_stop.get_token()});
  auto b = execution::connect(
      close(socket), receiver<std::monostate>{&second, close_stop.get_token()});

  result<> bound;
  auto rebind = execution::connect(context.bind(unrelated, address),
                                   receiver<std::monostate>{&bound});

  const std::array payload{std::byte{0x73}};

  std::array<std::byte, payload.size()> received{};

  result<io::transfer_result> sent;

  result<datagram_result> datagram;

  auto sending = execution::connect(send_to(sender, payload, address),
                                    receiver<io::transfer_result>{&sent});
  auto receiving = execution::connect(receive_from(unrelated, received),
                                      receiver<datagram_result>{&datagram});

  execution::start(waiting);

  context.run_one(linux_uring_context::clock::now());

  check(!read.ready(), "idle receive did not stay pending");

  std::jthread stopper([&] {
    check(stop.request_stop(), "could not request stop remotely");

    check(probe.returning.load(std::memory_order_acquire),
          "remote stop did not invoke the callback");
  });

  probe.invoked.wait();

  std::jthread remote([&] { execution::start(b); });

  execution::start(a);

  remote.join();

  check(!first.ready() && !second.ready(),
        "started close was rejected or released before pending I/O retired");
  drive(context, first);

  drive(context, second);

  check(first.value && second.value && !first.stopped && !second.stopped,
        "close waiters did not share the successful cleanup result");

  probe.deregistering.wait();
  check(!probe.returning.load(std::memory_order_acquire) &&
            !probe.deregistered.load(std::memory_order_acquire) &&
            !read.ready(),
        "target retirement did not overlap the active remote callback");

  // The retired socket no longer owns its port. Use the same reactor to
  // transfer real bytes between two other sockets while deregistration waits.
  execution::start(rebind);

  drive(context, bound);

  check(bound.value.has_value(), "close did not release the UDP port");

  execution::start(receiving);
  execution::start(sending);

  drive(context, sent);

  drive(context, datagram);

  check(sent.value && sent.value->bytes == payload.size() && datagram.value &&
            datagram.value->copied_bytes == payload.size() &&
            received == payload,
        "unrelated native UDP transfer did not complete during deregistration");

  check(!probe.returning.load(std::memory_order_acquire) &&
            !probe.deregistered.load(std::memory_order_acquire) &&
            !read.ready(),
        "unrelated CQ progress released the held receive terminal");
  probe.resume.count_down();

  stopper.join();

  drive(context, read);

  check(probe.returning.load(std::memory_order_acquire) &&
            probe.deregistered.load(std::memory_order_acquire) && read.error &&
            read.error->code == std::errc::operation_canceled &&
            read.error->stop == io::stop_reason::requested &&
            read.error->identity.native_id != 0 &&
            read.error->effects == io::effect_state::none &&
            read.error->confirmed_bytes == 0,
        "receive did not finalize with the committed remote cancellation");

  run(context, close(unrelated));

  run(context, close(sender));

  std::puts("NET active remote stop: close and unrelated UDP completed before "
            "the receive finalized");
}

void close_quota_is_reserved_at_connection(linux_uring_context &context) {
  auto socket = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));

  struct connected_close {
    decltype(execution::connect(close(socket),
                                receiver<std::monostate>{})) operation;
    connected_close(socket_handle const &handle, result<> &completion)
        : operation(execution::connect(close(handle),
                                       receiver<std::monostate>{&completion})) {
    }
  };

  result<> unused;

  std::list<connected_close> reservations;
  for (int count = 0; count < 16; ++count)
    reservations.emplace_back(socket, unused);

  bool exhausted = false;
  try {
    reservations.emplace_back(socket, unused);
  } catch (std::system_error const &error) {
    exhausted = error.code() == std::errc::no_buffer_space;
  }

  check(exhausted && !unused.ready(),
        "close waiter capacity was not reserved before start");

  check(run<endpoint>(context, context.local_endpoint(socket)).port() == 0,
        "failed close connection established a cleanup obligation");

  reservations.pop_back();
  reservations.emplace_back(socket, unused);
  execution::start(reservations.back().operation);

  drive(context, unused);

  check(unused.value.has_value(), "abandoned reservation did not return quota");

  run(context, close(socket)); // Delivery returned the started waiter's quota.
}

auto bundle_tcp(linux_uring_context &context, socket_handle const &listener,
                endpoint local) -> std::pair<socket_handle, socket_handle> {
  auto client = run<socket_handle>(
      context, context.make_tcp_socket(address_family::ipv4));
  run(context, connect(client, local));

  auto server = run<accepted_socket>(context, accept(listener));

  return {std::move(client), std::move(server.socket)};
}

void disabled_bundle_rejects_before_send(linux_uring_context &context) {
  check(!context.bundles_enabled(), "ordinary startup selected bundles");
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto [client, server] =
      bundle_tcp(context, listener,
                 run<endpoint>(context, context.local_endpoint(listener)));

  result<send_bundle_result> rejected;
  auto operation = execution::connect(send_bundle(client, {}),
                                      receiver<send_bundle_result>{&rejected});
  execution::start(operation);

  drive(context, rejected);

  check(rejected.error &&
            rejected.error->code == std::errc::operation_not_supported &&
            rejected.error->effects == io::effect_state::none,
        "disabled bundle request did not reject before native commitment");

  run(context, close(client));

  run(context, close(server));

  run(context, close(listener));
}

int exercise_bundles(linux_uring_context &context) {
  if (!context.bundles_enabled()) {
    disabled_bundle_rejects_before_send(context);

    std::puts("bundles unavailable");

    return 77;
  }

  check(!context.zero_copy_send_enabled() &&
            context.receive_stream_profile() == receive_profile::one_shot,
        "bundle probe composed with an incompatible optional profile");
  auto udp = run<socket_handle>(context,
                                context.make_udp_socket(address_family::ipv4));

  result<receive_stream> invalid_udp;
  auto opening = execution::connect(open_receive_stream(udp),
                                    receiver<receive_stream>{&invalid_udp});
  execution::start(opening);

  drive(context, invalid_udp);

  check(invalid_udp.error &&
            invalid_udp.error->code == std::errc::not_connected &&
            invalid_udp.error->effects == io::effect_state::none,
        "bundle probe accepted a UDP receive stream");

  run(context, close(udp));

  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  const auto local = run<endpoint>(context, context.local_endpoint(listener));
  {
    auto [producer, consumer] = bundle_tcp(context, listener, local);

    constexpr std::array seed{std::byte{23}};
    run<io::transfer_result>(context, send_all(producer, seed));

    auto stream = run<receive_stream>(context, open_receive_stream(consumer));
    auto chunk = run<std::optional<received_chunk>>(context, next(stream));
    check(chunk && std::ranges::equal(chunk->bytes(), seed),
          "receive bundle lost seed byte");

    run(context, close(stream));

    run(context, close(producer));
  }

  auto [producer, consumer] = bundle_tcp(context, listener, local);

  std::array<std::byte, 4096> first;

  std::array<std::byte, 313> last;

  first.fill(std::byte{19});

  last.fill(std::byte{97});

  memory::root_account account;
  check(account.configure(first.size() + last.size(), 1, 2).has_value(),
        "could not configure send bundle account");
  memory::unit_slot first_unit{account};
  memory::unit_slot last_unit{account};
  const std::array requests{
      memory::reserve_request{&first_unit, first, first.size()},
      memory::reserve_request{&last_unit, last, last.size()}};

  std::array<memory::reservation, 2> reservations;
  check(account.try_reserve(requests, reservations).has_value(),
        "could not reserve send bundle leases");
  std::array leases{
      *memory::const_buffer_lease::slice(reservations[0].materialize(), 0,
                                         first.size()),
      *memory::const_buffer_lease::slice(reservations[1].materialize(), 0,
                                         last.size()),
  };
  {
    result<send_bundle_result> rejected;
    auto invalid = execution::connect(
        send_bundle(producer, leases, {.prefer_zero_copy_send = true}),
        receiver<send_bundle_result>{&rejected});
    execution::start(invalid);

    drive(context, rejected);

    check(rejected.error &&
              rejected.error->code == std::errc::invalid_argument &&
              rejected.error->effects == io::effect_state::none,
          "bundle send accepted SEND_ZC");
  }
  {
    const std::array oversized{leases[0], leases[1], leases[0], leases[1],
                               leases[0]};

    result<send_bundle_result> rejected;
    auto invalid = execution::connect(send_bundle(producer, oversized),
                                      receiver<send_bundle_result>{&rejected});
    execution::start(invalid);

    drive(context, rejected);

    check(rejected.error &&
              rejected.error->code == std::errc::invalid_argument &&
              rejected.error->effects == io::effect_state::none,
          "oversized batch was not rejected before native commitment");
  }

  auto send = send_bundle(producer, leases);
  leases = {};

  check(!first_unit.idle() && !last_unit.idle(),
        "send bundle did not freeze the input leases");

  result<send_bundle_result> sent;
  auto sending =
      execution::connect(std::move(send), receiver<send_bundle_result>{&sent});

  result<> half_closed;
  auto shutting_down = execution::connect(
      shutdown_send(producer), receiver<std::monostate>{&half_closed});

  execution::start(sending);
  execution::start(shutting_down);

  drive(context, sent);

  drive(context, half_closed);

  check(sent.value && sent.value->bytes == first.size() + last.size() &&
            !sent.value->unsent_count && first_unit.idle() &&
            last_unit.idle() && half_closed.value,
        "send bundle did not retire both input leases with the full prefix");

  auto stream = run<receive_stream>(context, open_receive_stream(consumer));
  auto a = run<std::optional<received_chunk>>(context, next(stream));
  auto b = run<std::optional<received_chunk>>(context, next(stream));
  if (!a || !b) {
    std::fputs("bundle ended before delivering both slices\n", stderr);
    std::abort();
  }
  check(std::ranges::equal(a->bytes(), first) &&
            std::ranges::equal(b->bytes(), last),
        "bundle scatter was out of order or did not clip the final buffer");

  check(!run<std::optional<received_chunk>>(context, next(stream)),
        "bundle replayed bytes or lost clean EOF");
  run(context, close(stream));

  run(context, close(producer));

  run(context, close(listener));

  while (!context.try_close())
    context.run_one(linux_uring_context::clock::now());

  check(std::ranges::equal(a->bytes(), first) &&
            std::ranges::equal(b->bytes(), last),
        "bundle leases did not survive close and native teardown");

  return 0;
}

#if defined(SCHED_FLOW_TEST_BUNDLE_EVENTS) && defined(IORING_RECVSEND_BUNDLE)
void bundle_continuing_send(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto [sender, peer] =
      bundle_tcp(context, listener,
                 run<endpoint>(context, context.local_endpoint(listener)));

  constexpr std::size_t extent = 4096;

  std::array<std::byte, 3 * extent> input{};
  for (std::size_t i = 0; i != input.size(); ++i)
    input[i] = static_cast<std::byte>(i % 251);

  memory::root_account account;
  check(account.configure(input.size(), 1, 1).has_value(),
        "could not configure continuing batch account");
  memory::unit_slot unit{account};

  memory::reservation reserved;

  const memory::reserve_request request{&unit, input, input.size()};
  check(account.try_reserve(std::span{&request, 1}, std::span{&reserved, 1})
            .has_value(),
        "could not reserve continuing batch backing");

  std::array<memory::const_buffer_lease, 3> leases;

  auto backing = reserved.materialize();
  for (std::size_t i = 0; i != leases.size(); ++i)
    leases[i] = *memory::const_buffer_lease::slice(backing, i * extent, extent);

  backing.reset();

  auto send = send_bundle(sender, leases);
  leases = {};

  const auto previous_more = bundle_send_more;

  const auto previous_targets = bundle_send_targets;

  const auto previous_retired = traced_send.retired;

  continuing_lease = &unit;

  const auto sent = run<send_bundle_result>(context, std::move(send));

  continuing_lease = nullptr;

  check(sent.bytes == input.size() && !sent.unsent_count && unit.idle() &&
            bundle_send_more == previous_more + 1 &&
            bundle_send_targets == previous_targets + 1 &&
            traced_send.retired == previous_retired + 1 &&
            traced_send.last_published == 384 &&
            traced_send.last_removed == 384,
        "installed provider did not retire one continuing SEND in full");

  run(context, shutdown_send(sender));

  std::array<std::byte, input.size()> output{};
  check(
      run<io::transfer_result>(context, receive_exactly(peer, output)).bytes ==
              output.size() &&
          output == input,
      "continuing SEND lost or replayed bytes");
  check(run<io::transfer_result>(context, receive_some(peer, output)).end ==
            io::end_condition::end_of_stream,
        "continuing SEND left unconfirmed bytes");

  run(context, close(sender));

  run(context, close(peer));

  run(context, close(listener));
}

void bundle_partial_send(linux_uring_context &context) {
  auto listener = run<socket_handle>(context, context.listen(loopback, 4));
  auto [sender, peer] =
      bundle_tcp(context, listener,
                 run<endpoint>(context, context.local_endpoint(listener)));

  constexpr std::size_t extent = 65536;

  std::array<std::array<std::byte, extent>, 4> inputs;

  memory::root_account account;
  check(account.configure(extent * inputs.size(), 1, 1).has_value(),
        "could not configure short batch account");
  memory::unit_slot first{account}, second{account}, third{account},
      fourth{account};
  const std::array units{&first, &second, &third, &fourth};

  std::array<memory::const_buffer_lease, inputs.size()> leases;

  for (std::size_t n = 0; n != inputs.size(); ++n) {
    inputs[n].fill(static_cast<std::byte>(n + 11));

    memory::reservation reserved;

    const memory::reserve_request request{units[n], inputs[n], extent};
    check(account.try_reserve(std::span{&request, 1}, std::span{&reserved, 1})
              .has_value(),
          "could not reserve short batch input");
    leases[n] =
        *memory::const_buffer_lease::slice(reserved.materialize(), 0, extent);
  }

  auto send = send_bundle(sender, leases);
  leases = {};
  constrain_next_bundle_send = true;

  auto sent = run<send_bundle_result>(context, std::move(send));

  check(!constrain_next_bundle_send && sent.bytes > 0 && sent.bytes < extent &&
            sent.unsent_count == inputs.size() &&
            traced_send.last_published == 512 &&
            traced_send.last_removed == 256,
        "bounded socket did not produce the expected short final SEND");

  check(sent.unsent[0].bytes().data() == inputs[0].data() + sent.bytes &&
            sent.unsent[0].bytes().size() == extent - sent.bytes,
        "short SEND exposed the wrong partial suffix");
  for (std::size_t i = 1; i < inputs.size(); ++i)
    check(sent.unsent[i].bytes().data() == inputs[i].data() &&
              sent.unsent[i].bytes().size() == extent,
          "unsent lease disappeared from the frozen batch");

  run(context, shutdown_send(sender));

  std::array<std::byte, extent> output{};
  const auto prefix = std::span{output}.first(sent.bytes);
  check(
      run<io::transfer_result>(context, receive_exactly(peer, prefix)).bytes ==
              sent.bytes &&
          std::ranges::equal(prefix, std::span{inputs[0]}.first(sent.bytes)),
      "peer did not receive the confirmed short prefix");
  check(run<io::transfer_result>(context, receive_some(peer, output)).end ==
            io::end_condition::end_of_stream,
        "short send replayed or sent an unconfirmed suffix");

  run(context, close(sender));

  run(context, close(peer));

  run(context, close(listener));

  for (auto *unit : units)
    check(!unit->idle(), "suffix ownership did not survive socket close");

  sent = {};

  for (auto *unit : units)
    check(unit->idle(), "releasing suffix did not return a lease");
}
#endif
} // namespace

int main(int argc, char **argv) try {
  const bool multishot = argc == 2 && std::string_view(argv[1]) == "multishot";

  const bool incremental =
      argc == 2 && std::string_view(argv[1]) == "incremental";
  if (multishot || incremental) {
    const auto requested = incremental ? receive_profile::incremental_multishot
                                       : receive_profile::multishot;
    auto opened =
        linux_uring_context::start_development_receive_probe(requested);
    check(opened.has_value(), "optional receive probe prevented NET startup");

    const auto selected = (**opened).receive_stream_profile();
    if (selected == receive_profile::one_shot)
      return 77;

    check(selected == requested, "NET selected a different receive profile");

    auto udp = run<socket_handle>(
        **opened, (**opened).make_udp_socket(address_family::ipv4));

    result<receive_stream> invalid;
    auto opening = execution::connect(open_receive_stream(udp),
                                      receiver<receive_stream>{&invalid});
    execution::start(opening);

    drive(**opened, invalid);

    check(invalid.error && invalid.error->code == std::errc::not_connected,
          "the experimental profile accepted a UDP socket");

    run(**opened, close(udp));
    if (incremental) {
      incremental_fragments(**opened);
      incremental_reuse_after_cancel(**opened);
    } else {
      stream_leases_bound_buffer_reuse(**opened);
    }

    auto retained = tcp_streams(**opened);
    opened->reset();

    check(retained.bytes().size() == 1 &&
              retained.bytes().front() == std::byte{1},
          "context retirement invalidated a multishot slice");

    return 0;
  }
  if ((argc == 2 || argc == 4) && std::string_view(argv[1]) == "direct") {
    if (argc == 4) {
      check(!linux_uring_context::start_direct_accept("incorrect", argv[3]),
            "direct accept admitted a mismatched release");
      check(!linux_uring_context::start_direct_accept(argv[2], "incorrect"),
            "direct accept admitted a mismatched build");
    }

    constexpr auto pinned_direct =
        std::identity{}(&linux_uring_context::start_direct_accept);
    auto context =
        argc == 4
            ? pinned_direct(argv[2], argv[3])
            : linux_uring_context::start_direct_accept_with_capabilities();
    if (!context) {
      std::fprintf(stderr, "DIRECT startup: %s (%d)\n",
                   context.error().message().c_str(), context.error().value());
      return 1;
    }
    tcp(**context);
    queued_one_shot(**context);
    direct_accept(**context);

    return 0;
  }
  const bool pinned_bundle =
      argc == 4 && std::string_view(argv[1]) == "pinned-bundle";
  const bool capability_bundle =
      argc == 2 && std::string_view(argv[1]) == "segmented-bundle";
  const bool segmented = pinned_bundle || capability_bundle;
  if ((argc == 2 && std::string_view(argv[1]) == "bundle") || segmented) {
    if (pinned_bundle) {
      auto mismatch = linux_uring_context::start_bundle_qualification_probe(
          argv[2], "foreign kernel build");
      check(!mismatch && mismatch.error() == std::errc::operation_not_supported,
            "named bundle probe accepted a mismatched kernel build");

      auto release = linux_uring_context::start_bundle_qualification_probe(
          "unqualified kernel release", argv[3]);
      check(!release && release.error() == std::errc::operation_not_supported,
            "named bundle probe accepted a mismatched kernel release");
    }

    auto context = pinned_bundle
                       ? linux_uring_context::start_bundle_qualification_probe(
                             argv[2], argv[3])
                   : capability_bundle
                       ? linux_uring_context::start_bundle()
                       : linux_uring_context::start_development_bundle_probe();
    if (!context) {
      std::fprintf(stderr, "bundle probe: %s\n",
                   context.error().message().c_str());
      return 1;
    }
#if defined(SCHED_FLOW_TEST_BUNDLE_EVENTS) && defined(IORING_RECVSEND_BUNDLE)
    trace_bundles = true;

    if (segmented) {
      bundle_continuing_send(**context);
      bundle_partial_send(**context);
    }
#endif
    const auto result = exercise_bundles(**context);
#if defined(SCHED_FLOW_TEST_BUNDLE_EVENTS) && defined(IORING_RECVSEND_BUNDLE)
    if (result == 0) {
      const auto expected_targets = segmented ? 3U : 1U;
      check(bundle_send_targets == expected_targets &&
                bundle_send_final == expected_targets &&
                bundle_receive_scatter == 1,
            "bundle did not submit and retire the expected targets");
      std::printf("observed: SEND continuation=%u final=%u, RECV scatter=%u\n",
                  bundle_send_more, bundle_send_final, bundle_receive_scatter);
    }
#endif
    return segmented && result == 77 ? 1 : result;
  }
  const bool pinned = argc == 4 && std::string_view(argv[1]) == "pinned";
  if (argc != 1 && !pinned) {
    std::fputs("usage: net-consumer [bundle | pinned RELEASE BUILD | "
               "pinned-bundle RELEASE BUILD]\n",
               stderr);
    return 2;
  }
  constexpr auto pinned_start = &linux_uring_context::start;
  auto opened = pinned ? pinned_start(argv[2], argv[3])
                       : linux_uring_context::start_with_capabilities();
  if (!opened) {
    std::fprintf(stderr, "%s ring startup: %s\n",
                 pinned ? "pinned" : "capability-only",
                 opened.error().message().c_str());
    return 1;
  }
  check(!(**opened).zero_copy_send_enabled(),
        "default startup enabled experimental SEND_ZC");
  check((**opened).receive_stream_profile() == receive_profile::one_shot,
        "default startup enabled experimental multishot receive");
  {
    auto listener =
        run<socket_handle>(**opened, (**opened).listen(loopback, 4));

    result<direct_accept_result> incoming;
    auto disabled = execution::connect(
        accept_direct(listener), receiver<direct_accept_result>{&incoming});
    execution::start(disabled);

    drive(**opened, incoming);

    check(incoming.error && incoming.error->code == std::errc::not_supported &&
              incoming.error->effects == io::effect_state::none,
          "default startup permitted a direct accept");

    run(**opened, close(listener));
  }

  disabled_bundle_rejects_before_send(**opened);
  tcp(**opened, true); // A preference falls back when the context is disabled.
  queued_one_shot(**opened);
  stream_queued_data_precedes_reset(**opened);
  stream_leases_bound_buffer_reuse(**opened);
  auto retained = tcp_streams(**opened);
  udp_and_stop(**opened);
  close_during_remote_stop_callback(**opened);
  close_quota_is_reserved_at_connection(**opened);
  auto idle = run<socket_handle>(
      **opened, (**opened).make_tcp_socket(address_family::ipv4));
  auto listener = run<socket_handle>(**opened, (**opened).listen(loopback, 4));
  auto stream = run<accept_stream>(**opened, open_accept_stream(listener));

  result<std::optional<accepted_socket>> next_on_shutdown;
  auto pending = execution::connect(
      next(stream),
      receiver<std::optional<accepted_socket>>{&next_on_shutdown});
  execution::start(pending);

  (**opened).run_one(linux_uring_context::clock::now());

  check(!next_on_shutdown.ready(),
        "idle accept stream did not wait for a peer");

  result<> late;
  auto after_exit =
      execution::connect(close(idle), receiver<std::monostate>{&late});

  while (!(**opened).try_close()) {
    (**opened).run_one(linux_uring_context::clock::now());
  }

  check(next_on_shutdown.value && !*next_on_shutdown.value,
        "context shutdown did not retire an outstanding stream next");

  inplace_stop_source stop_after_shutdown;

  result<std::optional<accepted_socket>> next_after_shutdown;
  auto too_late = execution::connect(
      next(stream), receiver<std::optional<accepted_socket>>{
                        &next_after_shutdown, stop_after_shutdown.get_token()});
  execution::start(too_late);

  check(next_after_shutdown.error &&
            next_after_shutdown.error->stop == io::stop_reason::shutdown,
        "next after context shutdown did not complete with shutdown error");

  opened->reset();

  check(retained.bytes().size() == 1 &&
            retained.bytes().front() == std::byte{1},
        "context teardown invalidated a delivered chunk");

  execution::start(after_exit);

  check(late.value.has_value(),
        "retired close did not resolve after owner exit");

  if (!pinned) {
    auto experimental =
        linux_uring_context::start_development_zero_copy_probe();
    check(experimental.has_value(), "optional send probe prevented startup");
    tcp(**experimental, true);
    auto experimental_chunk = tcp_streams(**experimental);
    experimental->reset();

    check(experimental_chunk.bytes().size() == 1 &&
              experimental_chunk.bytes().front() == std::byte{1},
          "SEND_ZC context teardown invalidated a delivered receive chunk");
  }

  std::printf(
      "NET TCP/UDP loopback, one-shot streams and shutdown passed (%s)\n",
      pinned ? "named" : "development");
} catch (std::exception const &error) {
  std::fprintf(stderr, "public NET consumer: %s\n", error.what());
  return 1;
}

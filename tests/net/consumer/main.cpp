#include <sched-flow/linux_uring/net.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <list>
#include <optional>
#include <thread>
#include <utility>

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

struct held_removal {
  std::atomic<bool> entered{};
  std::atomic<bool> release{};
};

struct delayed_token {
  template <class Callback> struct callback_type {
    explicit callback_type(delayed_token token, Callback) noexcept
        : gate(token.gate) {}
    ~callback_type() {
      gate->entered.store(true, std::memory_order_release);
      gate->release.wait(false, std::memory_order_acquire);
    }
    held_removal *gate;
  };
  held_removal *gate{};
  bool stop_possible() const noexcept { return true; }
  bool stop_requested() const noexcept { return false; }
  bool operator==(delayed_token const &) const noexcept = default;
};

void close_with_delayed_operation_terminal(linux_uring_context &context) {
  auto socket = run<socket_handle>(
      context, context.make_udp_socket(address_family::ipv4));
  run(context, context.bind(socket, loopback));
  std::array<std::byte, 1> buffer{};
  result<datagram_result> read;
  held_removal gate;
  auto waiting = execution::connect(
      receive_from(socket, buffer),
      receiver<datagram_result, delayed_token>{&read, {&gate}});
  execution::start(waiting);
  context.run_one(linux_uring_context::clock::now());
  inplace_stop_source stop;
  check(stop.request_stop(), "could not prepare pre-stopped close token");
  result<> first, second;
  auto a = execution::connect(
      close(socket), receiver<std::monostate>{&first, stop.get_token()});
  auto b = execution::connect(
      close(socket), receiver<std::monostate>{&second, stop.get_token()});
  std::atomic<bool> start_close{};
  std::jthread remote([&] {
    start_close.wait(false, std::memory_order_acquire);
    execution::start(b);
  });
  start_close.store(true, std::memory_order_release);
  start_close.notify_one();
  execution::start(a);
  remote.join();
  check(!first.ready() && !second.ready(),
        "started close was rejected or released before pending I/O retired");
  drive(context, first);
  drive(context, second);
  check(first.value && second.value && !first.stopped && !second.stopped,
        "close waiters did not share the successful cleanup result");
  // Hold the independent read receiver's stop-callback retirement; close
  // only depends on the native operation and buffer access having retired.
  check(!read.ready(), "held stop callback did not delay its own terminal");
  gate.release.store(true, std::memory_order_release);
  gate.release.notify_one();
  drive(context, read);
  check(gate.entered.load(std::memory_order_acquire) &&
            (read.stopped ||
             (read.error && read.error->stop == io::stop_reason::shutdown)),
        "socket close did not retire the cancelled operation safely");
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
} // namespace

int main() try {
  auto opened = linux_uring_context::start_development_probe();
  if (!opened) {
    std::fprintf(stderr, "development ring startup: %s\n",
                 opened.error().message().c_str());
    return 1;
  }
  check(!(**opened).zero_copy_send_enabled(),
        "default development probe enabled experimental SEND_ZC");
  tcp(**opened, true); // A preference falls back when the context is disabled.
  udp_and_stop(**opened);
  close_with_delayed_operation_terminal(**opened);
  close_quota_is_reserved_at_connection(**opened);
  auto idle = run<socket_handle>(
      **opened, (**opened).make_tcp_socket(address_family::ipv4));
  result<> late;
  auto after_exit =
      execution::connect(close(idle), receiver<std::monostate>{&late});
  while (!(**opened).try_close()) {
    (**opened).run_one(linux_uring_context::clock::now());
  }
  opened->reset();
  execution::start(after_exit);
  check(late.value.has_value(),
        "retired close did not resolve after owner exit");
  auto experimental = linux_uring_context::start_development_zero_copy_probe();
  check(experimental.has_value(), "optional send probe prevented startup");
  tcp(**experimental, true);
} catch (std::exception const &error) {
  std::fprintf(stderr, "public NET consumer: %s\n", error.what());
  return 1;
}

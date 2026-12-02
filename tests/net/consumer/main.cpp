#include <sched-flow/linux_uring/net.hpp>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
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

struct environment {
  inplace_stop_token token;
  auto query(get_stop_token_t) const noexcept -> inplace_stop_token {
    return token;
  }
};

template <class T> struct receiver {
  using receiver_concept = execution::receiver_t;
  result<T> *state;
  inplace_stop_token token{};
  auto get_env() const noexcept -> environment { return {token}; }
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

void tcp(linux_uring_context &context) {
  auto listener = context.listen(loopback, 4).value();
  auto client = context.make_tcp_socket(address_family::ipv4).value();
  result<accepted_socket> incoming;
  auto accept_state = execution::connect(accept(listener),
                                         receiver<accepted_socket>{&incoming});
  execution::start(accept_state);
  run(context, connect(client, context.local_endpoint(listener).value()));
  drive(context, incoming);
  if (!incoming.value) {
    std::fputs("one-shot accept did not return a socket\n", stderr);
    std::abort();
  }
  auto server = std::move(*incoming.value);
  check(server.peer == context.local_endpoint(client).value(),
        "accepted peer did not match client");
  run(context, close(listener));

  std::array input{std::byte{1}, std::byte{2}, std::byte{3}};
  std::array<std::byte, 3> buffer{};
  check(run<io::transfer_result>(context, send_all(client, input)).bytes ==
            input.size(),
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
  check(run<io::transfer_result>(context, receive_some(client, buffer)).bytes >
            0,
        "reverse data did not reach client");
  run(context, close(server.socket));
  run(context, close(client));
}

void udp_and_stop(linux_uring_context &context) {
  auto sender = context.make_udp_socket(address_family::ipv4).value();
  auto receiver_socket = context.make_udp_socket(address_family::ipv4).value();
  context.bind(receiver_socket, loopback).value();
  auto target = context.local_endpoint(receiver_socket).value();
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
} // namespace

int main() try {
  auto opened = linux_uring_context::start_development_probe();
  if (!opened) {
    std::fprintf(stderr, "development ring startup: %s\n",
                 opened.error().message().c_str());
    return 1;
  }
  tcp(**opened);
  udp_and_stop(**opened);
  while (!(**opened).try_close()) {
    (**opened).run_one(linux_uring_context::clock::now());
  }
} catch (std::exception const &error) {
  std::fprintf(stderr, "public NET consumer: %s\n", error.what());
  return 1;
}

#include "replay.hpp"

#include <sched-flow/linux_uring/net.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <variant>

namespace replay {
namespace {
namespace sf = sched_flow;
namespace ex = sf::execution;
namespace net = sf::net;

constexpr net::ipv4_address loopback{{127, 0, 0, 1}};
constexpr std::size_t chunk_capacity = 4096;
constexpr std::size_t provider_buffers = 8; // Public ordinary-stream bound.
constexpr std::size_t frame_bytes = 257;
using frame = std::array<std::byte, frame_bytes>;

auto make_frame(std::uint32_t seed, std::size_t id) -> frame {
  frame bytes{};

  bytes[0] = static_cast<std::byte>(id);
  for (std::size_t i = 1; i < bytes.size(); ++i)
    bytes[i] = static_cast<std::byte>(
        (seed + 67 * id + 31 * i + 13 * (i >> 4U)) & 255U);

  return bytes;
}

template <typename T> struct completion {
  std::optional<T> value;
  std::optional<sf::io::io_error> error;
  clock::time_point called{};
  bool stopped{};
};

template <typename T> struct receiver {
  using receiver_concept = ex::receiver_t;
  completion<T> *result;

  auto get_env() const noexcept -> ex::empty_env { return {}; }
  void set_value(T value) && noexcept {
    result->called = clock::now();
    result->value.emplace(std::move(value));
  }
  void set_value() && noexcept
    requires std::same_as<T, std::monostate>
  {
    result->called = clock::now();
    result->value.emplace();
  }
  void set_error(sf::io::io_error error) && noexcept {
    result->error = error;
    result->called = clock::now();
  }
  void set_stopped() && noexcept {
    result->stopped = true;
    result->called = clock::now();
  }
};

template <typename T = std::monostate>
auto run(net::linux_uring_context &context, auto sender,
         clock::time_point limit) -> completion<T> {
  completion<T> result;

  auto work = ex::connect(std::move(sender), receiver<T>{&result});
  ex::start(work);
  while (result.called == clock::time_point{}) {
    require(clock::now() < limit, "TCP sender did not retire");
    context.run_one(std::min(limit, clock::now() + 5ms));
  }
  if (result.error)
    fail("TCP product operation failed: operation=" +
         std::to_string(static_cast<unsigned>(result.error->operation)) +
         " code=" + std::to_string(result.error->code.value()) +
         " confirmed=" + std::to_string(result.error->confirmed_bytes));

  require(result.value.has_value() && !result.stopped,
          "TCP sender did not deliver a value");

  return result;
}

auto connect_peer(std::uint16_t port) -> descriptor {
  descriptor fd(
      ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  require(fd.get() >= 0, "could not create process-owned TCP producer");

  const int requested_send_buffer = 64 * 1024;

  const int nodelay = 1;
  require(::setsockopt(fd.get(), SOL_SOCKET, SO_SNDBUF, &requested_send_buffer,
                       sizeof(requested_send_buffer)) == 0 &&
              ::setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay,
                           sizeof(nodelay)) == 0,
          "could not configure TCP producer");
  sockaddr_in target{};
  target.sin_family = AF_INET;
  target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  target.sin_port = htons(port);
  if (::connect(fd.get(), reinterpret_cast<sockaddr *>(&target),
                sizeof(target)) < 0) {
    require(errno == EINPROGRESS, "loopback connect failed");
    pollfd ready{fd.get(), POLLOUT, 0};
    int error{};

    socklen_t size = sizeof(error);
    require(::poll(&ready, 1, 2000) == 1 &&
                ::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &size) ==
                    0 &&
                error == 0,
            "loopback connect did not complete");
  }
  return fd;
}

struct chunk_record {
  stamp next_started;
  stamp delivered;
  std::size_t bytes;
  stamp returned{absent};
};

struct frame_reader {
  frame bytes{};
  std::size_t used{};
  std::optional<std::size_t> previous;

  void consume(std::span<std::byte const> incoming, fixture &input) {
    while (!incoming.empty()) {
      const auto count = std::min(bytes.size() - used, incoming.size());
      std::ranges::copy(incoming.first(count), bytes.begin() + used);
      incoming = incoming.subspan(count);

      used += count;
      if (used == bytes.size()) {
        const auto id = std::to_integer<std::size_t>(bytes.front());
        require(id < input.offers.size() && (!previous || id > *previous) &&
                    bytes == make_frame(input.seed, id),
                "TCP frame had invalid bytes, ID, or order");
        input.offers[id].delivery = input.now();
        previous = id;
        used = 0;
      }
    }
  }
};
} // namespace

void tcp(fixture &input, bool multishot) {
  const auto requested = multishot ? net::receive_profile::multishot
                                   : net::receive_profile::one_shot;

  auto context =
      net::linux_uring_context::start_development_receive_probe(requested);
  if (!context)
    fail("ordinary TCP startup failed: " + context.error().message());

  const auto actual = (*context)->receive_stream_profile();
  require(actual == net::receive_profile::one_shot || actual == requested,
          "TCP selected an unexpected backend");

  const auto setup = clock::now() + 3s;
  auto listener = run<net::socket_handle>(
      **context, (*context)->listen({loopback, 0}, 1), setup);
  auto local = run<net::endpoint>(
      **context, (*context)->local_endpoint(*listener.value), setup);

  require(local.value->ipv4() && *local.value->ipv4() == loopback &&
              local.value->port() != 0,
          "TCP listener is not private IPv4 loopback");
  auto peer = connect_peer(local.value->port());

  auto incoming =
      run<net::accepted_socket>(**context, net::accept(*listener.value), setup);

  sockaddr_in peer_address{};

  socklen_t peer_size = sizeof(peer_address);
  require(::getsockname(peer.get(), reinterpret_cast<sockaddr *>(&peer_address),
                        &peer_size) == 0 &&
              incoming.value->peer ==
                  net::endpoint{loopback, ntohs(peer_address.sin_port)},
          "accepted TCP peer does not belong to this replay");

  static_cast<void>(run(**context, net::close(*listener.value), setup));
  auto stream = run<net::receive_stream>(
      **context, net::open_receive_stream(incoming.value->socket), setup);

  int send_buffer{};

  socklen_t socklen = sizeof(send_buffer);
  require(::getsockopt(peer.get(), SOL_SOCKET, SO_SNDBUF, &send_buffer,
                       &socklen) == 0,
          "could not read TCP producer buffer capacity");

  std::vector<chunk_record> chunks;

  const auto byte_limit = input.offers.size() * frame_bytes;
  chunks.reserve(
      byte_limit); // An observed nonempty chunk consumes at least one byte.
  std::optional<net::received_chunk> held;

  std::array<std::byte, chunk_capacity> held_bytes;

  std::size_t received{}, peak_leases{};

  stamp half_close_start{absent}, half_closed{absent};

  input.origin = clock::now() + 10ms;
  std::jthread producer([&] {
    produce(input, [&](std::size_t id, offer &item) {
      const auto bytes = make_frame(input.seed, id);
      item.send_start = input.now();
      const auto sent = ::send(peer.get(), bytes.data(), bytes.size(),
                               MSG_DONTWAIT | MSG_NOSIGNAL);
      const auto send_error = sent < 0 ? errno : 0;
      const auto returned = input.now();
      if (sent == static_cast<ssize_t>(bytes.size())) {
        item.accept = returned;
        item.confirmed = bytes.size();
      } else if (send_error == EAGAIN || send_error == EWOULDBLOCK ||
                 send_error == EINTR) {
        item.error = send_error;
        item.reject = returned;
      } else {
        // A partial frame can corrupt framing for later offers. Do not retry
        // or silently reclassify the committed prefix as a no-effect reject.
        fail("TCP producer did not write a whole frame: send return=" +
             std::to_string(sent) + " errno=" + std::to_string(send_error));
      }
    });
    half_close_start = input.now();
    require(::shutdown(peer.get(), SHUT_WR) == 0,
            "TCP producer could not half-close");
    half_closed = input.now();
  });

  frame_reader reader;

  stamp eof{};

  for (;;) {
    const auto next_started = input.now();
    auto result = run<std::optional<net::received_chunk>>(
        **context, net::next(*stream.value, {.deadline = input.limit()}),
        input.limit());

    if (!*result.value) {
      eof = input.at(result.called);
      break;
    }

    auto &chunk = **result.value;

    const auto bytes = chunk.bytes();
    require(!bytes.empty() && bytes.size() <= chunk_capacity &&
                bytes.size() <= byte_limit - received,
            "TCP returned bytes outside the fixture bounds");
    received += bytes.size();
    chunks.push_back({next_started, input.at(result.called), bytes.size()});

    peak_leases = std::max(peak_leases, held ? 2UL : 1UL);

    reader.consume(bytes, input);
    if (!held) {
      std::ranges::copy(bytes, held_bytes.begin());

      held.emplace(std::move(chunk));
    }

    result.value.reset();

    if (chunks.size() != 1)
      chunks.back().returned = input.now();
  }

  require(reader.used == 0, "TCP EOF cut a frame short");

  producer.join();

  require(::close(peer.release()) == 0,
          "could not close TCP producer descriptor");

  const auto peer_closed = input.now();

  std::size_t frames{};

  for (auto const &item : input.offers) {
    const bool delivered = item.delivery != absent;
    require(delivered == (item.confirmed == frame_bytes),
            "TCP send and frame receipt disagree");
    frames += delivered;
  }

  require(received == frames * frame_bytes,
          "TCP byte accounting did not reconcile");

  const auto sticky_eof = run<std::optional<net::received_chunk>>(
      **context, net::next(*stream.value), input.limit());

  require(!*sticky_eof.value, "TCP EOF was not sticky");

  const auto close_started = input.now();
  const auto closed = run(**context, net::close(*stream.value), input.limit());
  stream.value.reset();

  incoming.value.reset();

  while (!(*context)->try_close()) {
    require(clock::now() < input.limit(), "TCP context did not retire");
    (*context)->run_one(std::min(input.limit(), clock::now() + 5ms));
  }

  context->reset();

  const auto retired = input.now();

  if (held) {
    require(std::ranges::equal(held->bytes(), std::span{held_bytes}.first(
                                                  chunks.front().bytes)),
            "retained TCP chunk changed across context teardown");
    held.reset();

    chunks.front().returned = input.now();
  }

  const auto profile_name = [](net::receive_profile mode) {
    return mode == net::receive_profile::one_shot ? "one-shot" : "multishot";
  };
  std::cout << ",\"requested_backend\":\"" << profile_name(requested)
            << "\",\"actual_backend\":\"" << profile_name(actual)
            << "\",\"fallback\":" << (actual == requested ? "false" : "true")
            << ",\"frame_bytes\":" << frame_bytes
            << ",\"verified_frames\":" << frames
            << ",\"received_bytes\":" << received
            << ",\"wire_offer_capacity_bytes\":" << byte_limit
            << ",\"producer_socket_send_buffer_bytes\":" << send_buffer
            << ",\"provider_buffer_entries\":" << provider_buffers
            << ",\"provider_buffer_entry_bytes\":" << chunk_capacity
            << ",\"peak_application_chunk_leases\":" << peak_leases
            << ",\"half_close_start_ns\":" << half_close_start
            << ",\"half_close_return_ns\":" << half_closed
            << ",\"producer_close_ns\":" << peer_closed << ",\"eof_ns\":" << eof
            << ",\"sticky_eof_ns\":" << input.at(sticky_eof.called)
            << ",\"stream_close_start_ns\":" << close_started
            << ",\"stream_close_callback_ns\":" << input.at(closed.called)
            << ",\"context_retired_ns\":" << retired << ",\"chunks\":[";

  for (std::size_t id = 0; id != chunks.size(); ++id) {
    auto const &chunk = chunks[id];
    std::cout << (id ? ",{" : "{") << "\"id\":" << id
              << ",\"bytes\":" << chunk.bytes
              << ",\"next_start_ns\":" << chunk.next_started
              << ",\"delivered_ns\":" << chunk.delivered
              << ",\"lease_return_ns\":" << chunk.returned << '}';
  }

  std::cout << ']';
}
} // namespace replay

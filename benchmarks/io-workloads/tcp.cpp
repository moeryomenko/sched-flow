#include "replay.hpp"
#include "vector_service.hpp"

#include <sched-flow/hosted.hpp>
#include <sched-flow/linux_uring/net.hpp>
#include <sched-flow/memory/resource.hpp>
#include <sched-flow/sync_wait.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <time.h>
#include <variant>

namespace replay {
namespace {
namespace sf = sched_flow;
namespace ex = sf::execution;
namespace net = sf::net;

constexpr net::ipv4_address loopback{{127, 0, 0, 1}};
constexpr std::size_t chunk_capacity = 4096;
constexpr std::size_t provider_buffers = 8; // Public ordinary-stream bound.
void make_frame(std::span<std::byte> bytes, std::uint32_t seed,
                std::size_t id) {
  bytes[0] = static_cast<std::byte>(id);
  for (std::size_t i = 1; i < bytes.size(); ++i)
    bytes[i] = static_cast<std::byte>(
        (seed + 67 * id + 31 * i + 13 * (i >> 4U)) & 255U);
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

struct stop_receiver : receiver<std::optional<net::received_chunk>> {
  struct environment {
    sf::inplace_stop_token token;
    auto query(sf::get_stop_token_t) const noexcept { return token; }
  };
  environment env;
  auto get_env() const noexcept -> environment { return env; }
};

struct cancellation {
  stamp pending_ns;
  stamp stop_to_callback_ns;
};

auto cancel_pending_next(net::linux_uring_context &context,
                         net::receive_stream const &stream) -> cancellation {
  completion<std::optional<net::received_chunk>> result;

  sf::inplace_stop_source source;
  auto work = ex::connect(net::next(stream),
                          stop_receiver{{&result}, {source.get_token()}});

  const auto started = clock::now();

  ex::start(work);

  context.run_one(started + 1ms);

  require(result.called == clock::time_point{},
          "TCP receive retired before cancellation request");

  const auto requested = clock::now();

  require(source.request_stop(), "TCP receive cancellation request failed");

  const auto limit = requested + 2s;
  while (result.called == clock::time_point{}) {
    require(clock::now() < limit, "TCP canceled receive did not retire");
    context.run_one(std::min(limit, clock::now() + 5ms));
  }

  require(result.stopped && !result.value && !result.error,
          "TCP pending receive did not deliver stopped");

  return {std::chrono::duration_cast<ns>(requested - started).count(),
          std::chrono::duration_cast<ns>(result.called - requested).count()};
}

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

void drain_context(net::linux_uring_context &context, clock::time_point limit) {
  while (!context.try_close()) {
    require(clock::now() < limit, "TCP context did not retire");
    context.run_one(std::min(limit, clock::now() + 5ms));
  }
}

struct chunk_record {
  stamp next_started;
  stamp delivered;
  std::size_t bytes;
  stamp returned{absent};
};

constexpr std::size_t rpc_bytes = 64;

bool vector_request(service_profile mode, std::size_t id) {
  return mode == service_profile::vector ||
         (mode == service_profile::mixed && id % 2 != 0);
}

std::size_t wire_frame_size(service_profile mode, std::size_t id,
                            std::size_t maximum) {
  return mode == service_profile::mixed && !vector_request(mode, id) ? rpc_bytes
                                                                     : maximum;
}

struct frame_reader {
  frame_reader(std::size_t size, service_profile profile)
      : bytes(size), expected(size), mode(profile) {}
  std::vector<std::byte> bytes, expected;
  std::size_t used{}, needed{};
  service_profile mode;
  std::optional<std::size_t> previous;

  void consume(std::span<std::byte const> incoming, fixture &input,
               auto completed) {
    while (!incoming.empty()) {
      if (!used)
        needed = wire_frame_size(
            mode, std::to_integer<std::size_t>(incoming.front()), bytes.size());

      const auto count = std::min(needed - used, incoming.size());
      std::ranges::copy(incoming.first(count), bytes.begin() + used);
      incoming = incoming.subspan(count);

      used += count;
      if (used == needed) {
        const auto id = std::to_integer<std::size_t>(bytes.front());
        auto const message = std::span<const std::byte>{bytes}.first(needed);
        auto const reference = std::span{expected}.first(needed);
        make_frame(reference, input.seed, id);
        require(id < input.offers.size() && (!previous || id > *previous) &&
                    std::ranges::equal(message, reference),
                "TCP frame had invalid bytes, ID, or order");
        input.offers[id].delivery = input.now();
        completed(message);
        previous = id;
        used = 0;
      }
    }
  }
};

using rpc_frame = std::array<std::byte, rpc_bytes>;

struct rpc_service {
  ex::fixed_thread_pool pool{1, 4};
  std::shared_ptr<sf::memory::scheduler_resource> memory =
      sf::memory::make_scheduler_resource();
  std::size_t allocations{};

  auto transform(std::span<const std::byte> request, clock::time_point limit)
      -> rpc_frame {
    for (;;) {
      require(clock::now() < limit, "RPC task submission timed out");
      try {
        auto operation = ex::then(ex::schedule(pool.get_scheduler()), [&] {
          auto *bytes = static_cast<std::byte *>(
              memory->try_allocate(rpc_bytes, alignof(std::max_align_t)));
          require(bytes && memory->origin(bytes) ==
                               sf::memory::allocation_origin::slab,
                  "RPC task could not allocate a slab response");

          rpc_frame response;

          std::ranges::copy(request, bytes);
          for (std::size_t i = 1; i < rpc_bytes; ++i)
            bytes[i] ^= std::byte{0x5a};

          std::ranges::copy_n(bytes, rpc_bytes, response.begin());
          memory->deallocate(bytes, rpc_bytes, alignof(std::max_align_t));

          return response;
        });
        auto result = sf::this_thread::sync_wait(std::move(operation));
        require(result.has_value(), "RPC task stopped");

        ++allocations;

        return std::get<0>(*result);
      } catch (ex::fixed_pool_error error) {
        require(error == ex::fixed_pool_error::busy ||
                    error == ex::fixed_pool_error::queue_full,
                "RPC scheduler rejected work");

        std::this_thread::yield();
      }
    }
  }
};

void read_rpc_responses(int fd, fixture &input,
                        const std::atomic_size_t &responses,
                        std::size_t frame_bytes, service_profile mode) {
  std::vector<std::byte> frame(frame_bytes), expected(frame_bytes);
  std::size_t used = 0, previous = 0, needed = frame_bytes;

  std::size_t verified = 0;
  while (verified != responses.load(std::memory_order_acquire)) {
    require(clock::now() < input.limit(), "RPC response read timed out");

    const auto next =
        !used && mode == service_profile::mixed ? 1 : needed - used;
    const auto bytes = ::recv(fd, frame.data() + used, next, MSG_DONTWAIT);
    if (bytes > 0) {
      if (!used)
        needed = wire_frame_size(mode, std::to_integer<std::size_t>(frame[0]),
                                 frame_bytes);

      used += static_cast<std::size_t>(bytes);
      if (used == needed) {
        const auto id = std::to_integer<std::size_t>(frame[0]);
        require(id < input.offers.size() && (!verified || id > previous),
                "service response identity or order mismatch");

        auto const reference = std::span{expected}.first(needed);

        make_frame(reference, input.seed, id);
        for (auto &value : reference.subspan(1))
          if (vector_request(mode, id))
            value = static_cast<std::byte>(
                (2 * std::to_integer<unsigned>(value) + 1) & 255U);
          else
            value ^= std::byte{0x5a};

        require(std::ranges::equal(std::span{frame}.first(needed), reference),
                "service response payload mismatch");

        input.offers[id].response = input.now();
        previous = id;
        ++verified;
        used = 0;
      }
    } else {
      require(bytes < 0 &&
                  (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR),
              "RPC response socket read failed");
      pollfd ready{fd, POLLIN, 0};
      const auto waited = ::poll(&ready, 1, 1);
      require(waited >= 0 || errno == EINTR, "RPC peer poll failed");
    }
  }
  require(used == 0, "partial RPC response at drain");
}

void finish_partial_frame(int fd, std::span<std::byte const> bytes,
                          clock::time_point limit, std::size_t &waits) {
  while (!bytes.empty()) {
    require(clock::now() < limit, "TCP partial frame completion timed out");
    const auto sent =
        ::send(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
    if (sent > 0) {
      bytes = bytes.subspan(static_cast<std::size_t>(sent));
      continue;
    }
    require(sent < 0 &&
                (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR),
            "TCP partial frame could not be completed");
    if (errno == EINTR)
      continue;
    ++waits;
    pollfd ready{fd, POLLOUT, 0};
    const auto result = ::poll(&ready, 1, 1);
    require(result >= 0 || errno == EINTR, "TCP producer poll failed");
  }
}
} // namespace

auto tcp_feature_probe(std::string_view arm) -> int {
  const bool direct = arm == "direct-accept-probe";

  auto opened =
      direct ? net::linux_uring_context::start_direct_accept_with_capabilities()
             : net::linux_uring_context::start_development_zero_copy_probe();
  if (!opened || (!direct && !(*opened)->zero_copy_send_enabled())) {
    std::cout << "{\"schema_version\":1,\"execution_mode\":\"diagnostic\","
                 "\"scope\":\"ipv4-loopback\",\"status\":\"UNSUPPORTED\"";
    if (!opened)
      std::cout << ",\"native_error\":" << opened.error().value();
    else
      std::cout << ",\"reason\":\"zero-copy-send-profile-not-enabled\"";

    std::cout << "}\n";

    return 77;
  }

  auto &context = **opened;

  const auto limit = clock::now() + 3s;
  auto listener =
      run<net::socket_handle>(context, context.listen({loopback, 0}, 4), limit);
  const auto local = run<net::endpoint>(
      context, context.local_endpoint(*listener.value), limit);

  require(local.value->ipv4() && *local.value->ipv4() == loopback &&
              local.value->port() != 0,
          "feature probe listener is not private loopback");
  auto first = connect_peer(local.value->port());
  if (direct) {
    auto second = connect_peer(local.value->port());

    const auto started = clock::now();

    auto accepted = run<net::direct_accept_result>(
        context, net::accept_direct(*listener.value), limit);

    require(accepted.value->size == 2 && !accepted.value->tail_error,
            "direct accept did not retire both prequeued peers");

    static_cast<void>(run(context, net::close(*listener.value), limit));
    listener.value.reset();

    std::array<std::byte, 64> expected{}, observed{};

    const std::array peers{first.get(), second.get()};
    for (std::size_t id = 0; id != peers.size(); ++id) {
      make_frame(expected, 29, id);
      require(::send(peers[id], expected.data(), expected.size(),
                     MSG_NOSIGNAL) == static_cast<ssize_t>(expected.size()),
              "direct accept peer could not send the witness payload");
    }
    std::array<bool, 2> verified{};

    for (auto &item : accepted.value->sockets) {
      require(item.socket && !item.peer,
              "unexpected direct accept socket metadata");
      const auto received = run<sf::io::transfer_result>(
          context, net::receive_exactly(item.socket, observed), limit);
      const auto id = std::to_integer<std::size_t>(observed.front());
      require(id < verified.size() && !verified[id] &&
                  received.value->bytes == observed.size(),
              "unexpected registered socket payload identity");
      make_frame(expected, 29, id);
      require(observed == expected, "registered socket payload mismatch");

      verified[id] = true;

      static_cast<void>(run(context, net::close(item.socket), limit));
    }

    accepted.value.reset();

    drain_context(context, limit);

    std::cout
        << "{\"schema_version\":1,\"execution_mode\":\"diagnostic\","
           "\"scope\":\"ipv4-loopback\",\"status\":\"PASS\","
           "\"mechanism\":\"multishot-direct-accept\",\"verified_sockets\":2,"
           "\"registered_socket_payload_bytes\":128,"
           "\"batch_start_to_callback_ns\":"
        << std::chrono::duration_cast<ns>(accepted.called - started).count()
        << "}\n";

    return 0;
  }

  auto accepted =
      run<net::accepted_socket>(context, net::accept(*listener.value), limit);

  sockaddr_in peer_address{};

  socklen_t address_size = sizeof(peer_address);
  require(::getsockname(first.get(),
                        reinterpret_cast<sockaddr *>(&peer_address),
                        &address_size) == 0 &&
              accepted.value->peer ==
                  net::endpoint{loopback, ntohs(peer_address.sin_port)},
          "zero-copy socket did not match the owned peer");

  static_cast<void>(run(context, net::close(*listener.value), limit));
  listener.value.reset();

  std::array<std::byte, 16384> payload{}, expected{}, received{};
  make_frame(payload, 29, 0);
  expected = payload;

  const auto started = clock::now();

  auto completions = run<sf::io::transfer_result>(
      context,
      net::send_all(accepted.value->socket, payload,
                    {.deadline = limit, .prefer_zero_copy_send = true}),
      limit);
  require(completions.value->bytes == payload.size(),
          "zero-copy-requested send did not confirm the whole payload");
  // The provider must have retired any notification retaining the borrowed
  // buffer before the terminal callback. Reuse the buffer before peer readback.
  for (volatile auto &value : payload)
    value = std::byte{255};

  std::size_t consumed = 0;
  while (consumed != received.size()) {
    require(clock::now() < limit, "zero-copy verification read timed out");
    const auto count = ::recv(first.get(), received.data() + consumed,
                              received.size() - consumed, MSG_DONTWAIT);
    if (count > 0) {
      consumed += static_cast<std::size_t>(count);
      continue;
    }
    require(count < 0 &&
                (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR),
            "zero-copy verification read failed");
    pollfd ready{first.get(), POLLIN, 0};
    const auto polled = ::poll(&ready, 1, 1);
    require(polled >= 0 || errno == EINTR,
            "zero-copy verification poll failed");
  }
  require(received == expected,
          "zero-copy-requested payload changed after callback");

  static_cast<void>(run(context, net::close(accepted.value->socket), limit));
  accepted.value.reset();

  drain_context(context, limit);

  std::cout
      << "{\"schema_version\":1,\"execution_mode\":\"diagnostic\","
         "\"scope\":\"ipv4-loopback\",\"status\":\"PASS\","
         "\"mechanism\":\"zero-copy-send-requested\",\"verified_bytes\":"
      << consumed << ",\"send_start_to_callback_ns\":"
      << std::chrono::duration_cast<ns>(completions.called - started).count()
      << ",\"copy_avoidance\":{\"status\":\"unavailable\","
         "\"reason\":\"provider-does-not-expose-per-send-copy-disposition\"}}"
         "\n";

  return 0;
}

void tcp(fixture &input, bool multishot, std::size_t frame_bytes,
         bool cancel_probe, stamp scheduled_start_ns, stamp receive_pause_ns,
         service_profile mode) {
  const auto requested = multishot ? net::receive_profile::multishot
                                   : net::receive_profile::one_shot;

  auto context =
      net::linux_uring_context::start_development_receive_probe(requested);
  if (!context)
    fail("ordinary TCP startup failed: " + context.error().message());

  const auto actual = (*context)->receive_stream_profile();
  require(actual == net::receive_profile::one_shot || actual == requested,
          "TCP selected an unexpected backend");

  const auto setup_started = clock::now();
  const auto setup = setup_started + 3s;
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

  std::optional<cancellation> canceled;
  if (cancel_probe)
    canceled = cancel_pending_next(**context, *stream.value);

  int send_buffer{};

  socklen_t socklen = sizeof(send_buffer);
  require(::getsockopt(peer.get(), SOL_SOCKET, SO_SNDBUF, &send_buffer,
                       &socklen) == 0,
          "could not read TCP producer buffer capacity");

  std::vector<chunk_record> chunks;

  std::size_t byte_limit = 0;
  for (std::size_t id = 0; id < input.offers.size(); ++id)
    byte_limit += wire_frame_size(mode, id, frame_bytes);

  chunks.reserve(std::min(byte_limit, std::size_t{16384}));

  std::optional<net::received_chunk> held;

  std::array<std::byte, chunk_capacity> held_bytes;

  std::size_t received{}, peak_leases{};

  stamp half_close_start{absent}, half_closed{absent};

  std::size_t partial_sends{}, blocked_retries{};

  std::optional<rpc_service> service;

  std::optional<vector_service> vector;

  std::vector<std::byte> vector_response;

  if (mode == service_profile::rpc || mode == service_profile::mixed)
    service.emplace();
  if (mode == service_profile::vector || mode == service_profile::mixed) {
    vector.emplace(input.cpu, frame_bytes);
    vector_response.resize(frame_bytes);
  }

  input.origin = clock::now() + 10ms;
  if (scheduled_start_ns) {
    timespec stamp{};
    require(::clock_gettime(CLOCK_MONOTONIC, &stamp) == 0,
            "TCP monotonic clock unavailable");
    const auto now =
        std::chrono::duration_cast<ns>(std::chrono::seconds(stamp.tv_sec))
            .count() +
        stamp.tv_nsec;
    require(scheduled_start_ns > now &&
                scheduled_start_ns - now <= 5'000'000'000,
            "TCP research start outside the setup window");
    input.origin = clock::now() + ns{scheduled_start_ns - now};
  }
  std::atomic_size_t responses{input.offers.size() + 1};

  std::jthread response_reader;
  if (mode != service_profile::none)
    response_reader = std::jthread([&] {
      read_rpc_responses(peer.get(), input, responses, frame_bytes, mode);
    });
  std::jthread producer([&] {
    std::vector<std::byte> bytes(frame_bytes);
    produce(input, [&](std::size_t id, offer &item) {
      auto const frame =
          std::span{bytes}.first(wire_frame_size(mode, id, frame_bytes));
      make_frame(frame, input.seed, id);
      item.send_start = input.now();
      const auto sent = ::send(peer.get(), frame.data(), frame.size(),
                               MSG_DONTWAIT | MSG_NOSIGNAL);
      const auto send_error = sent < 0 ? errno : 0;
      const auto returned = input.now();
      if (sent == static_cast<ssize_t>(frame.size())) {
        item.accept = returned;
        item.confirmed = frame.size();
      } else if (sent > 0 && receive_pause_ns) {
        ++partial_sends;
        item.initial_partial_bytes = static_cast<std::size_t>(sent);
        finish_partial_frame(peer.get(), frame.subspan(sent), input.limit(),
                             item.send_blocked_retries);
        blocked_retries += item.send_blocked_retries;
        item.accept = input.now();
        item.confirmed = frame.size();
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

  frame_reader reader(frame_bytes, mode);

  stamp eof{};

  if (receive_pause_ns)
    std::this_thread::sleep_until(input.origin + ns{receive_pause_ns});
  else if (scheduled_start_ns)
    std::this_thread::sleep_until(input.origin - 5ms);

  const auto receive_resumed = input.now();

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

    reader.consume(bytes, input, [&](std::span<const std::byte> message) {
      rpc_frame task_response;

      std::span<const std::byte> response;

      if (service && !vector_request(
                         mode, std::to_integer<std::size_t>(message.front()))) {
        task_response = service->transform(message, input.limit());
        response = task_response;
      } else if (vector) {
        vector->transform(message, vector_response, input.limit());
        response = vector_response;
      } else {
        return;
      }

      auto sent = run<sf::io::transfer_result>(
          **context, net::send_all(incoming.value->socket, response),
          input.limit());
      require(sent.value->bytes == response.size(),
              "incomplete service response send");
    });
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

  if (mode != service_profile::none) {
    responses.store((service ? service->allocations : 0) +
                        (vector ? vector->requests : 0),
                    std::memory_order_release);

    response_reader.join();

    if (service) {
      service->pool.finish();
      service->pool.join();
    }
  }

  require(::close(peer.release()) == 0,
          "could not close TCP producer descriptor");

  const auto peer_closed = input.now();

  std::size_t frames{}, confirmed_bytes{};

  for (std::size_t id = 0; id < input.offers.size(); ++id) {
    auto const &item = input.offers[id];

    const bool delivered = item.delivery != absent;
    require(delivered ==
                (item.confirmed == wire_frame_size(mode, id, frame_bytes)),
            "TCP send and frame receipt disagree");
    require(mode == service_profile::none ||
                delivered == (item.response != absent),
            "service response count did not reconcile with received requests");
    frames += delivered;
    confirmed_bytes += item.confirmed;
  }

  require(received == confirmed_bytes, "TCP byte accounting did not reconcile");

  const auto sticky_eof = run<std::optional<net::received_chunk>>(
      **context, net::next(*stream.value), input.limit());

  require(!*sticky_eof.value, "TCP EOF was not sticky");

  const auto close_started = input.now();
  const auto closed = run(**context, net::close(*stream.value), input.limit());
  stream.value.reset();

  incoming.value.reset();

  drain_context(**context, input.limit());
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

  if (frame_bytes != tcp_default_frame_bytes) {
    std::cout
        << ",\"network_scope\":\"ipv4-loopback-research\""
        << ",\"connection_setup_to_accept_ns\":"
        << std::chrono::duration_cast<ns>(incoming.called - setup_started)
               .count()
        << ",\"connection_setup_to_stream_ready_ns\":"
        << std::chrono::duration_cast<ns>(stream.called - setup_started).count()
        << ",\"connection_setup_to_close_callback_ns\":"
        << std::chrono::duration_cast<ns>(closed.called - setup_started)
               .count();
  }

  if (service)
    std::cout << ",\"rpc_service\":{\"scheduler\":\"ts-fixed-pool\","
                 "\"allocator\":\"scheduler-resource-slab\",\"responses\":"
              << service->allocations << '}';

  if (vector)
    std::cout << ",\"vector_service\":{\"scheduler\":\"ves-affine\","
                 "\"allocator\":\"retained-f32-buffers\",\"responses\":"
              << vector->requests << '}';

  if (scheduled_start_ns)
    std::cout << ",\"scheduled_monotonic_origin_ns\":" << scheduled_start_ns;

  if (receive_pause_ns)
    std::cout << ",\"backpressure\":{\"receive_pause_ns\":" << receive_pause_ns
              << ",\"receive_resumed_ns\":" << receive_resumed
              << ",\"partial_sends_completed\":" << partial_sends
              << ",\"blocked_retries\":" << blocked_retries << '}';

  if (canceled)
    std::cout
        << ",\"receive_cancellation\":{\"status\":\"stopped\",\"pending_ns\":"
        << canceled->pending_ns
        << ",\"stop_to_callback_ns\":" << canceled->stop_to_callback_ns << '}';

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

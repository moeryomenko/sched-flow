#include "lifecycle.hpp"

#include <sched-flow/transport.hpp>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace tr = sched_flow::transport;
namespace net = sched_flow::net;
namespace io = sched_flow::io;
namespace memory = sched_flow::memory;
using namespace std::chrono_literals;

namespace {

template <class T>
concept can_send_message = requires(
    T &target, memory::const_buffer_lease data) { target.begin_send(data); };

static_assert(can_send_message<tr::connection>);
static_assert(!can_send_message<tr::establishment>);

constexpr net::ipv4_address loopback{{127, 0, 0, 1}};
constexpr tr::message_limits limits{.max_message_bytes = 8,
                                    .max_frame_bytes = 4,
                                    .max_queued_bytes = 8,
                                    .max_message_fragments = 3};

void check(bool value, char const *what) {
  if (!value) {
    std::fprintf(stderr, "%s\n", what);
    std::abort();
  }
}

template <class T> auto take(tr::result<T> result, char const *what) -> T {
  if (!result) {
    std::fprintf(stderr, "%s: transport error %u\n", what,
                 static_cast<unsigned>(result.error().code));
    std::abort();
  }
  return std::move(*result);
}

template <class T>
auto completed(tr::progress<T> result, char const *what) -> T {
  auto value = take(std::move(result), what);
  if (!value) {
    std::fprintf(stderr, "%s: unexpectedly pending\n", what);
    std::abort();
  }
  return std::move(*value);
}

template <class T>
void expect_error(tr::result<T> const &result, tr::errc code,
                  char const *what) {
  if (result || result.error().code != code) {
    std::fprintf(stderr, "%s: expected error %u, got %d\n", what,
                 static_cast<unsigned>(code),
                 result ? -1 : static_cast<int>(result.error().code));
    std::abort();
  }
}

template <class F, class Tick> auto finish(F poll, Tick tick) {
  auto const deadline = std::chrono::steady_clock::now() + 5s;

  for (;;) {
    tick();
    auto result = poll();
    if (!result || *result)
      return result;

    check(std::chrono::steady_clock::now() < deadline, "operation hung");

    std::this_thread::sleep_for(1ms);
  }
}

template <class F> auto finish(F poll) {
  return finish(poll, [] {});
}

class descriptor {
public:
  explicit descriptor(int fd) : fd_(fd) { check(fd >= 0, "test socket"); }
  ~descriptor() { ::close(fd_); }
  descriptor(descriptor const &) = delete;
  auto operator=(descriptor const &) -> descriptor & = delete;
  auto get() const -> int { return fd_; }

private:
  int fd_;
};

auto address(std::uint16_t port) -> sockaddr_in {
  sockaddr_in local{};
  local.sin_family = AF_INET;
  local.sin_port = htons(port);
  local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return local;
}

auto bound_port(descriptor const &handle) -> std::uint16_t {
  auto local = address(0);

  auto size = static_cast<socklen_t>(sizeof(local));
  check(::getsockname(handle.get(), reinterpret_cast<sockaddr *>(&local),
                      &size) == 0,
        "test getsockname");
  return ntohs(local.sin_port);
}

void bind_loopback(descriptor const &handle) {
  auto const local = address(0);
  check(::bind(handle.get(), reinterpret_cast<sockaddr const *>(&local),
               sizeof(local)) == 0,
        "test bind");
}

class dns_fixture {
public:
  dns_fixture() { bind_loopback(udp_); }

  auto endpoint() const -> net::endpoint {
    return {loopback, bound_port(udp_)};
  }
  auto queries() const -> unsigned { return queries_; }
  auto unanswered() const -> unsigned { return unanswered_; }

  void pump() {
    std::array<unsigned char, 512> request{};

    sockaddr_in peer{};

    socklen_t address_size = sizeof(peer);
    auto const size =
        ::recvfrom(udp_.get(), request.data(), request.size(), 0,
                   reinterpret_cast<sockaddr *>(&peer), &address_size);
    if (size < 0) {
      check(errno == EAGAIN || errno == EWOULDBLOCK, "test DNS recv");
      return;
    }
    ++queries_;

    check(size >= 17, "test DNS query header");

    std::size_t end = 12;

    std::string name;

    while (end < static_cast<std::size_t>(size) && request[end] != 0) {
      auto const length = request[end++];
      check(length <= 63 && end + length < static_cast<std::size_t>(size),
            "test DNS query name");

      if (!name.empty()) {
        name += '.';
      }

      name.append(reinterpret_cast<char const *>(request.data() + end), length);
      end += length;
    }

    check(end + 5 <= static_cast<std::size_t>(size), "test DNS question size");

    if (name == "unanswered.test") {
      ++unanswered_;
      return;
    }

    check(name == "service.test", "unexpected DNS lookup");

    auto const type = request[end + 2];
    check(request[end + 1] == 0 && (type == 1 || type == 28), "test DNS type");
    bool const answer = type == 1;

    std::vector<unsigned char> reply(request.begin(),
                                     request.begin() + end + 5);
    reply[2] = 0x81;
    reply[3] = 0x80;
    reply[6] = 0;
    reply[7] = static_cast<unsigned char>(answer);

    std::fill(reply.begin() + 8, reply.begin() + 12, 0);
    if (answer) {
      // Compressed question name, A/IN, TTL 60, and loopback address.
      reply.insert(reply.end(),
                   {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 127, 0, 0, 1});
    }

    check(::sendto(udp_.get(), reply.data(), reply.size(), 0,
                   reinterpret_cast<sockaddr *>(&peer),
                   address_size) == static_cast<ssize_t>(reply.size()),
          "test DNS send");
  }

private:
  descriptor udp_{::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0)};
  unsigned queries_{};
  unsigned unanswered_{};
};

struct backing {
  std::array<std::byte, 16> bytes{};
  memory::root_account account;
  memory::unit_slot unit{account};

  auto lease() -> memory::buffer_lease {
    check(account.configure(bytes.size(), 1, 1).has_value(), "lease account");
    memory::reserve_request request{&unit, bytes, bytes.size()};

    memory::reservation reserved;
    check(account.try_reserve(std::span{&request, 1}, std::span{&reserved, 1})
              .has_value(),
          "test lease reservation");

    return reserved.materialize();
  }
};

auto tls_client(std::string const &fixture) -> tr::security_options {
  return {.trust_file = fixture + "/trusted.pem",
          .certificate_file = fixture + "/client.pem",
          .private_key_file = fixture + "/client.key",
          .peer_identity = {}};
}

auto tls_server(std::string const &fixture) -> tr::listener {
  return take(tr::listener::listen(
                  {.local = {loopback, 0},
                   .security = {.trust_file = fixture + "/trusted.pem",
                                .certificate_file = fixture + "/server.pem",
                                .private_key_file = fixture + "/server.key",
                                .peer_identity = "client.test"},
                   .messages = limits}),
              "listen with mutually authenticated TLS");
}

void test_configuration() {
  auto capabilities = tr::query_capabilities();

  check(capabilities.authenticated_tls && capabilities.plaintext &&
            !capabilities.rendezvous && !capabilities.early_data,
        "runtime transport capability mismatch");

  expect_error(tr::rendezvous(), tr::errc::unsupported, "rendezvous support");

  tr::preconnection_config config;

  config.remotes.push_back({net::endpoint{loopback, 1}, {}});
  config.remotes.push_back({net::endpoint{net::ipv6_address{}, 1}, {}});
  config.properties.push_back({"unknown", tr::preference::require});

  expect_error(tr::preconnection::make(config), tr::errc::unsupported,
               "unknown hard requirement");

  config.properties.front().level = tr::preference::prohibit;

  expect_error(tr::preconnection::make(config), tr::errc::unsupported,
               "unknown hard prohibition");

  config.properties.front().level = tr::preference::prefer;
  config.properties.push_back({"tls", tr::preference::prohibit});

  expect_error(tr::preconnection::make(config), tr::errc::no_eligible_candidate,
               "hard requirement must not downgrade");

  config.properties.back() = {"ipv6", tr::preference::prohibit};

  auto plan = take(tr::preconnection::make(config), "make with preferences");
  auto resolve = take(plan.resolve(), "resolve preparation");
  auto endpoints = take(finish([&] { return resolve.poll(); }), "resolve");
  check(endpoints && endpoints->size() == 1 && endpoints->front().ipv4(),
        "hard IPv6 prohibition must filter numeric candidate");

  expect_error(resolve.poll(), tr::errc::closed, "resolve completes once");

  config.properties.push_back({"ipv6", tr::preference::require});

  expect_error(tr::preconnection::make(config), tr::errc::invalid_configuration,
               "contradictory duplicate property");

  config.properties = {{"ipv6", tr::preference::prefer}};
  config.race = {.max_candidates = 1, .max_attempts = 1, .max_concurrent = 1};
  plan = take(tr::preconnection::make(config), "prefer IPv6 in one slot");
  resolve = take(plan.resolve(), "prepare preferred candidate");
  endpoints = take(finish([&] { return resolve.poll(); }), "resolve IPv6");
  check(endpoints && endpoints->size() == 1 && endpoints->front().ipv6(),
        "known eligible numeric candidates rank before capacity is applied");
}

struct tls_peers {
  tr::connection &client;
  tr::connection &server;
};

void exchange_messages(tls_peers peers) {
  auto &[client, server] = peers;

  backing payload;
  auto data = payload.lease();
  std::ranges::fill(*data.writable_bytes(), std::byte{0x45});
  auto outgoing = *memory::const_buffer_lease::slice(data, 0, 7);
  auto oversized = *memory::const_buffer_lease::slice(data, 0, 9);
  expect_error(client.begin_send(oversized), tr::errc::limit_exceeded,
               "outbound size limit");

  tr::send_options options{.operation = {}, .early_data = true};
  expect_error(client.begin_send(outgoing, options), tr::errc::replay_forbidden,
               "early data needs both permissions");

  options.permit_replay = true;

  expect_error(client.begin_send(outgoing, options), tr::errc::replay_forbidden,
               "transport permission does not replace application policy");

  options.permit_replay = false;
  options.application_allows_replay = true;

  expect_error(client.begin_send(outgoing, options), tr::errc::replay_forbidden,
               "application policy does not supply replay permission");

  options.permit_replay = true;

  expect_error(client.begin_send(outgoing, options), tr::errc::unsupported,
               "permitted early data still requires a provider");

  backing received;
  auto writable = received.lease();
  check(server.begin_next(writable).has_value(), "prepare message receive");
  expect_error(server.begin_next(writable), tr::errc::busy,
               "single pending next");
  auto pending = server.next();
  check(pending && !*pending, "early data policy sent bytes");

  check(client.begin_send(outgoing).has_value(), "prepare send");

  auto sent = take(finish([&] { return client.send(); }), "send framed data");
  check(sent == 7, "local payload acceptance count");

  auto first =
      completed(finish([&] { return server.next(); }), "receive framed data");

  check(first.id != 0 && first.fragment_count == 2 &&
            first.fragments[0].offset == 0 && first.fragments[0].bytes == 4 &&
            first.fragments[1].offset == 4 && first.fragments[1].bytes == 3 &&
            std::ranges::equal(first.buffer.bytes(), outgoing.bytes()),
        "bounded message lease and fragment offsets");

  writable.reset();

  check(!received.unit.idle(), "message must retain its lease");

  auto empty = *memory::const_buffer_lease::slice(data, 0, 0);

  backing second_backing;
  auto second_buffer = second_backing.lease();

  check(client.begin_send(empty).has_value(), "prepare empty send");

  check(take(finish([&] { return client.send(); }), "send empty message") == 0,
        "empty local acceptance count");

  check(server.begin_next(second_buffer).has_value(), "prepare next message");

  auto second =
      take(finish([&] { return server.next(); }), "receive empty message");
  check(second && second->id != first.id && second->buffer &&
            second->buffer.bytes().empty() &&
            second->end == io::end_condition::none,
        "empty message is distinct from EOF");
  second.reset();

  check(client.begin_shutdown_send().has_value(), "prepare TLS close_notify");

  check(take(finish([&] { return client.shutdown_send(); }),
             "TLS close_notify") == io::end_condition::end_of_stream,
        "local shutdown completion");

  check(server.begin_next(second_buffer).has_value(), "prepare EOF");

  auto eof = take(finish([&] { return server.next(); }), "TLS clean EOF");
  check(eof && eof->id == 0 && !eof->buffer && eof->fragment_count == 0 &&
            eof->end == io::end_condition::end_of_stream,
        "clean end event");

  first.buffer = {};

  check(received.unit.idle(), "returned message releases backing");
}

void test_race(std::string const &fixture) {
  lifecycle::observations observed;

  dns_fixture dns;

  auto listener = tls_server(fixture);
  auto const good = take(listener.local_endpoint(), "TLS listener endpoint");
  auto accepting = take(listener.accept(), "prepare authenticated accept");
  expect_error(listener.accept(), tr::errc::busy, "single pending accept");

  // The unlistened bound port refuses TCP; the other peer never answers TLS.
  descriptor refusal{::socket(AF_INET, SOCK_STREAM, 0)};
  descriptor stall{::socket(AF_INET, SOCK_STREAM, 0)};
  bind_loopback(refusal);

  bind_loopback(stall);
  check(::listen(stall.get(), 1) == 0, "stalled fixture listener");

  tr::preconnection_config config;

  config.remotes = {{net::endpoint{loopback, bound_port(refusal)}, {}},
                    {net::endpoint{loopback, bound_port(stall)}, {}},
                    {tr::host_service{"unanswered.test", good.port()}, {}},
                    {tr::host_service{"SERVICE.TEST.", good.port()}, {}}};
  config.nameserver = dns.endpoint();
  config.security = tls_client(fixture);
  config.messages = limits;
  config.race.max_concurrent = 2;
  config.properties = {{"tls", tr::preference::require},
                       {"ipv4", tr::preference::prefer},
                       {"new-preference", tr::preference::avoid},
                       {"rendezvous", tr::preference::prefer}};

  auto plan = take(tr::preconnection::make(config), "make TLS race");

  config.security.mode = tr::security_mode::plaintext;

  auto connecting = take(plan.initiate(), "begin TLS race");
  auto pending = connecting.poll();
  check(pending && !*pending, "TCP connect cannot win a TLS race");
  descriptor stalled_peer{
      ::accept4(stall.get(), nullptr, nullptr, SOCK_NONBLOCK)};
  std::optional<tr::connection> server;
  auto client =
      completed(finish([&] { return connecting.poll(); },
                       [&] {
                         dns.pump();

                         if (!server) {
                           server = take(accepting.poll(), "poll TLS accept");
                         }
                       }),
                "race authenticated connection");

  check(observed.dns_started == 2 && observed.dns_completed == 2 &&
            observed.dns_destroyed == 1,
        "winner delivery must retire the unanswered DNS callback");

  if (!server) {
    server = completed(finish([&] { return accepting.poll(); }),
                       "complete TLS accept");
  }

  check(dns.unanswered() && client.properties().peer == good,
        "DNS-selected connection wins despite refusal, stalled TLS, and "
        "pending DNS");
  auto const &selected = client.properties();

  check(selected.security == tr::security_mode::authenticated_tls &&
            !selected.tls_version.empty() && !selected.cipher.empty() &&
            selected.requested.size() == 4 &&
            selected.requested[0].effective == true &&
            selected.requested[1].effective == true &&
            !selected.requested[2].effective &&
            selected.requested[3].effective == false,
        "selected and unsupported property report");

  std::array<unsigned char, 4096> wire{};
  auto count = ::recv(stalled_peer.get(), wire.data(), wire.size(), 0);

  check(count > 0 && wire[0] == 0x16, "loser only attempted a TLS handshake");
  do {
    count = ::recv(stalled_peer.get(), wire.data(), wire.size(), 0);
  } while (count > 0);

  check(count == 0, "pending loser was not drained before winner delivery");
  if (!server) {
    std::fputs("peer TLS accept did not finish\n", stderr);
    std::abort();
  }
  exchange_messages({client, *server});
}

void test_two_eligible_peers(std::string const &fixture) {
  for (std::size_t selected = 0; selected < 2; ++selected) {
    lifecycle::observations observed;

    std::array listeners{tls_server(fixture), tls_server(fixture)};
    std::array endpoints{
        take(listeners[0].local_endpoint(), "first TLS peer"),
        take(listeners[1].local_endpoint(), "second TLS peer")};
    std::array accepting{take(listeners[0].accept(), "first accept"),
                         take(listeners[1].accept(), "second accept")};

    tr::preconnection_config config;

    config.remotes = {{endpoints[0], {}}, {endpoints[1], {}}};
    config.security = tls_client(fixture);
    config.messages = limits;
    config.race = {.max_candidates = 2, .max_attempts = 2, .max_concurrent = 2};

    auto plan = take(tr::preconnection::make(config), "two eligible TLS peers");
    auto client_ops = take(plan.initiate(), "begin both TLS handshakes");
    auto started = finish([&]() -> tr::progress<bool> {
      auto pending = take(client_ops.poll(), "poll both client attempts");
      check(!pending && observed.client_successes == 0,
            "TCP or a client hello must not publish the connection");

      if (observed.client_count == 2) {
        return true;
      }

      return std::nullopt;
    });
    check(started && *started, "both clients advanced before opening a gate");

    // Both peers have trusted certificates. Advance only the chosen server
    // until the client publishes; selecting the second must beat list order.
    auto &winning_accept = accepting[selected];

    std::optional<tr::connection> server;
    auto client = completed(finish([&] { return client_ops.poll(); },
                                   [&] {
                                     if (!server) {
                                       server = take(winning_accept.poll(),
                                                     "advance chosen server");
                                     }
                                   }),
                            "deliver the first completed TLS handshake");
    check(client.properties().peer == endpoints[selected] &&
              observed.client_successes == 1 && observed.client_releases == 1,
          "publish one winner only after releasing the other TLS engine");

    expect_error(client_ops.poll(), tr::errc::closed,
                 "establishment cannot publish a second connection");

    auto &losing_accept = accepting[1 - selected];

    auto loser = finish([&] { return losing_accept.poll(); });
    check(!loser && (loser.error().code == tr::errc::tls_failed ||
                     loser.error().code == tr::errc::socket_failed),
          "losing server observes termination of its unselected socket");

    if (!server) {
      server = completed(finish([&] { return winning_accept.poll(); }),
                         "finish chosen server");
    }
    if (!server) {
      std::abort();
    }

    exchange_messages({client, *server});

    check(observed.client_count == 2 && observed.client_successes == 1,
          "application exchange must not start another handshake or replay");
  }
}

void test_queue_budget() {
  tr::listener_config config;

  config.local = {loopback, 0};
  config.security.mode = tr::security_mode::plaintext;
  config.messages = limits;
  config.messages.max_queued_bytes = 6;

  auto listener =
      take(tr::listener::listen(config), "independent queue budget");

  tr::preconnection_config outgoing;

  outgoing.remotes = {{take(listener.local_endpoint(), "queue fixture"), {}}};
  outgoing.security.mode = tr::security_mode::plaintext;
  outgoing.messages = limits;
  outgoing.messages.max_queued_bytes = 12;

  auto plan = take(tr::preconnection::make(outgoing), "queue fixture plan");

  auto accepting = take(listener.accept(), "queue fixture accept");

  auto connecting = take(plan.initiate(), "queue fixture initiate");
  auto client = completed(finish([&] { return connecting.poll(); }),
                          "queue fixture client");

  auto server = completed(finish([&] { return accepting.poll(); }),
                          "queue fixture server");

  backing payload;
  auto send_buffer = payload.lease();
  expect_error(
      client.begin_send(*memory::const_buffer_lease::slice(send_buffer, 0, 9)),
      tr::errc::limit_exceeded, "message ceiling below outbound queue budget");
  auto send = [&](std::size_t size) {
    check(client
              .begin_send(
                  *memory::const_buffer_lease::slice(send_buffer, 0, size))
              .has_value(),
          "sender admits payload within its message and queue limits");
    check(completed(finish([&] { return client.send(); }),
                    "queue fixture send") == size,
          "queued payload local acceptance");
  };
  expect_error(
      server.begin_send(*memory::const_buffer_lease::slice(send_buffer, 0, 7)),
      tr::errc::limit_exceeded, "outbound queue limit below message ceiling");

  backing input;
  auto storage = input.lease();
  auto queue_sized = *storage.slice(0, 6, memory::access_mode::read_write);

  send(6);

  check(server.begin_next(queue_sized).has_value(),
        "queue-sized receive backing");
  {
    auto delivered = completed(finish([&] { return server.next(); }),
                               "receive exactly at the queue limit");

    check(delivered.buffer.bytes().size() == 6, "queue limit is inclusive");
  }

  send(7);

  check(server.begin_next(queue_sized).has_value(), "start beyond queue cap");
  expect_error(finish([&] { return server.next(); }), tr::errc::limit_exceeded,
               "inbound queue limit below message ceiling");
}

void test_authentication(std::string const &fixture) {
  auto listener = tls_server(fixture);

  tr::preconnection_config config;

  config.remotes.push_back(
      {take(listener.local_endpoint(), "auth endpoint"), {}});

  config.security = tls_client(fixture);
  config.security.peer_identity = "not-service.test";

  auto rejected = [&](char const *message) {
    auto plan = take(tr::preconnection::make(config), "make auth plan");
    auto connecting = take(plan.initiate(), "begin auth attempt");

    auto accepting = take(listener.accept(), "prepare auth fixture accept");

    bool server_done{};
    expect_error(finish([&] { return connecting.poll(); },
                        [&] {
                          if (!server_done) {
                            auto result = accepting.poll();
                            check(!result || !*result,
                                  "server accepted failed client");
                            server_done = !result;
                          }
                        }),
                 tr::errc::authentication_failed, message);
  };
  rejected("certificate name mismatch must fail");

  config.security.peer_identity.clear();

  config.security.trust_file = fixture + "/other.pem";

  rejected("untrusted chain must fail");

  config.security = tls_client(fixture);

  config.security.certificate_file.clear();
  config.security.private_key_file.clear();

  auto plan = take(tr::preconnection::make(config), "make anonymous client");
  auto connecting = take(plan.initiate(), "begin anonymous client");

  auto accepting =
      take(listener.accept(), "prepare mutually authenticated accept");

  bool client_done{};
  expect_error(finish([&] { return accepting.poll(); },
                      [&] {
                        if (!client_done) {
                          auto result = connecting.poll();
                          client_done = !result || result->has_value();
                        }
                      }),
               tr::errc::authentication_failed,
               "listener must reject missing client certificate");
}

void test_default_has_no_plaintext_fallback(std::string const &fixture) {
  auto listener = tls_server(fixture);
  auto accepting = take(listener.accept(), "prepare wrong-name TLS peer");
  descriptor plaintext{::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0)};
  bind_loopback(plaintext);
  check(::listen(plaintext.get(), 2) == 0, "prepare plaintext endpoint");

  tr::preconnection_config config;

  config.remotes = {
      {take(listener.local_endpoint(), "wrong-name TLS peer"), {}},
      {net::endpoint{loopback, bound_port(plaintext)}, {}}};
  config.security = tls_client(fixture);
  config.security.peer_identity = "not-service.test";
  config.race.max_concurrent = 1;

  auto plan = take(tr::preconnection::make(config), "default security plan");
  auto connecting = take(plan.initiate(), "begin default security race");

  std::optional<descriptor> peer;

  bool tls_done{};

  bool observed_tls{};
  auto result = finish(
      [&] { return connecting.poll(); },
      [&] {
        if (!tls_done) {
          auto status = accepting.poll();
          check(!status || !*status, "wrong-name TLS peer must not establish");
          tls_done = !status;
        }

        if (observed_tls) {
          return;
        }
        if (!peer) {
          auto fd = ::accept4(plaintext.get(), nullptr, nullptr, SOCK_NONBLOCK);
          if (fd < 0) {
            check(errno == EAGAIN || errno == EWOULDBLOCK,
                  "accept plaintext witness");
            return;
          }
          peer.emplace(fd);
        }
        unsigned char first{};
        auto const size = ::recv(peer->get(), &first, sizeof(first), 0);
        if (size < 0) {
          check(errno == EAGAIN || errno == EWOULDBLOCK,
                "read default TLS record");
          return;
        }
        check(
            size == 1 && first == 0x16,
            "after authentication failure, the next candidate still gets TLS");

        observed_tls = true;

        peer.reset();
      });
  expect_error(result, tr::errc::authentication_failed,
               "default security must not publish the plaintext candidate");

  check(observed_tls, "authentication failure must not end the candidate race");
  check(::accept(plaintext.get(), nullptr, nullptr) < 0 && errno == EAGAIN,
        "default security must not retry the candidate in plaintext");
}

void test_race_limits(std::string const &fixture) {
  descriptor refusal{::socket(AF_INET, SOCK_STREAM, 0)};
  descriptor later{::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0)};
  bind_loopback(refusal);

  bind_loopback(later);
  check(::listen(later.get(), 1) == 0, "test later listener");

  tr::preconnection_config config;

  config.security = tls_client(fixture);
  config.remotes = {{net::endpoint{loopback, bound_port(refusal)}, {}},
                    {net::endpoint{loopback, bound_port(later)}, {}}};
  config.race.max_attempts = 1;
  config.race.max_concurrent = 1;

  auto plan = take(tr::preconnection::make(config), "bounded attempts");
  auto connecting = take(plan.initiate(), "begin bounded attempts");
  expect_error(finish([&] { return connecting.poll(); }),
               tr::errc::socket_failed, "attempt count exhausted");
  check(::accept(later.get(), nullptr, nullptr) < 0 && errno == EAGAIN,
        "excess candidate received an attempt");

  config.remotes.erase(config.remotes.begin());

  config.race.timeout = 100ms;
  plan = take(tr::preconnection::make(config), "deadline race plan");
  connecting = take(plan.initiate(), "begin deadline race");
  expect_error(finish([&] { return connecting.poll(); }), tr::errc::expired,
               "unresponsive TLS candidate must meet the deadline");

  descriptor expired_peer{::accept(later.get(), nullptr, nullptr)};

  std::array<std::byte, 4096> wire{};
  auto n = ::recv(expired_peer.get(), wire.data(), wire.size(), MSG_DONTWAIT);
  check(n > 0, "deadline fixture did not see TLS handshake");
  do {
    n = ::recv(expired_peer.get(), wire.data(), wire.size(), MSG_DONTWAIT);
  } while (n > 0);
  check(n == 0, "expired candidate descriptor was not closed");

  dns_fixture dns;

  config.remotes = {{tr::host_service{"service.test", bound_port(later)}, {}}};
  config.nameserver = dns.endpoint();
  config.race.timeout = 1s;
  plan = take(tr::preconnection::make(config), "resolver cancellation plan");
  auto resolving = take(plan.resolve(), "begin DNS resolution");
  auto addresses =
      take(finish([&] { return resolving.poll(); }, [&] { dns.pump(); }),
           "explicit resolve with local DNS");
  check(addresses && addresses->size() == 1 && addresses->front().ipv4() &&
            dns.queries() > 0,
        "c-ares loopback address resolution");

  sched_flow::inplace_stop_source source;
  resolving =
      take(plan.resolve({.stop = source.get_token()}), "begin stopped DNS");
  check(source.request_stop(), "request DNS stop");

  expect_error(resolving.poll(), tr::errc::stopped, "stopped DNS drains");
  expect_error(resolving.poll(), tr::errc::closed, "DNS stop terminal once");
}

void test_frame_errors() {
  tr::listener_config config;

  config.local = {loopback, 0};
  config.security.mode = tr::security_mode::plaintext;
  config.messages = limits;

  auto listener =
      take(tr::listener::listen(config), "explicit plaintext listener");
  auto const endpoint = take(listener.local_endpoint(), "framing endpoint");
  auto const local = address(endpoint.port());
  auto rejection = [&](std::span<unsigned char const> bytes, tr::errc error) {
    auto accepting = take(listener.accept(), "begin frame error fixture");
    descriptor peer{::socket(AF_INET, SOCK_STREAM, 0)};
    check(::connect(peer.get(), reinterpret_cast<sockaddr const *>(&local),
                    sizeof(local)) == 0,
          "connect raw framing fixture");

    auto server =
        take(finish([&] { return accepting.poll(); }), "accept fixture");
    check(server &&
              server->properties().security == tr::security_mode::plaintext,
          "plaintext must be explicit");
    check(::send(peer.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
                  static_cast<ssize_t>(bytes.size()) &&
              ::shutdown(peer.get(), SHUT_WR) == 0,
          "send framing fixture");
    backing input;
    check(server->begin_next(input.lease()).has_value(),
          "prepare invalid frame");
    expect_error(finish([&] { return server->next(); }), error,
                 "framing error");

    check(input.unit.idle(), "invalid frame released its buffer lease");

    expect_error(server->next(), tr::errc::closed,
                 "framing failure is terminal");
  };
  rejection(std::array<unsigned char, 4>{0, 0, 0, 5}, tr::errc::limit_exceeded);
  rejection(std::array<unsigned char, 5>{0, 0, 0, 2, 0xff},
            tr::errc::framing_error);
  rejection(std::array<unsigned char, 3>{0, 0, 0}, tr::errc::framing_error);
  rejection(std::array<unsigned char, 4>{0x80, 0, 0, 0},
            tr::errc::framing_error);
  rejection(std::array<unsigned char, 14>{0x80, 0, 0, 1, 21, 0x80, 0, 0, 1, 22,
                                          0x80, 0, 0, 1},
            tr::errc::limit_exceeded);
  rejection(std::array<unsigned char, 15>{0x80, 0, 0, 4, 1, 2, 3, 4, 0x80, 0, 0,
                                          3, 5, 6, 7},
            tr::errc::framing_error);

  auto accepting = take(listener.accept(), "begin expiry fixture");

  tr::preconnection_config outgoing;

  outgoing.remotes = {{endpoint, {}}};
  outgoing.security.mode = tr::security_mode::plaintext;
  outgoing.messages = limits;

  auto plan =
      take(tr::preconnection::make(outgoing), "explicit plaintext plan");
  auto connecting = take(plan.initiate(), "begin send expiry fixture");
  auto client = completed(finish([&] { return connecting.poll(); }),
                          "connect expiry fixture");

  auto server = completed(finish([&] { return accepting.poll(); }),
                          "accept expiry fixture");

  backing payload;
  auto send_buffer = payload.lease();

  tr::send_options options;

  options.operation.deadline = std::chrono::steady_clock::now() + 100ms;

  check(client
            .begin_send(*memory::const_buffer_lease::slice(send_buffer, 0, 8),
                        options)
            .has_value(),
        "prepare expires after first frame");
  send_buffer.reset();

  auto pending = client.send();
  check(pending && !*pending && !payload.unit.idle(),
        "prefix must remain owned pending terminal send");

  std::this_thread::sleep_until(options.operation.deadline);

  auto expired = client.send();
  expect_error(expired, tr::errc::expired, "send expiration");
  check(expired.error().confirmed_bytes == 4 &&
            expired.error().effects == io::effect_state::unknown &&
            payload.unit.idle(),
        "expiration reports prefix and releases lease");

  backing input;
  check(server.begin_next(input.lease()).has_value(),
        "prepare partial receive");
  expect_error(finish([&] { return server.next(); }), tr::errc::framing_error,
               "expired write cannot complete peer message");

  expect_error(client.send(), tr::errc::closed,
               "expired write cannot resume on the connection");

  expect_error(connecting.poll(), tr::errc::closed,
               "expired write cannot resume the finished establishment");
}

} // namespace

int main(int argc, char **argv) try {
  check(argc == 2, "missing TLS test fixture");

  test_configuration();

  test_queue_budget();

  test_race(argv[1]);
  test_two_eligible_peers(argv[1]);
  test_authentication(argv[1]);
  test_default_has_no_plaintext_fallback(argv[1]);
  test_race_limits(argv[1]);

  test_frame_errors();
} catch (std::exception const &error) {
  std::fprintf(stderr, "transport fixture exception: %s\n", error.what());
  return EXIT_FAILURE;
}

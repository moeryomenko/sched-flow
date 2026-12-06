#include "provider.hpp"

#include <ares.h>

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <net/if.h>
#include <poll.h>
#include <string_view>
#include <utility>

namespace sched_flow::transport {
namespace detail {
namespace {

using io::linux_native::decode_endpoint;
using io::linux_native::encode_endpoint;

constexpr std::size_t max_selectors = 64;
constexpr auto default_timeout = std::chrono::seconds{10};

auto contains_nul(std::string const &text) noexcept -> bool {
  return text.find('\0') != std::string::npos;
}

auto numeric(std::string const &text) noexcept -> bool {
  std::array<std::byte, 16> binary{};
  return inet_pton(AF_INET, text.c_str(), binary.data()) == 1 ||
         inet_pton(AF_INET6, text.c_str(), binary.data()) == 1;
}

void normalize_host(std::string &name) noexcept {
  if (!name.empty() && name.back() == '.') {
    name.pop_back();
  }

  for (auto &character : name) {
    if (character >= 'A' && character <= 'Z') {
      character += 'a' - 'A';
    }
  }
}

auto same_endpoint(net::endpoint const &a, net::endpoint const &b) noexcept
    -> bool {
  if (a.port() != b.port() || (a.ipv4() == nullptr) != (b.ipv4() == nullptr)) {
    return false;
  }

  return a.ipv4() ? *a.ipv4() == *b.ipv4() : *a.ipv6() == *b.ipv6();
}

auto same_remote(endpoint_selector const &a,
                 endpoint_selector const &b) noexcept -> bool {
  if (a.interface != b.interface) {
    return false;
  }

  if (auto const *left = std::get_if<net::endpoint>(&a.remote)) {
    auto const *right = std::get_if<net::endpoint>(&b.remote);
    return right && same_endpoint(*left, *right);
  }

  auto const *left = std::get_if<host_service>(&a.remote);

  auto const *right = std::get_if<host_service>(&b.remote);

  return left && right && left->host == right->host &&
         left->port == right->port;
}

auto effective(std::string_view property, security_mode mode,
               bool ipv4) noexcept -> std::optional<bool> {
  if (property == "tls" || property == "authenticated") {
    return mode == security_mode::authenticated_tls;
  }
  if (property == "reliable") {
    return true;
  }
  if (property == "ipv4") {
    return ipv4;
  }
  if (property == "ipv6") {
    return !ipv4;
  }
  if (property == "early-data" || property == "rendezvous") {
    return false;
  }

  return std::nullopt;
}

auto eligible(preconnection_config const &config, bool ipv4) noexcept -> bool {
  return std::ranges::all_of(config.properties, [&](auto const &property) {
    auto const value = effective(property.name, config.security.mode, ipv4);
    if (property.level == preference::require) {
      return value == true;
    }
    if (property.level == preference::prohibit) {
      return value == false;
    }

    return true;
  });
}

auto rank(preconnection_config const &config, bool ipv4) noexcept -> int {
  int score{};

  for (auto const &p : config.properties) {
    if (auto const value = effective(p.name, config.security.mode, ipv4)) {
      score += (p.level == preference::prefer && *value) ||
               (p.level == preference::avoid && !*value);
    }
  }

  return score;
}

auto bounded(operation_options options,
             std::chrono::milliseconds timeout) noexcept -> operation_options {
  options.deadline =
      std::min(options.deadline, std::chrono::steady_clock::now() + timeout);

  return options;
}

struct candidate {
  net::endpoint endpoint;
  std::size_t source;
  bool attempted{};
};

auto new_socket(net::endpoint const &endpoint) noexcept -> socket {
  return socket{::socket(endpoint.ipv4() ? AF_INET : AF_INET6,
                         SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
}

auto connected(channel &wire) noexcept -> result<bool> {
  if (!wire.connecting) {
    return true;
  }
  pollfd readiness{wire.fd.get(), POLLOUT, 0};
  int const n = ::poll(&readiness, 1, 0);
  if (n == 0 || (n < 0 && errno == EINTR)) {
    return false;
  }
  int status{};

  socklen_t size = sizeof(status);
  if (n < 0 ||
      ::getsockopt(wire.fd.get(), SOL_SOCKET, SO_ERROR, &status, &size) != 0 ||
      status != 0) {
    return fail(errc::socket_failed);
  }
  wire.connecting = false;

  return true;
}

struct cares_library {
  int const status{ares_library_init(ARES_LIB_INIT_ALL)};
  ~cares_library() {
    if (status == ARES_SUCCESS) {
      ares_library_cleanup();
    }
  }
};

} // namespace

auto fail(errc code) noexcept -> std::unexpected<error> {
  return std::unexpected(error{code});
}

auto interruption(operation_options const &options) noexcept
    -> std::optional<errc> {
  if (options.stop.stop_requested()) {
    return errc::stopped;
  }

  if (std::chrono::steady_clock::now() >= options.deadline) {
    return errc::expired;
  }

  return std::nullopt;
}

auto dns_identity(std::string const &text) noexcept -> bool {
  if (text.empty() || text.size() > 253) {
    return false;
  }

  std::size_t characters{};

  char previous = '.';

  for (auto const c : text) {
    if (c == '.') {
      if (characters == 0 || previous == '-') {
        return false;
      }

      characters = 0;
    } else {
      bool const alphanumeric = (c >= 'a' && c <= 'z') ||
                                (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9');
      if ((!alphanumeric && !(characters > 0 && c == '-')) ||
          characters == 63) {
        return false;
      }

      ++characters;
    }

    previous = c;
  }

  return characters != 0 && previous != '-';
}

auto numeric_identity(net::endpoint const &address) -> std::string {
  std::array<char, INET6_ADDRSTRLEN> text{};
  auto const *ipv4 = address.ipv4();
  auto const *bytes =
      ipv4 ? ipv4->octets.data() : address.ipv6()->octets.data();
  return inet_ntop(ipv4 ? AF_INET : AF_INET6, bytes, text.data(), text.size())
             ? text.data()
             : "";
}

auto valid_security(security_options const &config) noexcept -> bool {
  if (config.mode == security_mode::plaintext) {
    return config.trust_file.empty() && config.certificate_file.empty() &&
           config.private_key_file.empty() && config.peer_identity.empty();
  }

  return config.mode == security_mode::authenticated_tls &&
         config.certificate_file.empty() == config.private_key_file.empty() &&
         !contains_nul(config.trust_file) &&
         !contains_nul(config.certificate_file) &&
         !contains_nul(config.private_key_file) &&
         (config.peer_identity.empty() ||
          (!contains_nul(config.peer_identity) &&
           (numeric(config.peer_identity) ||
            dns_identity(config.peer_identity))));
}

struct plan {
  preconnection_config config;
  bool ipv4{};
  bool ipv6{};
};

struct resolution_state {
  struct query {
    resolution_state *owner;
    std::size_t index;
    host_service const *remote;
  };

  std::shared_ptr<plan const> selected;
  operation_options options;
  std::vector<candidate> candidates;
  std::vector<query> queries;
  std::size_t pending_queries{};
  std::array<pollfd, max_selectors> sockets{};
  std::size_t socket_count{};
  std::optional<errc> provider_error;
  bool resolving_names{};
  // Destruction may invoke callbacks. Retire the channel before callback data.
  std::unique_ptr<ares_channel_t, decltype(&ares_destroy)> channel{
      nullptr, ares_destroy};

  resolution_state(std::shared_ptr<plan const> source, operation_options opts)
      : selected(std::move(source)),
        options(bounded(opts, selected->config.race.timeout)) {
    auto const &config = selected->config;
    candidates.reserve(config.race.max_candidates);
    queries.reserve(config.remotes.size());

    std::array<candidate, max_selectors> numeric{};

    std::size_t count{};

    for (std::size_t i = 0; i != config.remotes.size(); ++i) {
      auto const &remote = config.remotes[i].remote;
      if (auto const *endpoint = std::get_if<net::endpoint>(&remote)) {
        numeric[count++] = {*endpoint, i};
      } else if (auto const *host = std::get_if<host_service>(&remote)) {
        queries.push_back({this, i, host});
      }
    }

    auto const targets = std::span{numeric}.first(count);

    std::ranges::sort(targets, {}, [&](auto const &target) {
      return std::pair{-rank(config, target.endpoint.ipv4() != nullptr),
                       target.source};
    });
    for (auto const &target : targets) {
      add(target.endpoint, target.source);
    }
  }

  void add(net::endpoint endpoint, std::size_t source) noexcept {
    if (candidates.size() == selected->config.race.max_candidates ||
        !(endpoint.ipv4() ? selected->ipv4 : selected->ipv6)) {
      return;
    }

    auto const duplicate =
        std::ranges::any_of(candidates, [&](auto const &previous) {
          return previous.source == source &&
                 same_endpoint(previous.endpoint, endpoint);
        });
    if (!duplicate) {
      candidates.push_back({endpoint, source});
    }
  }

  void update_socket(pollfd changed) noexcept {
    auto const active = std::span{sockets}.first(socket_count);

    auto entry = std::ranges::find(active, changed.fd, &pollfd::fd);
    if (!changed.events) {
      if (entry != active.end()) {
        *entry = sockets[--socket_count];
      }

      return;
    }

    if (entry != active.end()) {
      *entry = changed;
    } else if (socket_count < sockets.size()) {
      sockets[socket_count++] = changed;
    } else {
      provider_error = errc::limit_exceeded;
    }
  }

  // The upstream ares_sock_state_cb ABI fixes the order and types.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  static void socket_state(void *data, ares_socket_t fd, int readable,
                           int writable) noexcept {
    auto const events =
        static_cast<short>((readable ? static_cast<unsigned>(POLLIN) : 0U) |
                           (writable ? static_cast<unsigned>(POLLOUT) : 0U));
    static_cast<resolution_state *>(data)->update_socket({fd, events, 0});
  }

  static void complete_query(void *data, int status, int,
                             ares_addrinfo *addresses) noexcept {
    auto const &query = *static_cast<struct query *>(data);

    auto &self = *query.owner;

    --self.pending_queries;

    std::unique_ptr<ares_addrinfo, decltype(&ares_freeaddrinfo)> answer{
        addresses, ares_freeaddrinfo};

    if (status != ARES_SUCCESS) {
      if (status != ARES_EDESTRUCTION && status != ARES_ECANCELLED &&
          status != ARES_ENODATA && status != ARES_ENOTFOUND) {
        self.provider_error = status == ARES_ENOMEM ? errc::resource_exhausted
                                                    : errc::resolution_failed;
      }

      return;
    }

    for (auto const *node = answer->nodes; node != nullptr;
         node = node->ai_next) {
      auto bytes = std::span{reinterpret_cast<std::byte const *>(node->ai_addr),
                             static_cast<std::size_t>(node->ai_addrlen)};
      if (auto endpoint = decode_endpoint(bytes)) {
        self.add(*endpoint, query.index);
      }
    }
  }

  void start_dns() {
    if (queries.empty() ||
        candidates.size() == selected->config.race.max_candidates) {
      return;
    }

    static cares_library const library;

    if (library.status != ARES_SUCCESS) {
      provider_error = errc::resolution_failed;
      return;
    }

    auto const &config = selected->config;

    ares_options configuration{};

    configuration.sock_state_cb = socket_state;
    configuration.sock_state_cb_data = this;
    configuration.flags = ARES_FLAG_NOSEARCH | ARES_FLAG_NOALIASES;
    unsigned mask = ARES_OPT_SOCK_STATE_CB | ARES_OPT_FLAGS;
    std::array<char, 2> dns_only{'b', '\0'};
    if (config.nameserver) {
      configuration.lookups = dns_only.data();
      mask |= static_cast<unsigned>(ARES_OPT_LOOKUPS);
    }
    ares_channel_t *native{};
    if (ares_init_options(&native, &configuration, static_cast<int>(mask)) !=
        ARES_SUCCESS) {
      provider_error = errc::resolution_failed;
      return;
    }

    channel.reset(native);

    if (config.nameserver) {
      std::array<char, net::max_endpoint_text_size> text{};

      auto const address = net::format_endpoint(*config.nameserver, text);
      if (!address ||
          ares_set_servers_ports_csv(
              channel.get(), std::string{*address}.c_str()) != ARES_SUCCESS) {
        channel.reset();

        provider_error = errc::resolution_failed;

        return;
      }
    }

    ares_addrinfo_hints hints{};
    hints.ai_family = selected->ipv4 && selected->ipv6
                          ? AF_UNSPEC
                          : (selected->ipv4 ? AF_INET : AF_INET6);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = ARES_AI_NUMERICSERV | ARES_AI_NOSORT;
    for (auto &query : queries) {
      if (interruption(options)) {
        channel.reset();
        break;
      }

      auto const &item = *query.remote;

      auto const service = std::to_string(item.port);

      ++pending_queries;

      ares_getaddrinfo(channel.get(), item.host.c_str(), service.c_str(),
                       &hints, complete_query, &query);
      if (candidates.size() == config.race.max_candidates ||
          provider_error == errc::limit_exceeded) {
        channel.reset();
        break;
      }
    }

    resolving_names = pending_queries != 0;
  }

  void advance() noexcept {
    if (!resolving_names) {
      return;
    }

    auto const n = ::poll(sockets.data(), socket_count, 0);
    if (n < 0 && errno == EINTR) {
      return;
    }
    if (n < 0) {
      channel.reset();

      provider_error = errc::resolution_failed;
      resolving_names = false;

      return;
    }

    std::array<ares_fd_events_t, max_selectors> events{};

    std::size_t count{};
    for (auto const &fd : std::span{sockets}.first(socket_count)) {
      if (fd.revents != 0) {
        auto const ready = static_cast<unsigned>(fd.revents);
        constexpr unsigned exceptional = POLLERR | POLLHUP | POLLNVAL;
        auto const bad = ready & exceptional;
        unsigned int const mask =
            ((bad || (ready & static_cast<unsigned>(POLLIN)))
                 ? static_cast<unsigned>(ARES_FD_EVENT_READ)
                 : 0U) |
            ((bad || (ready & static_cast<unsigned>(POLLOUT)))
                 ? static_cast<unsigned>(ARES_FD_EVENT_WRITE)
                 : 0U);
        events[count++] = {fd.fd, mask};
      }
    }
    if (ares_process_fds(channel.get(), events.data(), count,
                         ARES_PROCESS_FLAG_NONE) != ARES_SUCCESS) {
      provider_error = errc::resolution_failed;

      channel.reset();
    } else if (candidates.size() == selected->config.race.max_candidates ||
               provider_error == errc::limit_exceeded) {
      channel.reset();
    }

    resolving_names = pending_queries != 0;
  }
};

struct listener_state {
  socket fd;
  net::endpoint local;
  listener_config config;
  context security{nullptr, SSL_CTX_free};
  bool accepting{};
};

struct establishment_state {
  operation_options options;
  std::unique_ptr<resolution_state> resolver;
  std::shared_ptr<listener_state> inbound;
  context security{nullptr, SSL_CTX_free};
  std::vector<std::unique_ptr<connection_state>> active;
  std::size_t attempts{};
  std::optional<errc> candidate_error;

  ~establishment_state() {
    active.clear();
    resolver.reset();

    if (inbound) {
      inbound->accepting = false;
    }
  }

  void save_failure(errc code) noexcept {
    // Keep an authentication failure visible if other candidates only failed
    // to connect. No candidate error stops another eligible candidate.
    if (!candidate_error || code == errc::authentication_failed ||
        (*candidate_error == errc::socket_failed && code == errc::tls_failed)) {
      candidate_error = code;
    }
  }

  auto launch(candidate const &target) -> result<void> {
    auto const &config = resolver->selected->config;

    auto const &selector = config.remotes[target.source];

    auto connection = std::make_unique<connection_state>();
    auto &wire = connection->wire;

    wire.fd = new_socket(target.endpoint);
    if (!wire.fd || (!selector.interface.empty() &&
                     ::setsockopt(wire.fd.get(), SOL_SOCKET, SO_BINDTODEVICE,
                                  selector.interface.c_str(),
                                  selector.interface.size() + 1) != 0)) {
      return fail(errc::socket_failed);
    }
    auto const address = encode_endpoint(target.endpoint);
    if (::connect(wire.fd.get(),
                  reinterpret_cast<sockaddr const *>(&address.storage),
                  address.size) != 0) {
      if (errno != EINPROGRESS && errno != EINTR) {
        return fail(errc::socket_failed);
      }
      wire.connecting = true;
    }
    if (security) {
      auto identity = config.security.peer_identity;
      if (identity.empty()) {
        auto const *host = std::get_if<host_service>(&selector.remote);
        identity = host ? host->host : numeric_identity(target.endpoint);
      }
      if (auto enabled = wire.enable_tls(security, identity, false); !enabled) {
        return enabled;
      }
    }

    connection->limits = config.messages;
    auto &selected = connection->selected;

    selected.peer = target.endpoint;
    selected.security = config.security.mode;
    selected.interface = selector.interface;
    selected.requested.reserve(config.properties.size());

    for (auto const &p : config.properties) {
      selected.requested.push_back(
          {p, effective(p.name, config.security.mode, target.endpoint.ipv4())});
    }

    active.push_back(std::move(connection));

    return {};
  }

  auto try_accept() -> result<void> {
    if (!active.empty()) {
      return {};
    }

    sockaddr_storage storage{};

    socklen_t size = sizeof(storage);
    socket fd{::accept4(inbound->fd.get(),
                        reinterpret_cast<sockaddr *>(&storage), &size,
                        SOCK_NONBLOCK | SOCK_CLOEXEC)};
    if (!fd) {
      return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ||
                     errno == ECONNABORTED
                 ? result<void>{}
                 : fail(errc::socket_failed);
    }
    auto peer =
        decode_endpoint(std::as_bytes(std::span{&storage, 1}).first(size));
    if (!peer) {
      return fail(errc::socket_failed);
    }

    auto connection = std::make_unique<connection_state>();
    connection->wire.fd = std::move(fd);

    auto const &config = inbound->config;
    if (auto enabled = connection->wire.enable_tls(
            inbound->security, config.security.peer_identity, true);
        !enabled) {
      return enabled;
    }

    connection->limits = config.messages;
    connection->selected.peer = *peer;
    connection->selected.security = config.security.mode;
    active.push_back(std::move(connection));

    return {};
  }

  auto advance() -> result<std::unique_ptr<connection_state>> {
    if (auto stop = interruption(options)) {
      return fail(*stop);
    }

    if (inbound) {
      if (auto accepted = try_accept(); !accepted) {
        return std::unexpected(accepted.error());
      }
    } else {
      resolver->advance();
      auto const &config = resolver->selected->config;

      while (active.size() < config.race.max_concurrent &&
             attempts < config.race.max_attempts) {
        if (auto stop = interruption(options)) {
          return fail(*stop);
        }

        auto candidates = std::span{resolver->candidates};

        auto next =
            std::ranges::max_element(candidates, {}, [&](auto const &c) {
              return c.attempted ? -1
                                 : rank(config, c.endpoint.ipv4() != nullptr);
            });
        if (next == candidates.end() || next->attempted) {
          break;
        }

        next->attempted = true;
        ++attempts;

        if (auto attempt = launch(*next); !attempt) {
          save_failure(attempt.error().code);
        }
      }
    }
    for (auto it = active.begin(); it != active.end();) {
      if (auto stop = interruption(options)) {
        return fail(*stop);
      }

      auto &wire = (*it)->wire;

      auto ready = connected(wire);
      if (ready && *ready) {
        ready = wire.handshake();
      }
      if (!ready) {
        if (inbound) {
          return std::unexpected(ready.error());
        }

        save_failure(ready.error().code);
        it = active.erase(it);
      } else if (*ready) {
        if (wire.tls) {
          (*it)->selected.tls_version = SSL_get_version(wire.tls.get());
          (*it)->selected.cipher = SSL_get_cipher_name(wire.tls.get());
        }
        if (auto stop = interruption(options)) {
          return fail(*stop);
        }

        return std::move(*it);
      } else {
        ++it;
      }
    }
    if (!inbound && active.empty() &&
        (attempts == resolver->selected->config.race.max_attempts ||
         (!resolver->resolving_names &&
          std::ranges::all_of(resolver->candidates, &candidate::attempted)))) {
      return fail(candidate_error.value_or(
          resolver->provider_error.value_or(errc::no_eligible_candidate)));
    }

    return nullptr;
  }
};

} // namespace detail

using detail::fail;
using detail::interruption;

auto query_capabilities() noexcept -> capabilities {
  return {.authenticated_tls = true,
          .plaintext = true,
          .early_data = false,
          .rendezvous = false};
}

auto rendezvous() noexcept -> result<void> { return fail(errc::unsupported); }

preconnection::preconnection(std::shared_ptr<detail::plan const> value) noexcept
    : plan_(std::move(value)) {}

auto preconnection::make(preconnection_config config) noexcept
    -> result<preconnection> {
  try {
    auto const &race = config.race;

    detail::normalize_host(config.security.peer_identity);

    if (config.remotes.empty() ||
        config.remotes.size() > detail::max_selectors ||
        config.properties.size() > detail::max_selectors ||
        race.max_candidates == 0 ||
        race.max_candidates > detail::max_selectors || race.max_attempts == 0 ||
        race.max_attempts > race.max_candidates || race.max_concurrent == 0 ||
        race.max_concurrent > race.max_attempts ||
        race.timeout <= std::chrono::milliseconds::zero() ||
        race.timeout > std::chrono::hours{24} ||
        !detail::valid_security(config.security) ||
        !detail::valid_messages(config.messages) ||
        (config.nameserver && config.nameserver->port() == 0)) {
      return fail(errc::invalid_configuration);
    }
    for (auto it = config.remotes.begin(); it != config.remotes.end(); ++it) {
      auto const interface_ok = it->interface.size() < IFNAMSIZ &&
                                !detail::contains_nul(it->interface);
      if (auto const *endpoint = std::get_if<net::endpoint>(&it->remote)) {
        if (!interface_ok || endpoint->port() == 0) {
          return fail(errc::invalid_configuration);
        }
      } else if (auto *host = std::get_if<host_service>(&it->remote)) {
        detail::normalize_host(host->host);
        if (!interface_ok || host->port == 0 ||
            !detail::dns_identity(host->host)) {
          return fail(errc::invalid_configuration);
        }
      } else {
        return fail(errc::invalid_configuration);
      }
      if (std::ranges::any_of(
              std::ranges::subrange(config.remotes.begin(), it),
              [&](auto const &p) { return detail::same_remote(p, *it); })) {
        return fail(errc::invalid_configuration);
      }
    }
    for (auto it = config.properties.begin(); it != config.properties.end();
         ++it) {
      if (it->name.empty() || it->name.size() > 64 ||
          detail::contains_nul(it->name) || it->level > preference::prohibit ||
          std::ranges::find(
              std::ranges::subrange(config.properties.begin(), it), it->name,
              &property::name) != it) {
        return fail(errc::invalid_configuration);
      }
      if (!detail::effective(it->name, config.security.mode, true) &&
          (it->level == preference::require ||
           it->level == preference::prohibit)) {
        return fail(errc::unsupported);
      }
    }

    bool const ipv4 = detail::eligible(config, true);

    bool const ipv6 = detail::eligible(config, false);
    if (!ipv4 && !ipv6) {
      return fail(errc::no_eligible_candidate);
    }

    return preconnection{std::make_shared<detail::plan>(
        detail::plan{std::move(config), ipv4, ipv6})};
  } catch (std::bad_alloc const &) {
    return fail(errc::resource_exhausted);
  }
}

resolution::resolution(std::unique_ptr<detail::resolution_state> state) noexcept
    : state_(std::move(state)) {}
resolution::resolution(resolution &&) noexcept = default;
auto resolution::operator=(resolution &&) noexcept -> resolution & = default;
resolution::~resolution() = default;

auto preconnection::resolve(operation_options options) const noexcept
    -> result<resolution> {
  if (!plan_) {
    return fail(errc::closed);
  }
  try {
    auto state = std::make_unique<detail::resolution_state>(plan_, options);
    if (auto stop = interruption(state->options)) {
      return fail(*stop);
    }

    state->start_dns();
    if (auto stop = interruption(state->options)) {
      return fail(*stop);
    }

    return resolution{std::move(state)};
  } catch (std::bad_alloc const &) {
    return fail(errc::resource_exhausted);
  }
}

auto resolution::poll() noexcept -> progress<std::vector<net::endpoint>> {
  if (!state_) {
    return fail(errc::closed);
  }
  if (auto stop = interruption(state_->options)) {
    state_.reset();
    return fail(*stop);
  }

  state_->advance();
  if (auto stop = interruption(state_->options)) {
    state_.reset();
    return fail(*stop);
  }
  if (state_->resolving_names) {
    return std::nullopt;
  }

  auto state = std::move(state_);
  if (state->candidates.empty()) {
    return fail(state->provider_error.value_or(errc::no_eligible_candidate));
  }
  try {
    std::vector<net::endpoint> addresses;

    addresses.reserve(state->candidates.size());
    for (auto const &candidate : state->candidates) {
      if (std::ranges::none_of(addresses, [&](auto const &endpoint) {
            return detail::same_endpoint(endpoint, candidate.endpoint);
          })) {
        addresses.push_back(candidate.endpoint);
      }
    }

    return addresses;
  } catch (std::bad_alloc const &) {
    return fail(errc::resource_exhausted);
  }
}

establishment::establishment(
    std::unique_ptr<detail::establishment_state> state) noexcept
    : state_(std::move(state)) {}
establishment::establishment(establishment &&) noexcept = default;
auto establishment::operator=(establishment &&) noexcept
    -> establishment & = default;
establishment::~establishment() = default;

auto preconnection::initiate(operation_options options) const noexcept
    -> result<establishment> {
  if (!plan_) {
    return fail(errc::closed);
  }

  options = detail::bounded(options, plan_->config.race.timeout);
  if (auto stop = interruption(options)) {
    return fail(*stop);
  }

  auto context = detail::make_context(plan_->config.security, false);
  if (!context) {
    return std::unexpected(context.error());
  }

  auto dns = resolve(options);
  if (!dns) {
    return std::unexpected(dns.error());
  }
  try {
    auto state = std::make_unique<detail::establishment_state>();
    state->options = options;
    state->resolver = std::move(dns->state_);
    state->security = std::move(*context);
    state->active.reserve(plan_->config.race.max_concurrent);

    return establishment{std::move(state)};
  } catch (std::bad_alloc const &) {
    return fail(errc::resource_exhausted);
  }
}

auto establishment::poll() noexcept -> progress<connection> {
  if (!state_) {
    return fail(errc::closed);
  }
  try {
    auto step = state_->advance();
    if (!step || *step) {
      // Free all losing SSL engines and sockets and retire DNS callbacks before
      // publishing any terminal result or allowing a new accept operation.
      state_.reset();

      if (!step) {
        return std::unexpected(step.error());
      }

      return connection{std::move(*step)};
    }

    return std::nullopt;
  } catch (std::bad_alloc const &) {
    state_.reset();
    return fail(errc::resource_exhausted);
  }
}

listener::listener(std::shared_ptr<detail::listener_state> state) noexcept
    : state_(std::move(state)) {}
listener::~listener() = default;

auto listener::listen(listener_config config) noexcept -> result<listener> {
  detail::normalize_host(config.security.peer_identity);

  if (config.backlog <= 0 || config.backlog > 4096 ||
      !detail::valid_security(config.security) ||
      !detail::valid_messages(config.messages) ||
      (config.security.mode == security_mode::authenticated_tls &&
       config.security.certificate_file.empty())) {
    return fail(errc::invalid_configuration);
  }

  auto context = detail::make_context(config.security, true);
  if (!context) {
    return std::unexpected(context.error());
  }

  auto fd = detail::new_socket(config.local);
  auto const address = detail::encode_endpoint(config.local);

  if (!fd ||
      ::bind(fd.get(), reinterpret_cast<sockaddr const *>(&address.storage),
             address.size) != 0 ||
      ::listen(fd.get(), config.backlog) != 0) {
    return fail(errc::socket_failed);
  }

  sockaddr_storage bound{};

  socklen_t size = sizeof(bound);
  if (::getsockname(fd.get(), reinterpret_cast<sockaddr *>(&bound), &size) !=
      0) {
    return fail(errc::socket_failed);
  }

  auto local =
      detail::decode_endpoint(std::as_bytes(std::span{&bound, 1}).first(size));
  if (!local) {
    return fail(errc::socket_failed);
  }
  try {
    auto state = std::make_shared<detail::listener_state>();
    state->fd = std::move(fd);
    state->local = *local;
    state->config = std::move(config);
    state->security = std::move(*context);

    return listener{std::move(state)};
  } catch (std::bad_alloc const &) {
    return fail(errc::resource_exhausted);
  }
}

auto listener::local_endpoint() const noexcept -> result<net::endpoint> {
  if (!state_) {
    return fail(errc::closed);
  }

  return state_->local;
}

auto listener::accept(operation_options options) noexcept
    -> result<establishment> {
  if (!state_) {
    return fail(errc::closed);
  }
  if (state_->accepting) {
    return fail(errc::busy);
  }

  options = detail::bounded(options, detail::default_timeout);
  if (auto stop = interruption(options)) {
    return fail(*stop);
  }
  try {
    auto pending = std::make_unique<detail::establishment_state>();
    pending->options = options;
    pending->active.reserve(1);
    pending->inbound = state_;
    state_->accepting = true;

    return establishment{std::move(pending)};
  } catch (std::bad_alloc const &) {
    return fail(errc::resource_exhausted);
  }
}

} // namespace sched_flow::transport

#include "lifecycle.hpp"

#include <ares.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <cstdlib>

namespace {

lifecycle::observations *current{};

struct query {
  lifecycle::observations *owner{};
  ares_addrinfo_callback callback{};
  void *context{};
};

std::array<query, 64> queries{};

// c-ares fixes the callback types and argument order.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void observe_query(void *context, int status, int timeouts,
                   ares_addrinfo *answer) {
  auto &slot = *static_cast<query *>(context);

  auto const saved = slot;

  slot = {};

  saved.callback(saved.context, status, timeouts, answer);

  ++saved.owner->dns_completed;
  if (status == ARES_EDESTRUCTION) {
    ++saved.owner->dns_destroyed;
  }
}

} // namespace

lifecycle::observations::observations() noexcept {
  if (current) {
    std::abort();
  }

  current = this;
}

lifecycle::observations::~observations() {
  if (dns_completed != dns_started) {
    std::abort();
  }

  current = nullptr;
}

// The linker requires these ABI spellings for --wrap.
// NOLINTBEGIN(bugprone-reserved-identifier)
extern "C" decltype(SSL_do_handshake) __real_SSL_do_handshake;
extern "C" decltype(SSL_free) __real_SSL_free;
extern "C" decltype(ares_getaddrinfo) __real_ares_getaddrinfo;

extern "C" int __wrap_SSL_do_handshake(SSL *ssl) {
  bool const client = current && !SSL_is_server(ssl);
  if (client &&
      std::ranges::find(current->clients, ssl) == current->clients.end()) {
    if (current->client_count == current->clients.size()) {
      std::abort();
    }

    current->clients[current->client_count++] = ssl;
  }

  int const result = __real_SSL_do_handshake(ssl);
  if (client && result == 1) {
    ++current->client_successes;
  }

  return result;
}

extern "C" void __wrap_SSL_free(SSL *ssl) {
  if (current && ssl &&
      std::ranges::find(current->clients, ssl) != current->clients.end()) {
    ++current->client_releases;
  }

  __real_SSL_free(ssl);
}

extern "C" void __wrap_ares_getaddrinfo(ares_channel_t *channel,
                                        char const *node, char const *service,
                                        ares_addrinfo_hints const *hints,
                                        ares_addrinfo_callback callback,
                                        void *data) {
  if (!current) {
    __real_ares_getaddrinfo(channel, node, service, hints, callback, data);
    return;
  }

  auto pending = std::ranges::find(queries, nullptr, &query::owner);
  if (pending == queries.end()) {
    std::abort();
  }

  *pending = {current, callback, data};
  ++current->dns_started;

  __real_ares_getaddrinfo(channel, node, service, hints, observe_query,
                          &*pending);
}
// NOLINTEND(bugprone-reserved-identifier)

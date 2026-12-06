#include "provider.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace sched_flow::transport::detail {
namespace {

auto would_block() noexcept -> bool {
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

auto bio_read(BIO *bio, char *data, std::size_t size, std::size_t *count)
    -> int {
  BIO_clear_retry_flags(bio);
  *count = 0;

  auto n =
      ::recv(static_cast<socket *>(BIO_get_data(bio))->get(), data, size, 0);
  if (n > 0) {
    *count = static_cast<std::size_t>(n);
    return 1;
  }
  if (n < 0 && would_block()) {
    BIO_set_retry_read(bio);
  }
  return 0;
}

auto bio_write(BIO *bio, char const *data, std::size_t size, std::size_t *count)
    -> int {
  BIO_clear_retry_flags(bio);
  *count = 0;
  auto n = ::send(static_cast<socket *>(BIO_get_data(bio))->get(), data, size,
                  MSG_NOSIGNAL);
  if (n >= 0) {
    *count = static_cast<std::size_t>(n);
    return 1;
  }
  if (would_block()) {
    BIO_set_retry_write(bio);
  }
  return 0;
}

auto socket_bio() noexcept -> BIO_METHOD * {
  static int const index = BIO_get_new_index();
  if (index < 0) {
    return nullptr;
  }
  auto const type = static_cast<unsigned>(index) |
                    static_cast<unsigned>(BIO_TYPE_SOURCE_SINK);
  auto *method =
      BIO_meth_new(static_cast<int>(type), "sched-flow nonblocking TCP");
  if (method &&
      (!BIO_meth_set_read_ex(method, bio_read) ||
       !BIO_meth_set_write_ex(method, bio_write) ||
       !BIO_meth_set_ctrl(method, [](BIO *, int cmd, long, void *) -> long {
         return cmd == BIO_CTRL_FLUSH ? 1 : 0;
       }))) {
    BIO_meth_free(method);
    return nullptr;
  }
  return method;
}

auto verify_identity(SSL *tls, std::string const &identity,
                     bool server) noexcept -> bool {
  if (identity.empty()) {
    return server;
  }

  std::array<std::byte, 16> binary{};

  auto *param = SSL_get0_param(tls);
  if (::inet_pton(AF_INET, identity.c_str(), binary.data()) == 1 ||
      ::inet_pton(AF_INET6, identity.c_str(), binary.data()) == 1) {
    return X509_VERIFY_PARAM_set1_ip_asc(param, identity.c_str()) == 1;
  }
  X509_VERIFY_PARAM_set_hostflags(param,
                                  X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS |
                                      X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
  return X509_VERIFY_PARAM_set1_host(param, identity.data(), identity.size()) ==
             1 &&
         (server || SSL_set_tlsext_host_name(tls, identity.c_str()) == 1);
}

auto transfer_status(int reason) noexcept -> io_status {
  if (reason == SSL_ERROR_WANT_READ || reason == SSL_ERROR_WANT_WRITE) {
    return io_status::pending;
  }
  return reason == SSL_ERROR_ZERO_RETURN ? io_status::end : io_status::failed;
}

} // namespace

socket::socket(socket &&other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
auto socket::operator=(socket &&other) noexcept -> socket & {
  if (this != &other) {
    reset();

    fd_ = std::exchange(other.fd_, -1);
  }

  return *this;
}
socket::~socket() { reset(); }
void socket::reset() noexcept {
  if (fd_ >= 0) {
    // Linux closes the descriptor even on EINTR; retry could close a new fd.
    ::close(std::exchange(fd_, -1));
  }
}

auto make_context(security_options const &config, bool server) noexcept
    -> result<context> {
  context ctx{nullptr, SSL_CTX_free};
  if (config.mode == security_mode::plaintext) {
    return ctx;
  }
  // Never invoke an interactive password prompt when loading a key.
  ERR_clear_error();

  ctx.reset(SSL_CTX_new(server ? TLS_server_method() : TLS_client_method()));
  if (!ctx || SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1 ||
      SSL_CTX_set_max_early_data(ctx.get(), 0) != 1 ||
      SSL_CTX_set_recv_max_early_data(ctx.get(), 0) != 1 ||
      SSL_CTX_set_num_tickets(ctx.get(), 0) != 1) {
    return fail(errc::tls_failed);
  }
  SSL_CTX_set_options(ctx.get(), SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_TICKET);
  SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_OFF);
  SSL_CTX_set_verify(ctx.get(),
                     SSL_VERIFY_PEER |
                         (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0),
                     nullptr);
  SSL_CTX_set_default_passwd_cb(ctx.get(),
                                [](char *, int, int, void *) { return 0; });
  if ((config.trust_file.empty()
           ? SSL_CTX_set_default_verify_paths(ctx.get())
           : SSL_CTX_load_verify_locations(ctx.get(), config.trust_file.c_str(),
                                           nullptr)) != 1) {
    return fail(errc::authentication_failed);
  }
  if (!config.certificate_file.empty() &&
      (SSL_CTX_use_certificate_chain_file(
           ctx.get(), config.certificate_file.c_str()) != 1 ||
       SSL_CTX_use_PrivateKey_file(ctx.get(), config.private_key_file.c_str(),
                                   SSL_FILETYPE_PEM) != 1 ||
       SSL_CTX_check_private_key(ctx.get()) != 1)) {
    return fail(errc::authentication_failed);
  }
  return ctx;
}

auto channel::enable_tls(context const &ctx, std::string const &identity,
                         bool server) noexcept -> result<void> {
  if (!ctx) {
    return {};
  }

  ERR_clear_error();

  tls.reset(SSL_new(ctx.get()));

  method.reset(socket_bio());
  if (!tls || !method) {
    return fail(errc::tls_failed);
  }
  if (!verify_identity(tls.get(), identity, server)) {
    return fail(errc::authentication_failed);
  }

  auto *bio = BIO_new(method.get());
  if (!bio) {
    return fail(errc::resource_exhausted);
  }

  BIO_set_data(bio, &fd);
  BIO_set_init(bio, 1);

  SSL_set_bio(tls.get(), bio, bio);
  if (server) {
    SSL_set_accept_state(tls.get());
  } else {
    SSL_set_connect_state(tls.get());
  }

  return {};
}

auto channel::handshake() noexcept -> result<bool> {
  if (!tls) {
    return true;
  }

  ERR_clear_error();

  int const status = SSL_do_handshake(tls.get());
  if (status == 1) {
    if (SSL_get_verify_result(tls.get()) != X509_V_OK ||
        !SSL_get0_peer_certificate(tls.get())) {
      return fail(errc::authentication_failed);
    }
    return true;
  }
  int const reason = SSL_get_error(tls.get(), status);
  if (transfer_status(reason) == io_status::pending) {
    return false;
  }

  auto const provider_reason = ERR_GET_REASON(ERR_peek_last_error());
  return fail(SSL_get_verify_result(tls.get()) != X509_V_OK ||
                      provider_reason ==
                          SSL_R_PEER_DID_NOT_RETURN_A_CERTIFICATE ||
                      provider_reason == SSL_R_TLSV13_ALERT_CERTIFICATE_REQUIRED
                  ? errc::authentication_failed
                  : errc::tls_failed);
}

auto channel::read(std::span<std::byte> bytes) noexcept -> io_step {
  if (tls) {
    ERR_clear_error();

    std::size_t count{};
    int const status =
        SSL_read_ex(tls.get(), bytes.data(), bytes.size(), &count);

    return status == 1
               ? io_step{io_status::ready, count}
               : io_step{transfer_status(SSL_get_error(tls.get(), status))};
  }

  auto const count = ::recv(fd.get(), bytes.data(), bytes.size(), 0);
  if (count > 0) {
    return {io_status::ready, static_cast<std::size_t>(count)};
  }
  if (count == 0) {
    return {io_status::end};
  }

  return {would_block() ? io_status::pending : io_status::failed};
}

auto channel::write(std::span<std::byte const> bytes) noexcept -> io_step {
  if (tls) {
    ERR_clear_error();

    std::size_t count{};
    int const status =
        SSL_write_ex(tls.get(), bytes.data(), bytes.size(), &count);

    return status == 1
               ? io_step{io_status::ready, count}
               : io_step{transfer_status(SSL_get_error(tls.get(), status))};
  }
  auto const count = ::send(fd.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
  if (count > 0) {
    return {io_status::ready, static_cast<std::size_t>(count)};
  }

  return {count < 0 && would_block() ? io_status::pending : io_status::failed};
}

auto channel::shutdown_send() noexcept -> io_step {
  if (tls) {
    ERR_clear_error();

    int const status = SSL_shutdown(tls.get());
    // Zero confirms our close_notify; the peer alert is read through next().
    return {status >= 0 ? io_status::ready
                        : transfer_status(SSL_get_error(tls.get(), status))};
  }
  return {::shutdown(fd.get(), SHUT_WR) == 0
              ? io_status::ready
              : (would_block() ? io_status::pending : io_status::failed)};
}

void channel::reset() noexcept {
  tls.reset();
  method.reset();
  fd.reset();
}

} // namespace sched_flow::transport::detail

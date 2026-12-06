#include "send/requests.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace sched_flow::io::uring;

void check(bool value, char const *message) {
  if (!value) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

void suffixes_and_independent_barriers() {
  send_requests requests{3};

  send_lifetime first;

  send_lifetime later;

  requests.track(1, first);
  check(requests.observe({1, IORING_CQE_F_MORE, 3}) == send_event::transfer,
        "normal result was not decoded as transfer progress");
  check(!first.releases_order(false) && !first.reusable(),
        "short transfer released the order or memory barrier");
  requests.track(2, first);
  requests.observe({2, IORING_CQE_F_MORE, 5});
  check(requests.available() && first.releases_order(true) && !first.reusable(),
        "terminal byte count did not separate the order and memory barriers");
  requests.track(3, later);
  check(!requests.available(),
        "live suffixes did not consume independent slots");
  requests.observe({3, 0, 7});

  check(
      later.reusable() && !first.reusable(),
      "a no-F_MORE result left a release obligation or released another send");

  check(requests.observe({2, IORING_CQE_F_NOTIF, -1}) ==
            send_event::notification,
        "a signed notification value was classified as a transfer error");
  check(!first.reusable() && requests.available(),
        "out-of-order notification released more than one suffix");
  check(requests.observe({1, IORING_CQE_F_NOTIF, 42}) ==
            send_event::notification,
        "a positive notification value was classified as transfer progress");
  check(first.reusable(), "last notification did not release payload memory");
}

void error_and_cancel() {
  send_requests requests{2};

  send_lifetime send;
  requests.track(1, send);
  requests.observe({1, IORING_CQE_F_MORE, 2});
  requests.track(2, send);
  requests.observe({2, IORING_CQE_F_MORE, -ECANCELED});
  check(!send.reusable() && !requests.available(),
        "an error with F_MORE discarded a notification obligation");
  check(requests.observe({42, 0, 0}) == send_event::untracked &&
            !send.reusable() && !requests.available(),
        "an independent cancel result released a suffix record");
  requests.observe({1, IORING_CQE_F_NOTIF, 0});
  check(!send.reusable(), "cancelled suffix no longer protected its memory");
  requests.observe({2, IORING_CQE_F_NOTIF, -1});
  check(send.reusable(), "error notifications did not retire the send");
  requests.track(3, send);
  requests.observe({3, 0, -EPIPE});
  check(send.reusable(), "error without F_MORE retained the buffer");
  check(requests.observe({3, IORING_CQE_F_NOTIF, 0}) == send_event::untracked,
        "notification matched an already retired request");
}
} // namespace

int main() {
  suffixes_and_independent_barriers();

  error_and_cancel();
}

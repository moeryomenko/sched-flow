#include "accept/batch.hpp"

#include <cerrno>
#include <cstdlib>

namespace {
using sched_flow::io::uring::direct_accept::batch;

void check(bool condition) {
  if (!condition)
    std::abort();
}
} // namespace

int main() {
  batch accepts;
  check(!accepts.next_slot());
  check(accepts.target({1, IORING_CQE_F_MORE | IORING_CQE_F_SOCK_NONEMPTY}));
  check(accepts.cancel_started());
  check(accepts.cancel_done({-EALREADY, 0}));
  // The cancel ACK cannot retire the target or its range; a late shot still
  // has an installation obligation and delivery is in CQE order.
  check(!accepts.next_slot() && !accepts.reusable());
  check(!accepts.target({1, IORING_CQE_F_MORE}));
  check(!accepts.target({2, IORING_CQE_F_MORE}));
  check(accepts.target({0, IORING_CQE_F_MORE}));
  check(accepts.target({-ECANCELED, 0}));
  check(!accepts.target({0, 0}));
  check(accepts.next_slot() == 1 && !accepts.reusable());
  check(accepts.closed(1) && !accepts.reusable());
  check(accepts.next_slot() == 0 && !accepts.closed(1));
  check(accepts.closed(0) && accepts.reusable());

  batch reverse;
  check(reverse.target({0, IORING_CQE_F_MORE}));
  check(reverse.cancel_started());
  check(!reverse.target({-ECANCELED, IORING_CQE_F_MORE}));
  check(reverse.target({-ENFILE, IORING_CQE_F_SOCK_NONEMPTY}));
  check(reverse.error() == ENFILE);
  check(!reverse.next_slot() && !reverse.reusable());
  check(reverse.cancel_done({-ENOENT, 0}));
  check(reverse.next_slot() == 0 && reverse.closed(0) && reverse.reusable());

  batch empty;
  check(empty.cancel_started());
  check(empty.target({-ECANCELED, 0}));
  check(!empty.reusable() && !empty.cancel_done({0, IORING_CQE_F_MORE}));
  check(empty.cancel_done({0, 0}) && empty.reusable());
}

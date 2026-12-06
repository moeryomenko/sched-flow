#include "bundle/suffix.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>

namespace {
using namespace sched_flow::io::uring;
namespace memory = sched_flow::memory;

void check(bool valid) {
  if (!valid)
    std::abort();
}

void receive_wrap_and_partial_tail() {
  constexpr std::array offered{bundle_buffer{73, 4}, bundle_buffer{11, 6}};
  receive_bundle_batch batch{offered, 65535};
  const auto decoded = batch.observe(
      {1, (73U << IORING_CQE_BUFFER_SHIFT) | IORING_CQE_F_BUFFER, 7});
  if (!decoded)
    std::abort();

  check(decoded->final && decoded->size == 2);
  check(decoded->slices[0] == bundle_slice{73, 1, 4});
  check(decoded->slices[1] == bundle_slice{11, 0, 3});

  check(batch.confirmed() == 7 && batch.consumed() == 2);
}

void send_continuation_and_suffix() {
  constexpr std::array offered{bundle_buffer{91, 4}, bundle_buffer{92, 6},
                               bundle_buffer{93, 8}};
  send_bundle_batch batch{offered, 0};
  const auto first = batch.observe({2,
                                    (91U << IORING_CQE_BUFFER_SHIFT) |
                                        IORING_CQE_F_BUFFER | IORING_CQE_F_MORE,
                                    4});
  check(first && !first->final && batch.confirmed() == 4);
  check(!batch.observe({2,
                        (92U << IORING_CQE_BUFFER_SHIFT) | IORING_CQE_F_BUFFER |
                            IORING_CQE_F_MORE,
                        3}));
  check(!batch.observe(
      {2, (91U << IORING_CQE_BUFFER_SHIFT) | IORING_CQE_F_BUFFER, 4}));
  const auto last = batch.observe(
      {2, (92U << IORING_CQE_BUFFER_SHIFT) | IORING_CQE_F_BUFFER, 3});
  check(last && last->final && last->size == 1);

  check(batch.confirmed() == 7 && batch.consumed() == 2);
  check(!batch.observe({2, 0, 0}));

  memory::root_account account;
  check(account.configure(18, 1, 3).has_value());
  memory::unit_slot first_unit{account};
  memory::unit_slot partial_unit{account};
  memory::unit_slot untouched_unit{account};

  std::array<std::byte, 4> first_bytes{};

  std::array<std::byte, 6> partial_bytes{};

  std::array<std::byte, 8> untouched_bytes{};
  const std::array requests{
      memory::reserve_request{&first_unit, first_bytes, first_bytes.size()},
      memory::reserve_request{&partial_unit, partial_bytes,
                              partial_bytes.size()},
      memory::reserve_request{&untouched_unit, untouched_bytes,
                              untouched_bytes.size()}};

  std::array<memory::reservation, 3> reservations;
  check(account.try_reserve(requests, reservations).has_value());

  std::array<memory::const_buffer_lease, 3> frozen;
  for (std::size_t i = 0; i != requests.size(); ++i)
    frozen[i] = *memory::const_buffer_lease::slice(
        reservations[i].materialize(), 0, requests[i].bytes);

  std::array<memory::const_buffer_lease, 3> suffix;
  check(retain_send_suffix(frozen, batch.confirmed(), suffix) == 2);
  frozen = {}; // Model target and unregistration retirement.
  check(first_unit.idle() && !partial_unit.idle() && !untouched_unit.idle());

  check(suffix[0].bytes().data() == partial_bytes.data() + 3 &&
        suffix[0].bytes().size() == 3);
  check(suffix[1].bytes().data() == untouched_bytes.data() &&
        suffix[1].bytes().size() == untouched_bytes.size());
  suffix = {};

  check(partial_unit.idle() && untouched_unit.idle());
}

void validate_terminal_metadata() {
  constexpr std::array offered{bundle_buffer{73, 4}, bundle_buffer{11, 6}};
  constexpr auto selected =
      (73U << IORING_CQE_BUFFER_SHIFT) | IORING_CQE_F_BUFFER;
  receive_bundle_batch receive{offered, 0};
  check(!receive.observe({3, selected, 11}));
  check(!receive.observe({3, selected | IORING_CQE_F_MORE, 4}));
  check(!receive.observe({3, selected | IORING_CQE_F_NOTIF, 0}));
  check(!receive.observe({3, 74U << IORING_CQE_BUFFER_SHIFT, -ECANCELED}));
  const auto ended = receive.observe({3, selected, 0});
  check(ended && ended->final && ended->size == 1 &&
        ended->slices[0] == bundle_slice{73, 0, 0});

  check(receive.confirmed() == 0 && receive.consumed() == 1);

  constexpr std::array send_order{bundle_buffer{73, 4}, bundle_buffer{74, 6}};
  send_bundle_batch send{send_order, 0};
  check(!send.observe({4, selected | IORING_CQE_F_MORE, -ECANCELED}));
  check(!send.observe({4, selected | IORING_CQE_F_MORE, 10}));
  check(send.observe({4, selected | IORING_CQE_F_MORE, 4}).has_value());
  const auto cancelled = send.observe({4, 0, -ECANCELED});
  check(cancelled && cancelled->final && cancelled->size == 0 &&
        send.confirmed() == 4 && send.consumed() == 1);

  constexpr std::array full{bundle_buffer{73, 4}, bundle_buffer{74, 6},
                            bundle_buffer{75, 3}, bundle_buffer{76, 2}};
  send_bundle_batch full_send{full, 0};
  const auto sent = full_send.observe({5, selected, 15});
  check(sent && sent->final && sent->size == send_bundle_leases &&
        full_send.consumed() == full.size() && full_send.confirmed() == 15);
}

void segment_account_is_bounded() {
  for (unsigned length = 1; length <= 65536; ++length) {
    const auto extent = send_segment_extent(length);
    check((length - 1) / extent + 1 <= send_segments_per_lease);
  }

  check(send_segment_extent(1) == 32 && send_segment_extent(4096) == 32 &&
        send_segment_extent(65536) == 512);
}
} // namespace

int main() {
  receive_wrap_and_partial_tail();

  send_continuation_and_suffix();

  validate_terminal_metadata();

  segment_account_is_bounded();
}

#include "receive.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace sched_flow::io::uring::nic {

receive_lease::receive_lease(std::atomic<bool> &held,
                             std::span<std::byte const> bytes) noexcept
    : held_(&held), bytes_(bytes) {}

receive_lease::receive_lease(receive_lease &&other) noexcept
    : held_(std::exchange(other.held_, nullptr)),
      bytes_(std::exchange(other.bytes_, {})) {}

auto receive_lease::operator=(receive_lease &&other) noexcept
    -> receive_lease & {
  if (this != &other) {
    reset();

    held_ = std::exchange(other.held_, nullptr);
    bytes_ = std::exchange(other.bytes_, {});
  }

  return *this;
}

receive_lease::~receive_lease() { reset(); }

void receive_lease::reset() noexcept {
  if (held_)
    held_->store(false, std::memory_order_release);
}

receive_area::receive_area(std::span<std::byte> backing, area_geometry geometry)
    : backing_(backing), chunk_(geometry.chunk_size), token_(geometry.token),
      fragments_(geometry.fragment_budget) {}

receive_area::~receive_area() {
  if (last_id_ && !detached_ && !ring_closed_)
    std::terminate();
}

bool receive_area::arm(io_uring_sqe &sqe, receive_request request) noexcept {
  auto const bytes = request.bytes;
  if (sealed_ || !requests_retired() || request.id <= last_id_ ||
      request.fd < 0 || !bytes || bytes > std::numeric_limits<int>::max() ||
      request.cq_space < bytes + 2 || bytes > fragments_.size() - used_ ||
      !std::has_single_bit(chunk_) || backing_.empty() ||
      backing_.size() % chunk_ ||
      backing_.size() > (std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT) ||
      (token_ & ~IORING_ZCRX_AREA_MASK))
    return false;

  sqe = {};

  io_uring_prep_rw(IORING_OP_RECV_ZC, &sqe, request.fd, nullptr, bytes, 0);
  sqe.ioprio = IORING_RECV_MULTISHOT;
  sqe.zcrx_ifq_idx = request.ifq;
  sqe.user_data = request.id;
  last_id_ = target_ = request.id;
  remaining_ = bytes;

  return true;
}

bool receive_area::cancel(io_uring_sqe &sqe, std::uint64_t id) noexcept {
  if (ring_closed_ || !target_ || last_id_ != target_ || id <= last_id_)
    return false;

  seal();

  sqe = {};

  io_uring_prep_cancel64(&sqe, target_, 0);

  sqe.user_data = id;
  last_id_ = cancel_ = id;

  return true;
}

auto receive_area::complete(std::uint64_t id, unsigned flags, int result,
                            io_uring_zcrx_cqe extra) noexcept
    -> std::expected<receive_lease, receive_error> {
  if (ring_closed_ || !id || (id != target_ && id != cancel_))
    return std::unexpected(receive_error::unexpected_identity);

  if (id == cancel_ && !flags && result <= 0) {
    cancel_ = 0;
    if (result == 0 || result == -ENOENT || result == -EALREADY)
      return receive_lease{};
    return std::unexpected(receive_error::invalid_completion);
  }
  if (id == target_ && !flags && result <= 0) {
    target_ = 0;
    // Zero after exhausting the cap completes the finite shot. A shorter
    // zero result indicates EOF for this TCP profile.
    if (result < 0 || remaining_)
      seal();

    return receive_lease{};
  }
  if (id == target_ && flags == IORING_CQE_F_MORE && result > 0) {
    auto const offset = extra.off & ~IORING_ZCRX_AREA_MASK;
    auto const size = static_cast<std::uint32_t>(result);
    if (!extra.__pad && (extra.off & IORING_ZCRX_AREA_MASK) == token_ &&
        offset < backing_.size() && size <= chunk_ - (offset % chunk_) &&
        size <= remaining_ &&
        std::ranges::none_of(
            fragments_,
            [&](auto const &value) {
              auto const outstanding =
                  value.refill.off & ~IORING_ZCRX_AREA_MASK;
              return value.refill.len &&
                     offset < outstanding + value.refill.len &&
                     outstanding < offset + size;
            })) {
      auto const slot = std::ranges::find_if(
          fragments_, [](auto const &value) { return !value.refill.len; });
      if (slot != fragments_.end()) {
        remaining_ -= size;
        ++used_;
        slot->refill = {.off = extra.off, .len = size, .__pad = 0};
        slot->held.store(true, std::memory_order_relaxed);

        return receive_lease{slot->held, backing_.subspan(offset, size)};
      }
    }
  }

  // Seal admission without exposing untrusted bytes or guessing ownership.
  // The dedicated registration's teardown must scrub any unreturned refs.
  seal();

  return std::unexpected(receive_error::invalid_completion);
}

auto receive_area::complete_cqe32(io_uring_cqe const &cqe) noexcept
    -> std::expected<receive_lease, receive_error> {
  io_uring_zcrx_cqe extra{};
  if (target_ && cqe.user_data == target_ && cqe.flags == IORING_CQE_F_MORE &&
      cqe.res > 0) {
    std::memcpy(&extra, cqe.big_cqe, sizeof(extra));
  }
  return complete(cqe.user_data, cqe.flags, cqe.res, extra);
}

bool receive_area::observe_close_cqe(io_uring_cqe const &cqe) noexcept {
  if (!sealed_ || ring_closed_ || cqe.res < -4095)
    return false;
  if (cqe.res > 0)
    return target_ && cqe.user_data == target_ &&
           cqe.flags == IORING_CQE_F_MORE;
  return complete(cqe.user_data, cqe.flags, cqe.res, {}).has_value();
}

bool receive_area::refill_one(std::uint32_t const &head, std::uint32_t &tail,
                              std::span<io_uring_zcrx_rqe> entries) noexcept {
  if (detached_ || ring_closed_ || !std::has_single_bit(entries.size()))
    return false;

  auto const write = IO_URING_READ_ONCE(tail);
  if (write - io_uring_smp_load_acquire(&head) >= entries.size())
    return false;

  auto const slot = std::ranges::find_if(fragments_, [](auto const &value) {
    return value.refill.len && !value.held.load(std::memory_order_acquire);
  });
  if (slot == fragments_.end())
    return false;

  entries[write & (entries.size() - 1)] = slot->refill;
  io_uring_smp_store_release(&tail, write + 1U);

  slot->refill = {};
  --used_;

  return true;
}

bool receive_area::has_held_leases() const noexcept {
  return std::ranges::any_of(fragments_, [](auto const &value) {
    return value.held.load(std::memory_order_acquire);
  });
}

bool receive_area::can_detach() const noexcept {
  return sealed_ && (requests_retired() || ring_closed_) && !has_held_leases();
}

bool receive_area::confirm_detached() noexcept {
  if (!can_detach())
    return false;

  detached_ = true;

  return true;
}

} // namespace sched_flow::io::uring::nic

#include "nic/receive.hpp"
#include "nic/registration.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>

namespace {
using sched_flow::io::uring::nic::receive_area;
using sched_flow::io::uring::nic::receive_error;
using sched_flow::io::uring::nic::receive_request;
using sched_flow::io::uring::nic::register_receive_queue;

enum class register_reply : std::uint8_t {
  success,
  unsupported,
  bad_offsets,
  bad_chunk
};
register_reply reply;
unsigned registrations;
std::size_t page_size;

void check(bool condition, char const *message) {
  if (!condition) {
    std::fputs(message, stderr);
    std::abort();
  }
}
} // namespace

extern "C" int __wrap_io_uring_register_ifq(io_uring *,
                                            io_uring_zcrx_ifq_reg *ifq) {
  ++registrations;

  auto &area = *reinterpret_cast<io_uring_zcrx_area_reg *>(ifq->area_ptr);
  auto const &region =
      *reinterpret_cast<io_uring_region_desc *>(ifq->region_ptr);
  check(ifq->if_idx == 9 && ifq->if_rxq == 0 && !ifq->flags &&
            ifq->rq_entries == 4 && !area.flags && area.len == page_size &&
            region.flags == IORING_MEM_REGION_TYPE_USER &&
            region.size == page_size,
        "request a real NIC queue without copying or import flags");
  if (reply == register_reply::unsupported)
    return -EOPNOTSUPP;
  ifq->zcrx_id = 7;
  ifq->rx_buf_len = reply == register_reply::bad_chunk ? 0 : page_size;
  ifq->offsets.head = 0;
  ifq->offsets.tail = 64;
  ifq->offsets.rqes = reply == register_reply::bad_offsets ? page_size : 128;
  area.rq_area_token = std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT;
  return 0;
}

namespace {
void register_and_validate_geometry() {
  auto const page = sysconf(_SC_PAGESIZE);
  check(page > 0, "system page size is available");
  page_size = static_cast<std::size_t>(page);
  auto *pages = mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE,
                     MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  check(pages != MAP_FAILED, "test allocations");
  auto *bytes = static_cast<std::byte *>(pages);
  std::span backing{bytes, page_size};
  std::span refill{bytes + page_size, page_size};

  io_uring ring{};

  auto const expect_error = [](auto const &result, int error) {
    return !result && result.error() == error;
  };
  check(expect_error(register_receive_queue(ring, 9, 0, backing, refill, 4),
                     EINVAL),
        "registration requires CQE32 and owner setup flags");
  ring.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
               IORING_SETUP_CQE32;
  check(expect_error(register_receive_queue(ring, 9, 0, backing, backing, 4),
                     EINVAL) &&
            expect_error(
                register_receive_queue(ring, 9, 0, backing, refill, 32768),
                EINVAL) &&
            registrations == 0,
        "reject aliasing and undersized refill mappings before registration");

  reply = register_reply::unsupported;
  check(expect_error(register_receive_queue(ring, 9, 0, backing, refill, 4),
                     EOPNOTSUPP) &&
            registrations == 1,
        "unsupported registration does not retry or fall back");
  reply = register_reply::bad_offsets;
  check(expect_error(register_receive_queue(ring, 9, 0, backing, refill, 4),
                     EPROTO),
        "reject out-of-bounds refill entries returned by the kernel");
  reply = register_reply::bad_chunk;
  check(expect_error(register_receive_queue(ring, 9, 0, backing, refill, 4),
                     EPROTO),
        "reject unreported chunk size");
  reply = register_reply::success;

  auto queue = register_receive_queue(ring, 9, 0, backing, refill, 4);
  check(queue && queue->id == 7 && queue->chunk_size == page_size &&
            queue->area_token == (std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT) &&
            reinterpret_cast<std::byte const *>(queue->head) == refill.data() &&
            reinterpret_cast<std::byte *>(queue->tail) == refill.data() + 64 &&
            reinterpret_cast<std::byte *>(queue->entries.data()) ==
                refill.data() + 128 &&
            queue->entries.size() == 4,
        "validated reply identifies the exact refill mapping");
  check(munmap(pages, 2 * page_size) == 0, "release synthetic mappings");
}

void receive_and_retire() {
  std::array<std::byte, 32> backing{};
  backing[3] = std::byte{42};
  constexpr auto token = std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT;
  receive_area area{backing,
                    {.chunk_size = 16, .token = token, .fragment_budget = 8}};

  io_uring_sqe sqe{};
  check(!area.arm(sqe, {.fd = 3, .id = 1, .bytes = 9, .cq_space = 12}),
        "reject unreserved fragment burst");
  check(!area.arm(sqe, {.fd = 3, .id = 1, .bytes = 8, .cq_space = 9}),
        "reserve CQ slots for both final events");
  check(area.arm(sqe, {.fd = 3, .id = 1, .bytes = 8, .cq_space = 10}) &&
            sqe.opcode == IORING_OP_RECV_ZC && sqe.fd == 3 &&
            sqe.zcrx_ifq_idx == 0 && sqe.len == 8 &&
            sqe.ioprio == IORING_RECV_MULTISHOT && sqe.user_data == 1,
        "prepare finite multishot receive");
  check(!area.arm(sqe, {.fd = 3, .id = 2, .bytes = 1, .cq_space = 3}),
        "only one live target");
  check(area.cancel(sqe, 2) && sqe.opcode == IORING_OP_ASYNC_CANCEL &&
            sqe.addr == 1 && sqe.user_data == 2,
        "cancel has a separate identity");
  check(area.complete(2, 0, -ENOENT, {}).has_value() &&
            !area.requests_retired() && !area.cancel(sqe, 3),
        "cancellation cannot retire target");
  alignas(io_uring_cqe)
      std::array<std::byte, sizeof(io_uring_cqe) + sizeof(io_uring_zcrx_cqe)>
          cqe_storage{};
  auto *cqe = ::new (cqe_storage.data()) io_uring_cqe{};
  cqe->user_data = 1;
  cqe->flags = IORING_CQE_F_MORE;
  cqe->res = 2;

  io_uring_zcrx_cqe const extra{.off = token | 3U, .__pad = 0};
  std::memcpy(cqe_storage.data() + sizeof(io_uring_cqe), &extra, sizeof(extra));

  auto first = area.complete_cqe32(*cqe);
  auto second =
      area.complete(1, IORING_CQE_F_MORE, 2, {.off = token | 6U, .__pad = 0});
  check(first && second && first->bytes().data() == &backing[3] &&
            first->bytes().size() == 2 && first->bytes()[0] == std::byte{42} &&
            second->bytes().size() == 2,
        "lease exact fragments even within the same chunk");
  check(area.complete(1, 0, -ECANCELED, {}).has_value() &&
            area.requests_retired() && !area.can_detach(),
        "request final cannot retire leases");

  std::array<io_uring_zcrx_rqe, 1> entries{};
  std::uint32_t head = UINT32_MAX;
  std::uint32_t tail = UINT32_MAX;
  auto retained = std::move(*first);
  *first = {};
  check(!area.refill_one(head, tail, entries) && tail == UINT32_MAX,
        "refill waits for the lease");
  retained = {};

  check(area.refill_one(head, tail, entries) && tail == 0 &&
            entries[0].off == (token | 3U) && entries[0].len == 2,
        "release publishes one exact refill and wraps tail");

  *second = {};

  check(!area.refill_one(head, tail, entries) && area.can_detach() &&
            !area.reusable(),
        "full refill ring and live device both gate reuse");
  head = 0;
  check(area.refill_one(head, tail, entries) && tail == 1 &&
            entries[0].off == (token | 6U),
        "refill retries after kernel head advances");
  head = 1;
  check(!area.refill_one(head, tail, entries) && !area.reusable(),
        "RQ head does not establish device release");
  check(area.confirm_detached() && area.reusable(),
        "backing becomes reusable after detach confirmation");
  check(!area.refill_one(head, tail, entries) && tail == 1,
        "detached area does not publish further refills");
}

void reject_malformed_completions() {
  std::array<std::byte, 32> backing{};
  constexpr auto token = std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT;
  receive_area area{backing,
                    {.chunk_size = 16, .token = token, .fragment_budget = 4}};

  io_uring_sqe sqe{};
  check(
      area.arm(sqe, {.fd = 3, .ifq = 1, .id = 4, .bytes = 4, .cq_space = 6}) &&
          sqe.zcrx_ifq_idx == 1,
      "arm validation request");
  check(area.complete(3, IORING_CQE_F_MORE, 1, {}) ==
            std::unexpected(receive_error::unexpected_identity),
        "reject stale target");
  check(area.complete(4, IORING_CQE_F_BUFFER, 1, {}) ==
                std::unexpected(receive_error::invalid_completion) &&
            area.complete(4, IORING_CQE_F_MORE, 1, {.off = 3, .__pad = 0}) ==
                std::unexpected(receive_error::invalid_completion) &&
            area.complete(4, IORING_CQE_F_MORE, 2,
                          {.off = token | 15U, .__pad = 0}) ==
                std::unexpected(receive_error::invalid_completion) &&
            area.complete(4, IORING_CQE_F_MORE, 1,
                          {.off = token | 32U, .__pad = 0}) ==
                std::unexpected(receive_error::invalid_completion),
        "reject foreign grammar and offsets");
  check(area.cancel(sqe, 5), "malformed completion allows cancellation");
  check(area.complete(4, 0, -ECANCELED, {}).has_value() &&
            !area.requests_retired() && !area.confirm_detached(),
        "target-first path still requires cancel CQE");
  check(area.complete(5, 0, -EALREADY, {}).has_value() &&
            area.requests_retired() && area.confirm_detached() &&
            area.reusable() &&
            !area.arm(sqe,
                      {.fd = 3, .ifq = 1, .id = 6, .bytes = 4, .cq_space = 6}),
        "both requests drain before detach; no rearm after detach");
}

void rearm_with_independent_fragment_credit() {
  std::array<std::byte, 16> backing{};
  receive_area area{backing, {.chunk_size = 16, .fragment_budget = 1}};

  io_uring_sqe sqe{};

  receive_request const first{.fd = 3, .id = 1, .bytes = 1, .cq_space = 3};
  auto second = first;

  second.id = 2;

  check(area.arm(sqe, first), "arm one-byte finite request");
  auto lease = area.complete(1, IORING_CQE_F_MORE, 1, {});
  check(lease && lease->bytes().size() == 1, "finite request returns data");

  check(area.complete(1, 0, 0, {}).has_value() && !area.arm(sqe, second),
        "request completion is independent of fragment credit");

  *lease = {};

  std::array<io_uring_zcrx_rqe, 1> entries{};

  std::uint32_t head{};

  std::uint32_t tail{};
  check(area.refill_one(head, tail, entries) && !area.arm(sqe, first) &&
            area.arm(sqe, second),
        "owner can rearm with new identity after publishing the refill");

  second.id = 3;

  check(area.complete(2, 0, 0, {}).has_value() && !area.arm(sqe, second) &&
            area.confirm_detached() && area.reusable(),
        "short zero final seals stream; detach can scrub pending RQEs");
}

void failed_cancel_leaves_target_live() {
  std::array<std::byte, 16> backing{};
  receive_area area{backing, {.chunk_size = 16, .fragment_budget = 1}};

  io_uring_sqe sqe{};
  check(area.arm(sqe, {.fd = 3, .id = 1, .bytes = 1, .cq_space = 3}) &&
            area.cancel(sqe, 2),
        "commit target and its cancellation");
  check(area.complete(2, 0, -EINVAL, {}) ==
                std::unexpected(receive_error::invalid_completion) &&
            !area.requests_retired() && !area.can_detach(),
        "report unexpected cancellation failure with target still live");
  check(area.complete(1, 0, -EIO, {}).has_value() && area.requests_retired() &&
            area.confirm_detached(),
        "target retires independently even after cancellation failure");
}
} // namespace

int main() {
  register_and_validate_geometry();

  receive_and_retire();

  reject_malformed_completions();

  rearm_with_independent_fragment_credit();

  failed_cancel_leaves_target_live();
}

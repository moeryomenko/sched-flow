#include "nic/registration.hpp"

#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstdint>
#include <limits>

namespace sched_flow::io::uring::nic {

auto register_receive_queue(io_uring &ring, std::uint32_t interface_index,
                            std::uint32_t queue, std::span<std::byte> backing,
                            std::span<std::byte> refill,
                            std::uint32_t refill_entries) noexcept
    -> std::expected<registered_receive_queue, int> {
  auto const page_size = sysconf(_SC_PAGESIZE);
  auto const backing_address = reinterpret_cast<std::uintptr_t>(backing.data());

  auto const refill_address = reinterpret_cast<std::uintptr_t>(refill.data());
  constexpr auto ring_flags = IORING_SETUP_SINGLE_ISSUER |
                              IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQE32;
  auto const entry_bytes =
      static_cast<std::uint64_t>(refill_entries) * sizeof(io_uring_zcrx_rqe);
  if ((ring.flags & ring_flags) != ring_flags || !interface_index ||
      queue == std::numeric_limits<std::uint32_t>::max() || page_size <= 0 ||
      backing.empty() || refill.empty() || backing_address % page_size ||
      refill_address % page_size || backing.size() % page_size ||
      refill.size() % page_size ||
      backing.size() > (std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT) ||
      !std::has_single_bit(refill_entries) || refill_entries > 32768U ||
      entry_bytes + 2 * sizeof(std::uint32_t) > refill.size() ||
      (backing_address <= refill_address
           ? refill_address - backing_address < backing.size()
           : backing_address - refill_address < refill.size()))
    return std::unexpected(EINVAL);

  // The kernel writes the refill ring layout and chunk size back here.
  // https://docs.kernel.org/networking/iou-zcrx.html#register-zc-rx
  io_uring_zcrx_area_reg area{};

  area.addr = backing_address;
  area.len = backing.size();

  io_uring_region_desc region{};

  region.user_addr = refill_address;
  region.size = refill.size();
  region.flags = IORING_MEM_REGION_TYPE_USER;

  io_uring_zcrx_ifq_reg registration{};

  registration.if_idx = interface_index;
  registration.if_rxq = queue;
  registration.rq_entries = refill_entries;
  registration.area_ptr = reinterpret_cast<std::uintptr_t>(&area);
  registration.region_ptr = reinterpret_cast<std::uintptr_t>(&region);

  auto const rc = io_uring_register_ifq(&ring, &registration);
  if (rc < 0)
    return std::unexpected(-rc);
  if (rc != 0)
    return std::unexpected(EPROTO);

  auto const head = registration.offsets.head;
  auto const tail = registration.offsets.tail;
  auto const entries = registration.offsets.rqes;

  auto const chunk_size = registration.rx_buf_len;
  if (registration.rq_entries != refill_entries ||
      !std::has_single_bit(chunk_size) || chunk_size < page_size ||
      backing.size() % chunk_size ||
      (area.rq_area_token & ~IORING_ZCRX_AREA_MASK) || head == tail ||
      entries > refill.size() || entry_bytes > refill.size() - entries ||
      entries < sizeof(std::uint32_t) ||
      head > entries - sizeof(std::uint32_t) ||
      tail > entries - sizeof(std::uint32_t) || head % alignof(std::uint32_t) ||
      tail % alignof(std::uint32_t) || entries % alignof(io_uring_zcrx_rqe))
    return std::unexpected(EPROTO);

  return registered_receive_queue{
      .id = registration.zcrx_id,
      .chunk_size = chunk_size,
      .area_token = area.rq_area_token,
      .head = reinterpret_cast<std::uint32_t const *>(refill.data() + head),
      .tail = reinterpret_cast<std::uint32_t *>(refill.data() + tail),
      .entries = {
          reinterpret_cast<io_uring_zcrx_rqe *>(refill.data() + entries),
          refill_entries}};
}

} // namespace sched_flow::io::uring::nic

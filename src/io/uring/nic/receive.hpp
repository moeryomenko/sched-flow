#pragma once

#include <liburing.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace sched_flow::net {
class hardware_receive_service;
}

namespace sched_flow::io::uring::nic {

enum class receive_error : std::uint8_t {
  unexpected_identity,
  invalid_completion
};

struct area_geometry {
  std::size_t chunk_size{};
  std::uint64_t token{};
  std::uint32_t fragment_budget{};
};

struct receive_request {
  int fd = -1;
  std::uint32_t ifq{};
  std::uint64_t id{};
  std::uint32_t bytes{};
  std::uint32_t cq_space{};
};

// The registered area and receive_area must outlive the last lease. A lease
// can move between threads; publication of its refill stays on the owner.
class receive_lease {
public:
  receive_lease() noexcept = default;
  receive_lease(receive_lease &&) noexcept;
  auto operator=(receive_lease &&) noexcept -> receive_lease &;
  ~receive_lease();

  [[nodiscard]] auto bytes() const noexcept -> std::span<std::byte const> {
    return bytes_;
  }

private:
  friend class receive_area;
  friend class sched_flow::net::hardware_receive_service;
  receive_lease(std::atomic<bool> &held,
                std::span<std::byte const> bytes) noexcept;
  void reset() noexcept;

  std::atomic<bool> *held_{};
  std::span<std::byte const> bytes_;
};

// Private decoder for a dedicated CQE32 owner, one area and one connected TCP
// socket. Creation allocates fragment records, then all operations are bounded
// and nonallocating. A fragment record tracks one kernel userspace reference,
// even if other fragments belong to the same hardware chunk.
class receive_area {
public:
  receive_area(std::span<std::byte> backing, area_geometry geometry);
  receive_area(receive_area const &) = delete;
  auto operator=(receive_area const &) -> receive_area & = delete;
  ~receive_area();

  // The owner supplies committed SQE storage and increasing identities.
  // cq_space is reserved CQE32 space for this request, including final target
  // and cancel. Use only with a kernel shown to honor the byte cap.
  [[nodiscard]] bool arm(io_uring_sqe &, receive_request) noexcept;
  [[nodiscard]] bool cancel(io_uring_sqe &, std::uint64_t id) noexcept;
  // Use only for a CQE read from a dedicated CQE32 ring. Copies payload
  // metadata before the owner can advance the CQ; final events have no data.
  [[nodiscard]] auto complete_cqe32(io_uring_cqe const &cqe) noexcept
      -> std::expected<receive_lease, receive_error>;
  // Feed snapshots copied from the CQE32 ring. Positive target results use
  // the extension; neither final target nor cancel results use it. A
  // successful empty lease is a non-data event.
  [[nodiscard]] auto complete(std::uint64_t id, unsigned flags, int result,
                              io_uring_zcrx_cqe extra) noexcept
      -> std::expected<receive_lease, receive_error>;
  // During close, account for terminal events without decoding positive
  // payloads, taking a lease, or making a kernel reference refillable.
  [[nodiscard]] bool observe_close_cqe(io_uring_cqe const &) noexcept;
  // Use the registered RQ; acquire the kernel head, then publish the entry
  // and tail with release ordering. A full ring leaves the record pending.
  [[nodiscard]] bool refill_one(std::uint32_t const &head, std::uint32_t &tail,
                                std::span<io_uring_zcrx_rqe> entries) noexcept;

  void seal() noexcept { sealed_ = true; }
  [[nodiscard]] bool sealed() const noexcept { return sealed_; }
  [[nodiscard]] bool requests_retired() const noexcept {
    return !target_ && !cancel_;
  }
  [[nodiscard]] bool has_held_leases() const noexcept;
  [[nodiscard]] bool can_detach() const noexcept;
  // Ring exit ends CQ access, but does not establish device release. The
  // dedicated owner must still protect the backing, even on malformed CQEs.
  void ring_closed() noexcept {
    seal();

    ring_closed_ = true;
  }
  // Call only after an independently established device/registration release
  // that also scrubs outstanding RQ references, never based on a CQE or RQ
  // head.
  [[nodiscard]] bool confirm_detached() noexcept;
  [[nodiscard]] bool reusable() const noexcept { return detached_; }

private:
  struct fragment {
    std::atomic<bool> held{};
    io_uring_zcrx_rqe refill{};
  };

  std::span<std::byte> backing_;
  std::size_t chunk_;
  std::uint64_t token_;
  std::vector<fragment> fragments_;
  std::size_t used_{};
  std::uint64_t last_id_{};
  std::uint64_t target_{};
  std::uint64_t cancel_{};
  std::uint32_t remaining_{};
  bool sealed_{};
  bool ring_closed_{};
  bool detached_{};
};

} // namespace sched_flow::io::uring::nic

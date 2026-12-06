#include <sched-flow/linux_uring/net.hpp>

#include <cerrno>
#include <utility>

#if SCHED_FLOW_URING_HAS_ZCRX
#include "nic/receive.hpp"
#include "nic/registration.hpp"

#include <fcntl.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <new>
#endif

#include <thread>

namespace sched_flow::net {
namespace {

auto error(int code) noexcept -> std::unexpected<std::error_code> {
  return std::unexpected(std::error_code{code, std::generic_category()});
}

#if SCHED_FLOW_URING_HAS_ZCRX
namespace nic = io::uring::nic;

constexpr unsigned round_bytes = 1024;
constexpr unsigned fragment_budget = 2 * round_bytes;
constexpr unsigned cq_entries = 2048;
constexpr unsigned rq_entries = 1024;
constexpr unsigned backing_pages = 1024;
constexpr unsigned service_limit = 4;
constexpr auto setup_flags = IORING_SETUP_SINGLE_ISSUER |
                             IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQE32 |
                             IORING_SETUP_CQSIZE;

// Reservations include quarantined mappings, so repeated ambiguous failures
// cannot accumulate ever more unreleasable backing in this process.
std::atomic<unsigned> reservations{};

struct descriptor {
  int fd = -1;
  ~descriptor() { reset(); }
  void reset() noexcept {
    if (fd >= 0)
      ::close(std::exchange(fd, -1));
  }
};

struct mapping {
  std::span<std::byte> bytes{};
  [[nodiscard]] bool reset() noexcept {
    if (!bytes.empty() && ::munmap(bytes.data(), bytes.size()) < 0)
      return false;

    bytes = {};

    return true;
  }
  auto allocate(std::size_t size) noexcept -> int {
    auto *address = ::mmap(nullptr, size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (address == MAP_FAILED)
      return errno;
    bytes = {static_cast<std::byte *>(address), size};
    if (::madvise(address, size, MADV_DONTFORK) < 0)
      return errno;
    return 0;
  }
};

struct live_identity {
  utsname kernel{};
  ethtool_drvinfo device{};
  ifreq interface{};
  std::uint64_t network_namespace{};
  std::uint64_t socket_cookie{};
  unsigned queue{};
  unsigned index{};

  [[nodiscard]] auto identity() const noexcept -> hardware_receive_identity {
    return {{true, index, queue, interface.ifr_name, device.bus_info,
             device.driver, device.fw_version, kernel.release, kernel.version},
            network_namespace,
            socket_cookie};
  }
};

template <class T>
auto socket_option(int fd, int option, T &value) noexcept -> int {
  socklen_t size = sizeof(value);
  if (::getsockopt(fd, SOL_SOCKET, option, &value, &size) < 0)
    return errno;
  return size == sizeof(value) ? 0 : EPROTO;
}

auto observe(int fd, io::linux_uring::hardware_receive_config const &config,
             live_identity &live) noexcept -> int {
  constexpr auto invalid_queue = std::numeric_limits<std::uint32_t>::max();
  live.queue = config.receive_queue.value_or(invalid_queue);
  if (live.queue == invalid_queue)
    return EINVAL;
  if (::uname(&live.kernel) < 0)
    return errno;
  if (!config.kernel_release.empty() &&
      (config.kernel_release != live.kernel.release ||
       config.kernel_build != live.kernel.version))
    return ESTALE;

  const auto descriptor_flags = ::fcntl(fd, F_GETFD);
  if (descriptor_flags < 0)
    return errno;
  if ((static_cast<unsigned>(descriptor_flags) & unsigned{FD_CLOEXEC}) == 0)
    return EINVAL;
  int value = 0;
  if (auto rc = socket_option(fd, SO_DOMAIN, value))
    return rc;
  if (value != AF_INET && value != AF_INET6)
    return EPROTONOSUPPORT;
  if (auto rc = socket_option(fd, SO_TYPE, value))
    return rc;
  if (value != SOCK_STREAM)
    return EPROTONOSUPPORT;
  if (auto rc = socket_option(fd, SO_PROTOCOL, value))
    return rc;
  if (value != IPPROTO_TCP)
    return EPROTONOSUPPORT;
  sockaddr_storage peer{};

  socklen_t length = sizeof(peer);
  if (::getpeername(fd, reinterpret_cast<sockaddr *>(&peer), &length) < 0)
    return errno;
  if (length < sizeof(sa_family_t) ||
      (peer.ss_family != AF_INET && peer.ss_family != AF_INET6))
    return EPROTONOSUPPORT;
  if (auto rc = socket_option(fd, SO_BINDTOIFINDEX, value))
    return rc;
  if (value <= 0 || static_cast<unsigned>(value) != config.interface_index)
    return EXDEV;

  descriptor control{::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)};
  if (control.fd < 0)
    return errno;
  std::uint64_t current_namespace = 0;
  if (auto rc = socket_option(control.fd, SO_NETNS_COOKIE, current_namespace))
    return rc;
  if (auto rc = socket_option(fd, SO_NETNS_COOKIE, live.network_namespace))
    return rc;
  if (!current_namespace || current_namespace != live.network_namespace)
    return EXDEV;
  if (auto rc = socket_option(fd, SO_COOKIE, live.socket_cookie))
    return rc;
  if (!live.socket_cookie)
    return EPROTO;

  auto &name = live.interface.ifr_name;
  std::ranges::copy(config.interface_name, name);
  if (::ioctl(control.fd, SIOCGIFINDEX, &live.interface) < 0)
    return errno;
  if (live.interface.ifr_ifindex <= 0 ||
      static_cast<unsigned>(live.interface.ifr_ifindex) !=
          config.interface_index)
    return ESTALE;
  live.index = config.interface_index;

  live.device.cmd = ETHTOOL_GDRVINFO;
  live.interface.ifr_data = reinterpret_cast<char *>(&live.device);
  if (::ioctl(control.fd, SIOCETHTOOL, &live.interface) < 0)
    return errno;
  // The UAPI arrays are fixed-size, and the callback receives string views.
  if (!std::memchr(live.device.bus_info, '\0', sizeof(live.device.bus_info)) ||
      !std::memchr(live.device.driver, '\0', sizeof(live.device.driver)) ||
      !std::memchr(live.device.fw_version, '\0',
                   sizeof(live.device.fw_version)))
    return EPROTO;
  if (config.nic != live.device.bus_info ||
      config.driver != live.device.driver ||
      config.firmware != live.device.fw_version)
    return ESTALE;

  ethtool_rxnfc queues{};
  queues.cmd = ETHTOOL_GRXRINGS;
  live.interface.ifr_data = reinterpret_cast<char *>(&queues);
  if (::ioctl(control.fd, SIOCETHTOOL, &live.interface) < 0)
    return errno;
  live.interface.ifr_data = nullptr;
  return live.queue < queues.data ? 0 : ENXIO;
}
#endif

} // namespace

struct hardware_receive_service::state {
  const std::thread::id owner = std::this_thread::get_id();
  bool used{};

  void check_owner() const noexcept {
    if (owner != std::this_thread::get_id())
      std::terminate();
  }

#if SCHED_FLOW_URING_HAS_ZCRX
  bool closing{};
  bool reserved{};
  bool registration_attempted{};
  bool released{};
  bool ring_live{};
  bool submit_failed{};
  bool eof{};
  int failure{};
  std::uint64_t id{};
  descriptor socket;
  mapping backing;
  mapping refill;
  io_uring ring{};
  nic::registered_receive_queue queue{};
  std::optional<nic::receive_area> area;
  std::shared_ptr<hardware_receive_deployment> deployment;
  live_identity live;

  ~state() {
    // The last shared owner may be a lease on a different thread. No SQ/CQ
    // work or deployment callback is allowed here. The plain ring fd was
    // never registered; queue_exit only unmaps its rings and closes the fd.
    stop_ring();
    socket.reset();

    if (registration_attempted && !released) {
      // Permanently quarantine both address ranges and their reservation.
      // Deleting C++ metadata does not return the mappings to the allocator.
      backing.bytes = {};
      refill.bytes = {};
      reserved = false;
    }

    static_cast<void>(release_storage());
  }

  [[nodiscard]] bool release_storage() noexcept {
    area.reset();

    const bool refill_released = refill.reset();
    if (!backing.reset() || !refill_released)
      return false;

    if (std::exchange(reserved, false))
      reservations.fetch_sub(1, std::memory_order_relaxed);

    return true;
  }

  auto setup() noexcept -> int {
    if (reservations.fetch_add(1, std::memory_order_relaxed) >= service_limit) {
      reservations.fetch_sub(1, std::memory_order_relaxed);
      return ENOSPC;
    }
    reserved = true;
    const auto page = ::sysconf(_SC_PAGESIZE);
    if (page < 4096 || page > 65536 ||
        !std::has_single_bit(static_cast<unsigned long>(page)))
      return EOPNOTSUPP;
    const auto page_size = static_cast<std::size_t>(page);
    // One header page, then room for the entries, rounded to whole pages.
    const auto refill_size =
        page_size + ((rq_entries * sizeof(io_uring_zcrx_rqe) + page_size - 1) &
                     ~(page_size - 1));
    if (auto rc = backing.allocate(backing_pages * page_size))
      return rc;

    if (auto rc = refill.allocate(refill_size))
      return rc;

    if (io_uring_major_version() != SCHED_FLOW_URING_MAJOR ||
        io_uring_minor_version() != SCHED_FLOW_URING_MINOR)
      return EOPNOTSUPP;
    io_uring_params params{};

    params.flags = setup_flags;
    params.cq_entries = cq_entries;

    if (auto rc = io_uring_queue_init_params(2, &ring, &params); rc < 0)
      return -rc;

    ring_live = true;
    // liburing can add NO_SQARRAY; neither SQ layout changes CQE32.
    if ((params.flags & ~IORING_SETUP_NO_SQARRAY) != setup_flags ||
        params.cq_entries != cq_entries || params.sq_entries != 2 ||
        (params.features & IORING_FEAT_NODROP) == 0)
      return EOPNOTSUPP;
    constexpr int opcodes = 256;

    alignas(io_uring_probe)
        std::array<std::byte,
                   sizeof(io_uring_probe) + opcodes * sizeof(io_uring_probe_op)>
            storage{};
    // Value-initialize the probe without list-initializing its flexible array.
    auto *probe = ::new (storage.data()) io_uring_probe();
    if (auto rc = io_uring_register_probe(&ring, probe, opcodes); rc < 0)
      return -rc;
    if (!io_uring_opcode_supported(probe, IORING_OP_RECV_ZC) ||
        !io_uring_opcode_supported(probe, IORING_OP_ASYNC_CANCEL))
      return EOPNOTSUPP;
    return 0;
  }

  void stop_ring() noexcept {
    if (!ring_live)
      return;

    if (area && area->has_held_leases())
      std::terminate(); // Ring exit can scrub the kernel refs for these bytes.
    ring_live = false;

    io_uring_queue_exit(&ring);

    if (area)
      area->ring_closed();
  }

  auto submit(io_uring_sqe const &request) noexcept -> int {
    auto *slot = io_uring_get_sqe(&ring);
    if (slot) {
      *slot = request;

      const auto count = io_uring_submit(&ring);
      if (count == 1)
        return 0;

      submit_failed = true;
      return count < 0 ? -count : EIO;
    }
    submit_failed = true;
    return EIO;
  }

  auto drive_events() noexcept -> int {
    if (io_uring_cq_has_overflow(&ring) ||
        IO_URING_READ_ONCE(*ring.cq.koverflow))
      return EOVERFLOW;
    const auto rc = io_uring_get_events(&ring);
    if (io_uring_cq_has_overflow(&ring) ||
        IO_URING_READ_ONCE(*ring.cq.koverflow))
      return EOVERFLOW;
    return rc < 0 && rc != -EINTR ? -rc : 0;
  }
#endif
};

hardware_receive_service::lease::lease(
    std::shared_ptr<state> owner, std::atomic<bool> *held,
    std::span<std::byte const> bytes) noexcept
    : state_(std::move(owner)), held_(held), bytes_(bytes) {}

hardware_receive_service::lease::lease(lease &&other) noexcept
    : lease(std::move(other.state_), std::exchange(other.held_, nullptr),
            std::exchange(other.bytes_, {})) {}

auto hardware_receive_service::lease::operator=(lease &&other) noexcept
    -> lease & {
  if (this != &other) {
    reset();

    state_ = std::move(other.state_);
    held_ = std::exchange(other.held_, nullptr);
    bytes_ = std::exchange(other.bytes_, {});
  }

  return *this;
}

hardware_receive_service::lease::~lease() { reset(); }

void hardware_receive_service::lease::reset() noexcept {
  bytes_ = {};

  if (auto *held = std::exchange(held_, nullptr))
    held->store(false, std::memory_order_release);

  state_.reset();
}

hardware_receive_service::hardware_receive_service()
    : state_(std::make_shared<state>()) {}

hardware_receive_service::~hardware_receive_service() {
  static_cast<void>(try_close());
}

auto hardware_receive_service::attach(
    int fd, io::linux_uring::hardware_receive_config const &config,
    std::shared_ptr<hardware_receive_deployment> deployment) noexcept
    -> std::expected<void, std::error_code> {
  auto &self = *state_;

  self.check_owner();
  if (std::exchange(self.used, true))
    return error(EALREADY);
  using io::linux_uring::hardware_receive_status;
  switch (io::linux_uring::hardware_receive_support(config)) {
  case hardware_receive_status::disabled:
  case hardware_receive_status::interface_unavailable:
    return error(EOPNOTSUPP);
  case hardware_receive_status::invalid_configuration:
    return error(EINVAL);
  case hardware_receive_status::unqualified:
    break;
  }
  if (!deployment)
    return error(EACCES);

#if SCHED_FLOW_URING_HAS_ZCRX
  if (config.interface_name.size() >= IFNAMSIZ ||
      config.interface_name.find('\0') != std::string_view::npos)
    return error(EINVAL);
  live_identity before;
  if (auto rc = observe(fd, config, before))
    return error(rc);
  if (!deployment->authorize(before.identity()))
    return error(EACCES);

  const auto fail = [&](int rc) {
    self.stop_ring();

    if (!self.registration_attempted)
      static_cast<void>(self.release_storage());

    return error(rc);
  };
  if (auto rc = self.setup())
    return fail(rc);

  // Recheck the namespace, socket and device immediately before registration.
  // The authorization contract excludes replacement and steering changes
  // during the attempt, including the interval after this snapshot.
  auto const authorized = before.identity();

  if (auto rc = observe(fd, authorized.configuration, self.live))
    return fail(rc);
  if (self.live.network_namespace != authorized.network_namespace ||
      self.live.socket_cookie != authorized.socket_cookie)
    return fail(ESTALE);
  self.deployment = std::move(deployment);
  self.registration_attempted = true;

  const auto queue = nic::register_receive_queue(
      self.ring, self.live.index, self.live.queue, self.backing.bytes,
      self.refill.bytes, rq_entries);
  if (!queue)
    return fail(queue.error());

  self.queue = *queue;
  try {
    self.area.emplace(self.backing.bytes,
                      nic::area_geometry{queue->chunk_size, queue->area_token,
                                         fragment_budget});
  } catch (std::bad_alloc const &) {
    return fail(ENOMEM);
  }
  self.socket.fd = fd;

  return {};
#else
  static_cast<void>(fd);
  return error(EOPNOTSUPP);
#endif
}

auto hardware_receive_service::poll() noexcept
    -> std::expected<event, std::error_code> {
  auto &self = *state_;

  self.check_owner();
#if SCHED_FLOW_URING_HAS_ZCRX
  if (self.closing || self.socket.fd < 0 || !self.area)
    return error(ENOTCONN);
  if (self.failure)
    return error(self.failure);

  auto &area = *self.area;

  const auto fail = [&](int rc) {
    area.seal();

    self.failure = rc;

    return error(rc);
  };

  auto const &rq = self.queue;
  if (IO_URING_READ_ONCE(*rq.tail) - io_uring_smp_load_acquire(rq.head) >
      rq.entries.size())
    return fail(EPROTO);
  for (unsigned count = 0;
       count != 32 && area.refill_one(*rq.head, *rq.tail, rq.entries);
       ++count) {
  }
  if (area.requests_retired()) {
    if (self.id) {
      if (auto rc = self.drive_events())
        return fail(rc);
      if (io_uring_cq_ready(&self.ring))
        return fail(EPROTO);
    }
    if (self.eof)
      return event{.eof = true};
    if (self.id >= std::numeric_limits<std::uint64_t>::max() - 1)
      return fail(EOVERFLOW);
    io_uring_sqe request{};
    if (!area.arm(request, {self.socket.fd, rq.id, self.id + 1, round_bytes,
                            cq_entries}))
      return event{}; // Lease/refill credit has not recovered yet.
    ++self.id;

    if (auto rc = self.submit(request))
      return fail(rc);
  }
  if (auto rc = self.drive_events())
    return fail(rc);

  io_uring_cqe *cqe = nullptr;
  if (!io_uring_cq_ready(&self.ring) ||
      !io_uring_peek_batch_cqe(&self.ring, &cqe, 1))
    return event{};

  const auto result = cqe->res;
  auto received = area.complete_cqe32(*cqe);

  io_uring_cq_advance(&self.ring, 1); // Dedicated fixed-width CQE32.
  if (!received || result < -4095)
    return fail(EPROTO);
  if (result < 0)
    return fail(-result);
  if (!result) {
    self.eof = area.sealed();
    return event{.eof = self.eof};
  }

  return event{lease{state_, std::exchange(received->held_, nullptr),
                     received->bytes()}};
#else
  return error(EOPNOTSUPP);
#endif
}

bool hardware_receive_service::try_close() noexcept {
  auto &self = *state_;

  self.check_owner();
  self.used = true;
#if SCHED_FLOW_URING_HAS_ZCRX
  self.closing = true;

  if (self.ring_live && self.area) {
    auto &area = *self.area;

    area.seal();
    // Publication is sealed on the issuer. Held flags can now only clear;
    // acquire-load their releases before letting ring exit scrub kernel refs.
    if (area.has_held_leases())
      return false;

    io_uring_sqe request{};
    if (!self.submit_failed && area.cancel(request, self.id + 1))
      static_cast<void>(self.submit(request));

    if (!self.submit_failed && !self.drive_events()) {
      // No new delivery or refills during close. An unresolved final event
      // cannot prevent ring exit, and exit alone never releases the mappings.
      io_uring_cqe *cqe = nullptr;
      for (unsigned i = 0; i != round_bytes + 2 && !area.requests_retired() &&
                           io_uring_cq_ready(&self.ring) &&
                           io_uring_peek_batch_cqe(&self.ring, &cqe, 1);
           ++i) {
        const auto valid = area.observe_close_cqe(*cqe);

        io_uring_cq_advance(&self.ring, 1);

        if (!valid)
          break;
      }
    }
  }

  self.stop_ring();
  self.socket.reset();

  if (self.registration_attempted && !self.released) {
    self.released = self.deployment->device_released(self.live.identity());

    if (!self.released)
      return false;

    self.deployment.reset();
  }

  if (self.area && !self.area->confirm_detached())
    return false;

  return self.release_storage();
#else
  return true;
#endif
}

} // namespace sched_flow::net

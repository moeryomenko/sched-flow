#include <sched-flow/linux_uring/net.hpp>

#include <liburing.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <memory>
#include <thread>
#include <utility>

namespace {
using sched_flow::io::linux_uring::hardware_receive_config;
using sched_flow::net::hardware_receive_deployment;
using sched_flow::net::hardware_receive_identity;
using sched_flow::net::hardware_receive_service;

constexpr auto token = std::uint64_t{1} << IORING_ZCRX_AREA_SHIFT;
constexpr auto budget = 1024;
constexpr std::size_t cq_size = 2048;
const hardware_receive_config request{.enable = true,
                                      .interface_index = 9,
                                      .receive_queue = 0,
                                      .interface_name = "synthetic",
                                      .nic = "bus",
                                      .driver = "driver",
                                      .firmware = "firmware",
                                      .kernel_release = "release",
                                      .kernel_build = "build"};

void check(bool condition, char const *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::abort();
  }
}

auto is_error(auto const &result, int code) -> bool {
  return !result &&
         result.error() == std::error_code{code, std::generic_category()};
}

struct observations {
  int fd = -1;
  unsigned bound_interface = 9;
  unsigned interface_index = 9;
  std::uint64_t ns = 31;
  std::uint64_t cookie = 44;
  std::uint64_t rx_queues = 2;
  bool no_opcode{};
  bool no_nodrop{};
  bool invalid_reply{};
  bool register_error{};
  bool cancel_completes{};
  bool target_first{};
  bool failed_queue_stop{};
  int submit_result = 1;
  std::thread::id issuer;
  std::thread::id exit_thread;
  unsigned inits{};
  unsigned registrations{};
  unsigned ring_exits{};
  unsigned socket_closes{};
  unsigned backing_unmaps{};
  unsigned refills_at_exit{};
  unsigned authorization_calls{};
  unsigned release_calls{};
  unsigned sq_head{};
  unsigned sq_flags{};
  unsigned cq_head{};
  unsigned cq_tail{};
  unsigned cq_overflow{};
  std::array<io_uring_sqe, 2> sqes{};
  std::array<io_uring_cqe, cq_size * 2> cqes{};
  unsigned arms{};
  unsigned cancels{};
  std::byte *backing{};
  std::byte *refill{};
  unsigned *rq_head{};
  unsigned *rq_tail{};
  io_uring_zcrx_rqe *rqes{};

  void push(std::uint64_t id, int result, unsigned flags = 0,
            std::uint64_t offset = 0, std::uint64_t pad = 0) {
    check(cq_tail - cq_head < cq_size, "test CQ capacity");
    auto *cqe = &cqes[(cq_tail++ & (cq_size - 1)) * 2];
    *cqe = {};
    cqe->user_data = id;
    cqe->res = result;
    cqe->flags = flags;

    const io_uring_zcrx_cqe extra{.off = offset, .__pad = pad};
    std::memcpy(static_cast<void *>(cqe + 1), &extra, sizeof(extra));
  }

  void open_socket() {
    fd = ::eventfd(0, EFD_CLOEXEC);
    check(fd >= 0, "test descriptor allocation");
  }
} fixture;

class deployment final : public hardware_receive_deployment {
public:
  bool authorized = true;
  bool release_observed{};
  bool swap_socket{};

  bool authorize(hardware_receive_identity const &identity) noexcept override {
    ++fixture.authorization_calls;

    check(identity.configuration.nic == request.nic &&
              identity.configuration.driver == request.driver &&
              identity.configuration.firmware == request.firmware &&
              identity.configuration.interface_name == request.interface_name &&
              identity.configuration.interface_index ==
                  request.interface_index &&
              identity.configuration.receive_queue == request.receive_queue &&
              identity.configuration.kernel_release == request.kernel_release &&
              identity.configuration.kernel_build == request.kernel_build &&
              identity.network_namespace == 31 && identity.socket_cookie == 44,
          "authorize the live identity");

    if (swap_socket)
      ++fixture.cookie;

    return authorized;
  }

  bool
  device_released(hardware_receive_identity const &identity) noexcept override {
    ++fixture.release_calls;

    check(std::this_thread::get_id() == fixture.issuer &&
              fixture.ring_exits == 1 &&
              (fixture.invalid_reply || fixture.register_error ||
               fixture.socket_closes == 1) &&
              fixture.backing_unmaps == 0 && identity.socket_cookie == 44 &&
              identity.configuration.receive_queue == request.receive_queue,
          "release observation follows ring exit and precedes unmap");

    return release_observed;
  }
};

auto reset() -> std::shared_ptr<deployment> {
  fixture = {};
  fixture.open_socket();

  return std::make_shared<deployment>();
}
} // namespace

extern "C" int __wrap_uname(utsname *name) {
  std::strcpy(name->release, "release");
  std::strcpy(name->version, "build");

  return 0;
}

extern "C" int __wrap_getsockopt(int fd, int level, int name, void *value,
                                 socklen_t *size) {
  check(level == SOL_SOCKET, "query socket identity");
  if (*size == sizeof(std::uint64_t)) {
    auto &output = *static_cast<std::uint64_t *>(value);
    switch (name) {
    case SO_NETNS_COOKIE:
      output = fd == fixture.fd ? fixture.ns : 31;

      return 0;
    case SO_COOKIE:
      output = fixture.cookie;

      return 0;
    default:
      std::abort();
    }
  }
  check(fd == fixture.fd && *size == sizeof(int), "query socket type");

  auto &output = *static_cast<int *>(value);
  switch (name) {
  case SO_DOMAIN:
    output = AF_INET6;
    return 0;
  case SO_TYPE:
    output = SOCK_STREAM;
    return 0;
  case SO_PROTOCOL:
    output = IPPROTO_TCP;
    return 0;
  case SO_BINDTOIFINDEX:
    output = static_cast<int>(fixture.bound_interface);

    return 0;
  default:
    std::abort();
  }
}

extern "C" int __wrap_getpeername(int fd, sockaddr *peer, socklen_t *size) {
  check(fd == fixture.fd && *size >= sizeof(sockaddr_in6),
        "check connected descriptor");
  peer->sa_family = AF_INET6;
  *size = sizeof(sockaddr_in6);

  return 0;
}

extern "C" int __wrap_ioctl(int, unsigned long op, ...) {
  va_list args;
  va_start(args, op);
  auto &iface = *va_arg(args, ifreq *);
  va_end(args);
  check(iface.ifr_name == request.interface_name, "inspect authorized name");
  if (op == SIOCGIFINDEX) {
    iface.ifr_ifindex = static_cast<int>(fixture.interface_index);
    return 0;
  }
  check(op == SIOCETHTOOL, "read-only ethtool inspection");
  auto const command = *reinterpret_cast<std::uint32_t *>(iface.ifr_data);
  if (command == ETHTOOL_GDRVINFO) {
    auto &info = *reinterpret_cast<ethtool_drvinfo *>(iface.ifr_data);
    std::strcpy(info.driver, "driver");
    std::strcpy(info.bus_info, "bus");
    std::strcpy(info.fw_version, "firmware");
  } else {
    check(command == ETHTOOL_GRXRINGS, "inspect RX queue count");
    reinterpret_cast<ethtool_rxnfc *>(iface.ifr_data)->data = fixture.rx_queues;
  }
  return 0;
}

extern "C" int __real_close(int);
extern "C" int __wrap_close(int fd) {
  if (fd == fixture.fd)
    ++fixture.socket_closes;

  return __real_close(fd);
}

extern "C" int __real_munmap(void *, std::size_t);
extern "C" int __wrap_munmap(void *address, std::size_t size) {
  if (address == fixture.backing || address == fixture.refill)
    ++fixture.backing_unmaps;

  return __real_munmap(address, size);
}

extern "C" int __wrap_io_uring_queue_init_params(unsigned entries,
                                                 io_uring *ring,
                                                 io_uring_params *params) {
  ++fixture.inits;
  fixture.issuer = std::this_thread::get_id();
  constexpr auto flags = IORING_SETUP_SINGLE_ISSUER |
                         IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_CQE32 |
                         IORING_SETUP_CQSIZE;
  check(entries == 2 && params->cq_entries == cq_size && params->flags == flags,
        "dedicated SQ and fixed-width CQE32 budget");
  params->features = fixture.no_nodrop ? 0 : IORING_FEAT_NODROP;
  params->flags |= IORING_SETUP_NO_SQARRAY; // liburing 2.15 adds this.
  params->sq_entries = entries;
  ring->flags = params->flags;
  ring->sq.khead = &fixture.sq_head;
  ring->sq.kflags = &fixture.sq_flags;
  ring->sq.sqes = fixture.sqes.data();
  ring->sq.ring_entries = entries;
  ring->sq.ring_mask = entries - 1;
  ring->cq.khead = &fixture.cq_head;
  ring->cq.ktail = &fixture.cq_tail;
  ring->cq.koverflow = &fixture.cq_overflow;
  ring->cq.cqes = fixture.cqes.data();
  ring->cq.ring_mask = cq_size - 1;
  ring->cq.ring_entries = cq_size;

  return 0;
}

extern "C" void __wrap_io_uring_queue_exit(io_uring *) {
  ++fixture.ring_exits;
  fixture.exit_thread = std::this_thread::get_id();

  if (fixture.rq_tail)
    fixture.refills_at_exit = *fixture.rq_tail;
  // Model an old device writing after exit scrubs an unreturned reference.
  if (fixture.failed_queue_stop)
    fixture.backing[0] = std::byte{99};
}

extern "C" int __wrap_io_uring_register_probe(io_uring *, io_uring_probe *probe,
                                              unsigned count) {
  check(count > IORING_OP_RECV_ZC, "probe covers receive opcode");

  probe->last_op = IORING_OP_RECV_ZC;
  probe->ops[IORING_OP_RECV_ZC].flags =
      fixture.no_opcode ? 0 : IO_URING_OP_SUPPORTED;
  probe->ops[IORING_OP_ASYNC_CANCEL].flags = IO_URING_OP_SUPPORTED;
  return 0;
}

extern "C" int __wrap_io_uring_register_ifq(io_uring *,
                                            io_uring_zcrx_ifq_reg *ifq) {
  ++fixture.registrations;

  auto &area = *reinterpret_cast<io_uring_zcrx_area_reg *>(ifq->area_ptr);
  auto const &region =
      *reinterpret_cast<io_uring_region_desc *>(ifq->region_ptr);
  const auto page = ::sysconf(_SC_PAGESIZE);
  check(ifq->if_idx == 9 && ifq->if_rxq == 0 && !ifq->flags &&
            ifq->rq_entries == 1024 && !area.flags && page > 0 &&
            area.len == 1024 * static_cast<std::uint64_t>(page) &&
            region.flags == IORING_MEM_REGION_TYPE_USER,
        "register approved device, never use NODEV/import");
  fixture.backing = reinterpret_cast<std::byte *>(area.addr);
  fixture.refill = reinterpret_cast<std::byte *>(region.user_addr);
  fixture.rq_head = reinterpret_cast<unsigned *>(fixture.refill);
  fixture.rq_tail = reinterpret_cast<unsigned *>(fixture.refill + 64);
  fixture.rqes = reinterpret_cast<io_uring_zcrx_rqe *>(fixture.refill + 128);
  ifq->rx_buf_len = page;
  ifq->zcrx_id = 7;
  ifq->offsets.head = 0;
  ifq->offsets.tail = 64;
  ifq->offsets.rqes = fixture.invalid_reply ? region.size : 128;
  area.rq_area_token = token;
  return fixture.register_error ? -EOPNOTSUPP : 0;
}

extern "C" int __wrap_io_uring_submit(io_uring *ring) {
  check(std::this_thread::get_id() == fixture.issuer && !fixture.ring_exits,
        "only the issuer may submit to the open ring");

  auto const &sqe = ring->sq.sqes[(ring->sq.sqe_tail - 1) & ring->sq.ring_mask];
  fixture.sq_head = ring->sq.sqe_tail;
  if (sqe.opcode == IORING_OP_RECV_ZC) {
    ++fixture.arms;
    check(sqe.fd == fixture.fd && sqe.zcrx_ifq_idx == 7 && sqe.len == budget &&
              sqe.ioprio == IORING_RECV_MULTISHOT &&
              sqe.user_data == fixture.arms,
          "submit a finite receive with the returned queue and new identity");
  } else {
    ++fixture.cancels;

    check(sqe.opcode == IORING_OP_ASYNC_CANCEL && sqe.addr == fixture.arms &&
              sqe.user_data == fixture.arms + 1,
          "submit separate cancellation of the active target");
    if (fixture.cancel_completes) {
      if (fixture.target_first)
        fixture.push(sqe.addr, -ECANCELED);
      fixture.push(sqe.user_data, 0);
      if (!fixture.target_first)
        fixture.push(sqe.addr, -ECANCELED);
    }
  }
  return fixture.submit_result;
}

extern "C" int __wrap_io_uring_get_events(io_uring *) {
  check(std::this_thread::get_id() == fixture.issuer && !fixture.ring_exits,
        "only the issuer may drive the open ring");

  return 0;
}

namespace {
void exercise_receive(bool target_first) {
  auto policy = reset();

  hardware_receive_service service;

  auto config = request;

  config.kernel_release =
      config.kernel_build = {}; // Live identity still supplied.
  check(service.attach(fixture.fd, config, policy).has_value(),
        "activate service");
  check(is_error(service.attach(fixture.fd, config, policy), EALREADY),
        "one attachment only");
  check(service.poll().has_value() && fixture.arms == 1, "arm on first poll");
  fixture.backing[12] = std::byte{42};
  fixture.push(1, budget, IORING_CQE_F_MORE, token | 12U);
  fixture.push(1, 0);

  auto event = service.poll();
  check(event && event->chunk.bytes().data() == fixture.backing + 12 &&
            event->chunk.bytes().size() == budget &&
            event->chunk.bytes()[0] == std::byte{42},
        "exact CQE32 slice is leased from the registration");

  auto final = service.poll();
  check(final && !final->eof && final->chunk.bytes().empty() &&
            *fixture.rq_tail == 0,
        "finite final neither ends the stream nor refills held bytes");

  std::thread release(
      [chunk = std::move(event->chunk)]() mutable { chunk = {}; });
  release.join();

  check(service.poll().has_value() && fixture.arms == 2 &&
            *fixture.rq_tail == 1 && fixture.rqes[0].off == (token | 12U) &&
            fixture.rqes[0].len == budget,
        "rearm with increasing ID and publish released slice exactly once");
  *fixture.rq_head = *fixture.rq_tail;
  fixture.push(2, 1, IORING_CQE_F_MORE, token | 12U);
  auto reused = service.poll();
  check(reused && reused->chunk.bytes().size() == 1,
        "accept refilled range again");

  fixture.cancel_completes = true;
  fixture.target_first = target_first;
  fixture.push(2, 1, IORING_CQE_F_MORE, token | 16U);
  check(!service.try_close() && fixture.cancels == 0 &&
            fixture.ring_exits == 0 && fixture.socket_closes == 0 &&
            fixture.release_calls == 0 && fixture.backing_unmaps == 0,
        "close must not start native teardown with a readable lease");
  check(is_error(service.poll(), ENOTCONN) &&
            fixture.cq_head + 1 == fixture.cq_tail && *fixture.rq_tail == 1,
        "a sealed owner cannot deliver the queued positive CQE");
  reused->chunk = {};
  check(is_error(service.poll(), ENOTCONN) && *fixture.rq_tail == 1,
        "a sealed owner cannot refill a returned lease");
  check(!service.try_close() && fixture.cancels == 1 &&
            fixture.ring_exits == 1 && fixture.cq_head == fixture.cq_tail &&
            fixture.socket_closes == 1 && fixture.release_calls == 1 &&
            fixture.backing_unmaps == 0 && fixture.refills_at_exit == 1,
        "cancel/drain cannot publish a refill or prove device retirement");

  policy->release_observed = true;

  check(service.try_close() && service.try_close() &&
            fixture.backing_unmaps == 2 && fixture.socket_closes == 1 &&
            fixture.release_calls == 2,
        "unmap both areas only after independent release and last lease");
}

void preconditions() {
  auto rejects = [](auto const &config, auto policy, int code) {
    hardware_receive_service service;
    check(is_error(service.attach(fixture.fd, config, std::move(policy)), code),
          "reject activation precondition");
    check(fixture.registrations == 0 && service.try_close() &&
              fixture.socket_closes == 0 && fixture.release_calls == 0,
          "rejection neither registers nor owns socket");
  };

  auto policy = reset();
  rejects(request, std::shared_ptr<deployment>{}, EACCES);
  auto config = request;

  config.enable = false;
  rejects(config, policy, EOPNOTSUPP);
  config = request;

  config.receive_queue.reset();
  rejects(config, policy, EINVAL);
  config = request;
  config.kernel_build = "different";
  rejects(config, policy, ESTALE);
  config = request;
  config.receive_queue = 2;
  rejects(config, policy, ENXIO);
  config = request;
  config.firmware = "different";
  rejects(config, policy, ESTALE);
  fixture.bound_interface = 8;
  rejects(request, policy, EXDEV);
  fixture.bound_interface = 9;
  fixture.interface_index = 10;
  rejects(request, policy, ESTALE);
  fixture.interface_index = 9;
  fixture.ns = 32;
  rejects(request, policy, EXDEV);
  fixture.ns = 31;
  policy->authorized = false;
  rejects(request, policy, EACCES);
  check(fixture.inits == 0, "no ring setup before authorization");

  policy->authorized = true;
  policy->swap_socket = true;
  rejects(request, policy, ESTALE);
  policy->swap_socket = false;
  fixture.cookie = 44;
  fixture.no_opcode = true;
  rejects(request, policy, EOPNOTSUPP);
  fixture.no_opcode = false;
  fixture.no_nodrop = true;
  rejects(request, policy, EOPNOTSUPP);
  check(fixture.ring_exits == 3 && ::close(fixture.fd) == 0,
        "close unsupported ring and leave fd to caller");
}

void ambiguous_registration(bool malformed_reply) {
  auto policy = reset();

  fixture.invalid_reply = malformed_reply;
  fixture.register_error = !malformed_reply;

  hardware_receive_service service;
  check(is_error(service.attach(fixture.fd, request, policy),
                 malformed_reply ? EPROTO : EOPNOTSUPP),
        "failed registration returns the error");
  check(fixture.registrations == 1 && fixture.ring_exits == 1 &&
            fixture.socket_closes == 0 && !service.try_close() &&
            fixture.backing_unmaps == 0,
        "ambiguous registration retains both mappings, not the socket");

  policy->release_observed = true;

  check(service.try_close() && fixture.backing_unmaps == 2 &&
            ::close(fixture.fd) == 0,
        "only independent release reclaims failed registration mappings");
}

void broken_receive(bool submit_failure) {
  auto policy = reset();

  hardware_receive_service service;
  check(service.attach(fixture.fd, request, policy).has_value(),
        "activate service");
  if (submit_failure) {
    fixture.submit_result = -EINTR;
    check(is_error(service.poll(), EINTR) && is_error(service.poll(), EINTR),
          "ambiguous submission is terminal and never retried");
  } else {
    check(service.poll().has_value(), "arm malformed observation case");
    fixture.push(1, 1, IORING_CQE_F_MORE, token, 1);
    check(is_error(service.poll(), EPROTO) && is_error(service.poll(), EPROTO),
          "malformed CQE publishes no lease and seals admission");
  }
  check(!service.try_close() && fixture.arms == 1 &&
            fixture.cancels == static_cast<unsigned>(!submit_failure) &&
            fixture.ring_exits == 1 && fixture.backing_unmaps == 0,
        "missing final cannot block ring exit or cause storage reuse");

  policy->release_observed = true;

  check(service.try_close() && fixture.backing_unmaps == 2,
        "release of a broken ring requires independent observation");
}

void destructor_without_lease() {
  auto policy = reset();
  policy->release_observed = true;
  {
    hardware_receive_service service;
    check(service.attach(fixture.fd, request, policy).has_value() &&
              service.poll().has_value(),
          "start and arm without a reader or final event");
  }

  check(fixture.cancels == 1 && fixture.ring_exits == 1 &&
            fixture.exit_thread == fixture.issuer &&
            fixture.socket_closes == 1 && fixture.release_calls == 1 &&
            fixture.backing_unmaps == 2,
        "destruction without leases finalizes on the owner despite missing "
        "final");
}

void lease_outlives_owner() {
  auto policy = reset();

  hardware_receive_service::lease retained;
  {
    hardware_receive_service service;
    check(service.attach(fixture.fd, request, policy).has_value() &&
              service.poll().has_value(),
          "start and arm");
    fixture.backing[0] = std::byte{12};
    fixture.push(1, 1, IORING_CQE_F_MORE, token);
    auto event = service.poll();
    check(event && event->chunk.bytes().size() == 1, "obtain lease");
    retained = std::move(event->chunk);
    fixture.failed_queue_stop = true;
  }
  check(fixture.ring_exits == 0 && fixture.backing_unmaps == 0 &&
            fixture.socket_closes == 0 && fixture.release_calls == 0 &&
            fixture.cancels == 0 && retained.bytes()[0] == std::byte{12},
        "destruction with a reader defers ring exit and its simulated write");
  std::thread releaser([chunk = std::move(retained)]() mutable {
    check(chunk.bytes()[0] == std::byte{12},
          "foreign reader sees protected bytes");
    chunk = {};
  });
  const auto release_thread = releaser.get_id();
  releaser.join();

  check(
      fixture.ring_exits == 1 && fixture.exit_thread == release_thread &&
          fixture.socket_closes == 1 && fixture.cancels == 0 &&
          fixture.release_calls == 0 && fixture.backing_unmaps == 0 &&
          fixture.refills_at_exit == 0 && fixture.backing[0] == std::byte{99},
      "last foreign reader only exits and closes, quarantining both mappings");
}

void close_races_last_reader() {
  auto policy = reset();

  hardware_receive_service service;
  check(service.attach(fixture.fd, request, policy).has_value() &&
            service.poll().has_value(),
        "start active request with no final");

  fixture.failed_queue_stop = true;
  fixture.backing[0] = std::byte{12};
  fixture.push(1, 1, IORING_CQE_F_MORE, token);
  auto event = service.poll();
  check(event && event->chunk.bytes().size() == 1, "obtain lease");

  std::latch ready{1};

  std::latch drop{1};
  std::thread releaser(
      [chunk = std::move(event->chunk), &ready, &drop]() mutable {
        ready.count_down();

        drop.wait();

        check(chunk.bytes()[0] == std::byte{12},
              "reader precedes failed queue stop");
        chunk = {};
      });
  ready.wait();
  check(!service.try_close() && fixture.ring_exits == 0 &&
            fixture.release_calls == 0 && fixture.cancels == 0 &&
            is_error(service.poll(), ENOTCONN),
        "close seals with the foreign reader blocked and the target final "
        "missing");
  drop.count_down();

  check(!service.try_close(), "no close completion without device release");

  releaser.join();

  check(!service.try_close() && fixture.exit_thread == fixture.issuer &&
            fixture.ring_exits == 1 && fixture.socket_closes == 1 &&
            fixture.backing_unmaps == 0 && fixture.refills_at_exit == 0 &&
            fixture.cancels == 1 && fixture.backing[0] == std::byte{99},
        "observe failed queue stop after last-reader return without unmapping");

  policy->release_observed = true;

  check(service.try_close() && fixture.backing_unmaps == 2,
        "a later independent observation permits reclaiming both mappings");
}

void eof_and_corruption() {
  auto policy = reset();

  hardware_receive_service service;
  check(service.attach(fixture.fd, request, policy).has_value() &&
            service.poll().has_value(),
        "start short round");
  fixture.push(1, 0);

  auto eof = service.poll();
  check(eof && eof->eof && service.poll()->eof && fixture.arms == 1,
        "short zero final is stable EOF");
  fixture.push(2, 0);
  check(is_error(service.poll(), EPROTO), "reject unexpected CQE after final");
  policy->release_observed = true;

  check(service.try_close() && fixture.cancels == 0, "close without rearm");
}

void reject_overlapping_lease_and_cq_overflow(bool overflow) {
  auto policy = reset();

  hardware_receive_service service;
  check(service.attach(fixture.fd, request, policy).has_value() &&
            service.poll().has_value(),
        "activate for invalid continuation");
  fixture.push(1, 2, IORING_CQE_F_MORE, token | 8U);
  auto first = service.poll();
  check(first && first->chunk.bytes().size() == 2, "first slice is valid");
  if (overflow)
    fixture.sq_flags = IORING_SQ_CQ_OVERFLOW;
  else
    fixture.push(1, 2, IORING_CQE_F_MORE, token | 9U);
  check(is_error(service.poll(), overflow ? EOVERFLOW : EPROTO) &&
            *fixture.rq_tail == 0 && first->chunk.bytes().size() == 2,
        "fail closed and preserve the already published lease");
  policy->release_observed = true;
  check(!service.try_close() && fixture.ring_exits == 0 &&
            fixture.cancels == 0 && fixture.release_calls == 0 &&
            is_error(service.poll(), ENOTCONN),
        "lease keeps the ring alive after a failed continuation");
  first->chunk = {};

  check(service.try_close() && fixture.backing_unmaps == 2,
        "teardown releases after both barriers");
}

void exhaustion_counts_quarantine() {
  // The earlier unsuccessful teardown left one reservation.
  for (int i = 0; i != 3; ++i) {
    auto policy = reset();

    fixture.register_error = true;
    {
      hardware_receive_service service;
      check(is_error(service.attach(fixture.fd, request, policy), EOPNOTSUPP),
            "simulate another uncertain registration");
    }
    check(fixture.ring_exits == 1 && fixture.backing_unmaps == 0 &&
              ::close(fixture.fd) == 0,
          "quarantine failed registration within budget");
  }
  auto policy = reset();

  hardware_receive_service service;
  check(is_error(service.attach(fixture.fd, request, policy), ENOSPC) &&
            fixture.inits == 0 && fixture.registrations == 0 &&
            ::close(fixture.fd) == 0,
        "reject after four quarantined reservations");
}
} // namespace

int main() {
  preconditions();

  ambiguous_registration(true);

  ambiguous_registration(false);

  exercise_receive(false);

  exercise_receive(true);

  broken_receive(false);

  broken_receive(true);

  reject_overlapping_lease_and_cq_overflow(false);

  reject_overlapping_lease_and_cq_overflow(true);

  eof_and_corruption();

  destructor_without_lease();

  close_races_last_reader();

  lease_outlives_owner();

  exhaustion_counts_quarantine();
}

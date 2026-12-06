/* SPDX-License-Identifier: GPL-2.0-only */
#include <errno.h>
#include <libmnl/libmnl.h>
#include <liburing.h>
#include <linux/ethtool_netlink.h>
#include <linux/genetlink.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int find_family_id(const struct nlattr *attr, void *data) {
  uint16_t *family = data;

  if (mnl_attr_get_type(attr) == CTRL_ATTR_FAMILY_ID) {
    if (mnl_attr_validate(attr, MNL_TYPE_U16) < 0)
      return MNL_CB_ERROR;
    *family = mnl_attr_get_u16(attr);
  }
  return MNL_CB_OK;
}

static int parse_family(const struct nlmsghdr *reply, void *data) {
  return mnl_attr_parse(reply, sizeof(struct genlmsghdr), find_family_id, data);
}

static bool dmi_matches(const char *path, const char *expected) {
  char value[64];

  FILE *file = fopen(path, "r");
  if (!file)
    return false;
  bool matches =
      fgets(value, sizeof(value), file) && strcmp(value, expected) == 0;
  fclose(file);

  return matches;
}

static int set_split(unsigned ifindex) {
  char buffer[MNL_SOCKET_BUFFER_SIZE];
  struct mnl_socket *sock = mnl_socket_open(NETLINK_GENERIC);
  uint16_t family = 0;

  ssize_t size;

  int result = -1;

  int saved;

  if (!sock)
    return -1;
  if (mnl_socket_bind(sock, 0, MNL_SOCKET_AUTOPID) < 0)
    goto close;
  unsigned port = mnl_socket_get_portid(sock);

  struct nlmsghdr *request = mnl_nlmsg_put_header(buffer);
  request->nlmsg_type = GENL_ID_CTRL;
  request->nlmsg_flags = NLM_F_REQUEST;
  request->nlmsg_seq = 1;
  struct genlmsghdr *cmd = mnl_nlmsg_put_extra_header(request, sizeof(*cmd));
  cmd->cmd = CTRL_CMD_GETFAMILY;
  cmd->version = 1;
  mnl_attr_put_strz(request, CTRL_ATTR_FAMILY_NAME, ETHTOOL_GENL_NAME);
  if (mnl_socket_sendto(sock, request, request->nlmsg_len) < 0)
    goto close;

  size = mnl_socket_recvfrom(sock, buffer, sizeof(buffer));
  if (size < 0 ||
      mnl_cb_run(buffer, (size_t)size, 1, port, parse_family, &family) < 0)
    goto close;
  if (family < GENL_MIN_ID) {
    errno = EPROTO;
    goto close;
  }

  request = mnl_nlmsg_put_header(buffer);
  request->nlmsg_type = family;
  request->nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
  request->nlmsg_seq = 2;
  cmd = mnl_nlmsg_put_extra_header(request, sizeof(*cmd));
  cmd->cmd = ETHTOOL_MSG_RINGS_SET;
  cmd->version = ETHTOOL_GENL_VERSION;
  struct nlattr *header = mnl_attr_nest_start(request, ETHTOOL_A_RINGS_HEADER);
  mnl_attr_put_u32(request, ETHTOOL_A_HEADER_DEV_INDEX, ifindex);
  mnl_attr_nest_end(request, header);

  mnl_attr_put_u8(request, ETHTOOL_A_RINGS_TCP_DATA_SPLIT,
                  ETHTOOL_TCP_DATA_SPLIT_ENABLED);
  if (mnl_socket_sendto(sock, request, request->nlmsg_len) < 0)
    goto close;

  size = mnl_socket_recvfrom(sock, buffer, sizeof(buffer));
  if (size < 0)
    goto close;
  int reply = mnl_cb_run(buffer, (size_t)size, 2, port, NULL, NULL);
  if (reply == MNL_CB_STOP)
    result = 0;
  else if (reply > 0)
    errno = EPROTO;

close:
  saved = errno;
  mnl_socket_close(sock);
  errno = saved;
  return result;
}

static bool reply_valid(const struct io_uring_zcrx_ifq_reg *reg,
                        const struct io_uring_zcrx_area_reg *area, size_t page,
                        size_t refill_bytes, unsigned entries) {
  size_t rqes = reg->offsets.rqes;
  size_t head = reg->offsets.head;
  size_t tail = reg->offsets.tail;

  return reg->rq_entries == entries && reg->rx_buf_len == page &&
         !(area->rq_area_token & ~IORING_ZCRX_AREA_MASK) &&
         rqes >= sizeof(uint32_t) && rqes <= refill_bytes &&
         rqes % _Alignof(struct io_uring_zcrx_rqe) == 0 &&
         entries * sizeof(struct io_uring_zcrx_rqe) <= refill_bytes - rqes &&
         head <= rqes - sizeof(uint32_t) && tail <= rqes - sizeof(uint32_t) &&
         head != tail && head % _Alignof(uint32_t) == 0 &&
         tail % _Alignof(uint32_t) == 0;
}

int main(int argc, char **argv) {
  if (argc != 3 || argv[2][0] != '1' || argv[2][1] != '\0') {
    fprintf(stderr, "Usage: %s INTERFACE 1\n", argv[0]);
    return 2;
  }
  if (!dmi_matches("/sys/class/dmi/id/sys_vendor", "SchedFlow\n") ||
      !dmi_matches("/sys/class/dmi/id/product_name", "ZCRX queue fixture\n")) {
    fputs("registration check requires the disposable QEMU guest\n", stderr);
    return 2;
  }
  long page = sysconf(_SC_PAGESIZE);
  unsigned ifindex = if_nametoindex(argv[1]);
  if (page != 4096 || !ifindex || io_uring_major_version() != 2 ||
      io_uring_minor_version() != 15)
    return 2;
  if (set_split(ifindex) < 0) {
    perror("ETHTOOL_MSG_RINGS_SET tcp-data-split");
    return 1;
  }

  enum { entries = 64 };

  size_t backing_bytes = (size_t)page * entries;
  size_t refill_bytes = (size_t)page * 2;
  void *backing = mmap(NULL, backing_bytes, PROT_READ | PROT_WRITE,
                       MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  void *refill = mmap(NULL, refill_bytes, PROT_READ | PROT_WRITE,
                      MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  int status = 1;
  if (backing == MAP_FAILED || refill == MAP_FAILED) {
    perror("mmap queue backing");
    goto unmap;
  }

  struct io_uring ring;
  struct io_uring_params params = {
      .flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN |
               IORING_SETUP_CQE32,
  };
  int rc = io_uring_queue_init_params(8, &ring, &params);

  printf("ring_setup=%d flags=%#x\n", rc, params.flags);
  if (rc < 0)
    goto unmap;

  struct io_uring_zcrx_area_reg area = {
      .addr = (uintptr_t)backing,
      .len = backing_bytes,
  };

  struct io_uring_region_desc region = {
      .user_addr = (uintptr_t)refill,
      .size = refill_bytes,
      .flags = IORING_MEM_REGION_TYPE_USER,
  };
  struct io_uring_zcrx_ifq_reg reg = {
      .if_idx = ifindex,
      .if_rxq = 1,
      .rq_entries = entries,
      .area_ptr = (uintptr_t)&area,
      .region_ptr = (uintptr_t)&region,
  };
  rc = io_uring_register_ifq(&ring, &reg);
  printf("interface=%s index=%u queue=%u register_ifq=%d\n", argv[1], ifindex,
         reg.if_rxq, rc);
  if (rc == 0 &&
      reply_valid(&reg, &area, (size_t)page, refill_bytes, entries)) {
    printf("registration id=%u chunk=%u entries=%u\n", reg.zcrx_id,
           reg.rx_buf_len, reg.rq_entries);

    status = 0;
  } else if (rc == 0) {
    fputs("invalid queue registration reply\n", stderr);
  }
  io_uring_queue_exit(&ring);

unmap:
  if (refill != MAP_FAILED)
    munmap(refill, refill_bytes);
  if (backing != MAP_FAILED)
    munmap(backing, backing_bytes);
  return status;
}

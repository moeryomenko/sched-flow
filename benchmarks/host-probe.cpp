#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <linux/io_uring.h>
#include <memory>
#include <sys/syscall.h>
#include <unistd.h>

namespace {

void unavailable(char const *operation, int error) {
  auto const *reason = (error == EPERM || error == EACCES) ? "permission-denied"
                       : error == ENOSYS || error == EOPNOTSUPP
                           ? "unsupported"
                           : "probe-failed";
  std::printf("{\"status\":\"unavailable\",\"reason\":\"%s\","
              "\"operation\":\"%s\",\"errno\":%d}\n",
              reason, operation, error);
}

} // namespace

int main() {
#if defined(SYS_io_uring_setup) && defined(SYS_io_uring_register)
  io_uring_params parameters{};
  auto const ring = ::syscall(SYS_io_uring_setup, 1U, &parameters);
  if (ring < 0) {
    unavailable("setup", errno);
    return 0;
  }

  constexpr unsigned max_ops = 256;

  alignas(io_uring_probe)
      std::array<std::byte,
                 sizeof(io_uring_probe) + max_ops * sizeof(io_uring_probe_op)>
          bytes{};
  auto *probe =
      std::construct_at(reinterpret_cast<io_uring_probe *>(bytes.data()));
  auto const registered = ::syscall(SYS_io_uring_register, ring,
                                    IORING_REGISTER_PROBE, probe, max_ops);
  auto const error = errno;
  ::close(static_cast<int>(ring));

  if (registered < 0) {
    unavailable("register-probe", error);
    return 0;
  }

  std::printf("{\"status\":\"available\",\"value\":{\"feature_bits\":%u,"
              "\"last_opcode\":%u,\"supported_opcodes\":[",
              parameters.features, static_cast<unsigned>(probe->last_op));
  auto const *ops = bytes.data() + offsetof(io_uring_probe, ops);
  bool first = true;
  for (unsigned i = 0; i < probe->ops_len; ++i) {
    io_uring_probe_op op{};
    std::memcpy(&op, ops + i * sizeof(op), sizeof(op));
    if (!(op.flags & IO_URING_OP_SUPPORTED))
      continue;
    std::printf("%s%u", first ? "" : ",", static_cast<unsigned>(op.op));
    first = false;
  }
  std::puts("]}}");
#else
  unavailable("build", ENOSYS);
#endif
}

#include <sched-flow/linux_uring/net.hpp>

#include <cerrno>
#include <memory>
#include <string_view>
#include <system_error>

namespace net = sched_flow::net;

namespace {
class unavailable_deployment final : public net::hardware_receive_deployment {
public:
  bool authorize(net::hardware_receive_identity const &) noexcept override {
    std::terminate(); // The installed tests never authorize a real queue.
  }
  bool
  device_released(net::hardware_receive_identity const &) noexcept override {
    std::terminate();
  }
};

auto is_error(auto const &result, int code) -> bool {
  return !result &&
         result.error() == std::error_code{code, std::generic_category()};
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 2)
    return 1;

  const bool available = std::string_view{argv[1]} == "ON";

  constexpr auto legacy_start = &net::linux_uring_context::start;

  constexpr auto legacy_receive = &net::receive_some;

  constexpr auto legacy_stream = &net::open_receive_stream;

  static_assert(legacy_start && legacy_receive && legacy_stream);

  sched_flow::io::linux_uring::hardware_receive_config config{};

  net::hardware_receive_service disabled;
  if (!is_error(disabled.attach(-1, config, {}), EOPNOTSUPP) ||
      !disabled.try_close())
    return 2;

  config.enable = true;
  config.interface_index = 1;
  config.receive_queue = 0;
  config.interface_name = "unused";
  config.nic = "unused";
  config.driver = "unused";
  config.firmware = "unused";

  net::hardware_receive_service missing_contract;
  if (!is_error(missing_contract.attach(-1, config, {}),
                available ? EACCES : EOPNOTSUPP))
    return 3;
  net::hardware_receive_service no_socket;
  if (!is_error(no_socket.attach(-1, config,
                                 std::make_shared<unavailable_deployment>()),
                available ? EBADF : EOPNOTSUPP) ||
      !no_socket.try_close())
    return 4;
  return 0;
}

#include <sched-flow/linux_uring.hpp>

#include <cstdlib>
#include <limits>
#include <string_view>

namespace {
using namespace sched_flow::io::linux_uring;

void check(bool condition) {
  if (!condition)
    std::abort();
}
} // namespace

int main(int argc, char **argv) {
  check(hardware_receive_support({}) == hardware_receive_status::disabled);

  hardware_receive_config request{.enable = true};
  check(hardware_receive_support(request) ==
        hardware_receive_status::invalid_configuration);

  // Syntactic fixture description only; the query must not look up or open it.
  request = {.enable = true,
             .interface_index = 42,
             .receive_queue = 0,
             .interface_name = "test-fixture",
             .nic = "fixture model",
             .driver = "fixture driver",
             .firmware = "fixture firmware"};
  auto const status = hardware_receive_support(request);
  check(status == hardware_receive_status::unqualified ||
        status == hardware_receive_status::interface_unavailable);

  request.kernel_release = "example release";

  check(hardware_receive_support(request) ==
        hardware_receive_status::invalid_configuration);

  request.kernel_build = "example build";

  check(hardware_receive_support(request) == status);

  request.receive_queue = std::numeric_limits<std::uint32_t>::max();

  check(hardware_receive_support(request) ==
        hardware_receive_status::invalid_configuration);

  request.enable = false;

  check(hardware_receive_support(request) == hardware_receive_status::disabled);

  if (argc == 2) {
    auto const interface = std::string_view{argv[1]};
    check(
        (interface == "ON" && status == hardware_receive_status::unqualified) ||
        (interface == "OFF" &&
         status == hardware_receive_status::interface_unavailable));
  }
}

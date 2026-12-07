#include "replay.hpp"

#include <charconv>
#include <cstdlib>
#include <sched.h>
#include <string>
#include <sys/resource.h>

namespace replay {
[[noreturn]] void fail(std::string_view message) {
  // A hard timeout can leave a started operation referencing caller storage.
  // End the isolated process without unwinding that storage.
  std::cerr << "io-workloads: " << message << '\n';
  std::_Exit(EXIT_FAILURE);
}
} // namespace replay

int main(int argc, char **argv) {
  using namespace replay;

  require(
      argc == 4 || argc == 5,
      "usage: sched-flow-io-workloads FILE_OR_TCP ARM CPU [--input-witness]");

  const std::string_view kind{argv[1]}, arm{argv[2]}, cpu{argv[3]};
  require((kind == "file" &&
           (arm == "fixed" || arm == "repeat" || arm == "wait-for-offer")) ||
              (kind == "tcp" && (arm == "one-shot" || arm == "multishot")),
          "invalid workload arm");

  const bool retention_witness =
      argc == 5 && std::string_view{argv[4]} == "--retention-witness";
  const bool input_witness = argc == 5;
  require(!input_witness || std::string_view{argv[4]} == "--input-witness" ||
              (kind == "file" && retention_witness),
          "invalid input witness option");

  fixture input;

  auto const [end, error] =
      std::from_chars(cpu.data(), cpu.data() + cpu.size(), input.cpu);
  require(error == std::errc{} && end == cpu.data() + cpu.size() &&
              input.cpu >= 0 && input.cpu < CPU_SETSIZE,
          "invalid CPU");
  cpu_set_t placement;
  CPU_ZERO(&placement);
  CPU_SET(input.cpu, &placement);
  require(::sched_setaffinity(0, sizeof(placement), &placement) == 0,
          "could not bind replay to requested CPU");

  std::size_t count{};

  std::uint64_t seed{};
  require(static_cast<bool>(std::cin >> input.window >> seed >> count) &&
              input.window > 0 && input.window <= max_window &&
              seed <= UINT32_MAX && count > 0 && count <= max_offers,
          "invalid I/O fixture header");
  input.seed = static_cast<std::uint32_t>(seed);

  input.offers.resize(count);

  stamp previous = 0;

  for (std::size_t index = 0; index != count; ++index) {
    auto &item = input.offers[index];

    std::size_t id{};
    require(
        static_cast<bool>(std::cin >> id >> item.scheduled >> item.deadline) &&
            id == index && previous <= item.scheduled &&
            item.scheduled < input.window && item.deadline > item.scheduled &&
            item.deadline <= item.scheduled + max_window,
        "invalid I/O offer");
    previous = item.scheduled;
  }

  std::string trailing;
  require(!(std::cin >> trailing) && std::cin.eof(), "extra I/O fixture input");

  std::cout << "{\"workload\":\"" << kind << "\",\"arm\":\"" << arm
            << "\",\"cpu\":" << input.cpu;
  if (kind == "file")
    file(input, arm == "wait-for-offer", retention_witness);
  else
    tcp(input, arm == "multishot");

  const auto micros = [](timeval time) {
    return time.tv_sec * 1'000'000LL + time.tv_usec;
  };

  rusage usage{};
  require(::getrusage(RUSAGE_SELF, &usage) == 0,
          "could not sample process usage");
  std::cout << ",\"process_lifetime_usage\":{\"user_us\":"
            << micros(usage.ru_utime)
            << ",\"system_us\":" << micros(usage.ru_stime)
            << ",\"peak_rss_bytes\":" << usage.ru_maxrss * 1024LL
            << ",\"minor_faults\":" << usage.ru_minflt
            << ",\"major_faults\":" << usage.ru_majflt << "},\"offers\":[";

  for (std::size_t id = 0; id != count; ++id) {
    auto const &item = input.offers[id];
    std::cout << (id ? ",{" : "{") << "\"id\":" << id;

    field("attempt_ns", item.attempt);
    field("send_start_ns", item.send_start);
    field("accept_ns", item.accept);
    field("reject_ns", item.reject);
    field("expire_ns", item.expire);
    field("failed_ns", item.failed);
    field("delivery_ns", item.delivery);
    std::cout << ",\"confirmed_bytes\":" << item.confirmed
              << ",\"error\":" << item.error << '}';
  }

  std::cout << "]";
  if (input_witness) {
    std::cout << ",\"input_witness\":{\"format\":\""
              << (kind == "tcp" ? "tcp-input-v1" : "file-input-v1") << "\",";
    if (kind == "tcp")
      std::cout << "\"frame_recipe\":\"tcp-frame-257-v1\"";
    else
      std::cout << "\"source_recipe\":\"file-affine-f32-v1\"";

    std::cout << ",\"window_ns\":" << input.window << ",\"seed\":" << input.seed
              << ",\"count\":" << input.offers.size() << ",\"offers\":[";
    for (std::size_t id = 0; id != input.offers.size(); ++id) {
      auto const &item = input.offers[id];
      std::cout << (id ? ",{\"id\":" : "{\"id\":") << id
                << ",\"offer_ns\":" << item.scheduled
                << ",\"deadline_ns\":" << item.deadline << '}';
    }

    std::cout << "]}";
  }

  std::cout << "}\n";
}

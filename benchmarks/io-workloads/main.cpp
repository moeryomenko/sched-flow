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
      argc >= 4 && argc <= 11,
      "usage: sched-flow-io-workloads FILE_OR_TCP ARM CPU "
      "[--input-witness | --hardware-scratch DIR | "
      "--research-frame-bytes N [--cancel-probe] [--research-start-ns NS] "
      "[--receive-pause-ns NS] [--rpc | --vector-service | --mixed-service]]");

  const std::string_view kind{argv[1]}, arm{argv[2]}, cpu{argv[3]};
  const bool feature_probe = kind == "tcp" && (arm == "direct-accept-probe" ||
                                               arm == "zero-copy-probe");
  const bool hardware = kind == "file" && arm == "hardware-buffered";
  const bool research_tcp =
      kind == "tcp" && argc >= 6 &&
      std::string_view{argv[4]} == "--research-frame-bytes";
  require((kind == "file" && (arm == "fixed" || arm == "repeat" ||
                              arm == "wait-for-offer" || hardware)) ||
              (kind == "tcp" &&
               (arm == "one-shot" || arm == "multishot" || feature_probe)),
          "invalid workload arm");
  require(hardware
              ? argc == 6 && std::string_view{argv[4]} == "--hardware-scratch"
              : argc <= 5 || research_tcp,
          "invalid scratch-directory or TCP frame option");

  std::size_t frame_bytes = tcp_default_frame_bytes;

  bool cancel_probe = false;

  auto service = service_profile::none;

  stamp scheduled_start_ns = 0;

  stamp receive_pause_ns = 0;

  if (research_tcp) {
    const std::string_view size{argv[5]};
    const auto [last, parse] =
        std::from_chars(size.data(), size.data() + size.size(), frame_bytes);
    require(parse == std::errc{} && last == size.data() + size.size() &&
                (frame_bytes == 64 || frame_bytes == 16384),
            "expected research TCP frame of 64 or 16384 bytes");

    for (int i = 6; i < argc; ++i) {
      const auto option = std::string_view{argv[i]};
      if (option == "--cancel-probe" && !cancel_probe) {
        cancel_probe = true;
      } else if (option == "--rpc" && service == service_profile::none &&
                 frame_bytes == 64) {
        service = service_profile::rpc;
      } else if ((option == "--vector-service" ||
                  option == "--mixed-service") &&
                 service == service_profile::none && frame_bytes == 16384) {
        service = option == "--vector-service" ? service_profile::vector
                                               : service_profile::mixed;
      } else if (option == "--research-start-ns" && !scheduled_start_ns &&
                 i + 1 < argc) {
        const auto start = std::string_view{argv[++i]};
        const auto [end, error] = std::from_chars(
            start.data(), start.data() + start.size(), scheduled_start_ns);
        require(error == std::errc{} && end == start.data() + start.size() &&
                    scheduled_start_ns > 0,
                "invalid TCP research origin");
      } else if (option == "--receive-pause-ns" && !receive_pause_ns &&
                 i + 1 < argc) {
        const auto pause = std::string_view{argv[++i]};
        const auto [end, error] = std::from_chars(
            pause.data(), pause.data() + pause.size(), receive_pause_ns);
        require(error == std::errc{} && end == pause.data() + pause.size() &&
                    receive_pause_ns > 0,
                "invalid TCP receive pause");
      } else {
        fail("invalid TCP research option");
      }
    }
  }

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

  if (feature_probe) {
    require(argc == 4, "TCP feature probes accept no workload options");
    return tcp_feature_probe(arm);
  }

  std::size_t count{};

  std::uint64_t seed{};
  require(static_cast<bool>(std::cin >> input.window >> seed >> count) &&
              input.window > 0 && input.window <= max_window &&
              seed <= UINT32_MAX && count > 0 && count <= max_offers,
          "invalid I/O fixture header");
  input.seed = static_cast<std::uint32_t>(seed);

  require(receive_pause_ns < input.window,
          "TCP receive pause exceeds ledger window");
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
    file(input, arm == "wait-for-offer", retention_witness,
         hardware ? argv[5] : nullptr);
  else
    tcp(input, arm == "multishot", frame_bytes, cancel_probe,
        scheduled_start_ns, receive_pause_ns, service);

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
    field("response_ns", item.response);

    if (item.initial_partial_bytes)
      std::cout << ",\"initial_partial_bytes\":" << item.initial_partial_bytes
                << ",\"send_blocked_retries\":" << item.send_blocked_retries;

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

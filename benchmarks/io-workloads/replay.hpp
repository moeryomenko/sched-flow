#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace replay {
using clock = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;
using stamp = ns::rep;
using namespace std::chrono_literals;

inline constexpr std::size_t max_offers = 64;
inline constexpr stamp max_window = 5'000'000'000;
inline constexpr stamp absent = -1;

struct offer {
  stamp scheduled{};
  stamp deadline{};
  // TCP producer and consumer write disjoint fields; FILE passes the row
  // through the mailbox when it accepts the offer. Serialize after join.
  stamp attempt{absent};
  stamp send_start{absent}; // TCP only; attempt includes payload preparation.
  stamp accept{absent};
  stamp reject{absent};
  stamp expire{absent};
  stamp failed{absent};
  stamp delivery{absent};
  stamp response{absent}; // Integrated TCP RPC client completion.
  std::size_t confirmed{};
  std::size_t initial_partial_bytes{};
  std::size_t send_blocked_retries{};
  int error{};
};

struct fixture {
  stamp window{};
  std::uint32_t seed{};
  std::vector<offer> offers;
  clock::time_point origin{};
  int cpu{};

  auto now() const noexcept -> stamp { return at(clock::now()); }
  auto at(clock::time_point time) const noexcept -> stamp {
    return std::chrono::duration_cast<ns>(time - origin).count();
  }
  auto limit() const noexcept -> clock::time_point {
    return origin + ns{window} + 2s;
  }
};

[[noreturn]] void fail(std::string_view message);
inline void require(bool ok, std::string_view message) {
  if (!ok)
    fail(message);
}

template <typename Attempt> void produce(fixture &input, Attempt attempt) {
  for (std::size_t id = 0; id != input.offers.size(); ++id) {
    auto &item = input.offers[id];
    std::this_thread::sleep_until(input.origin + ns{item.scheduled});

    const auto now = input.now();
    if (now >= input.window)
      break;

    item.attempt = now;
    attempt(id, item);
  }
}

class descriptor {
public:
  explicit descriptor(int fd) noexcept : fd_(fd) {}
  descriptor(descriptor const &) = delete;
  descriptor(descriptor &&other) noexcept : fd_(other.release()) {}
  ~descriptor() {
    if (fd_ >= 0)
      ::close(fd_);
  }
  auto get() const noexcept -> int { return fd_; }
  auto release() noexcept -> int { return std::exchange(fd_, -1); }

private:
  int fd_;
};

inline void field(std::string_view name, stamp value) {
  if (value != absent)
    std::cout << ",\"" << name << "\":" << value;
}

void file(fixture &input, bool wait_for_offer, bool retention_witness,
          char const *scratch_path = nullptr);
inline constexpr std::size_t tcp_default_frame_bytes = 257;
enum class service_profile { none, rpc, vector, mixed };
void tcp(fixture &input, bool multishot,
         std::size_t frame_bytes = tcp_default_frame_bytes,
         bool cancel_probe = false, stamp scheduled_start_ns = 0,
         stamp receive_pause_ns = 0,
         service_profile service = service_profile::none);
auto tcp_feature_probe(std::string_view arm) -> int;
} // namespace replay

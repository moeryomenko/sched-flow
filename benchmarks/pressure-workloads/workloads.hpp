#pragma once

#include <sched-flow/runtime.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace pressure {
namespace sf = sched_flow;
namespace fl = sf::flow;
namespace mem = sf::memory;
using clock = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;
using tick = ns::rep;
using namespace std::chrono_literals;

struct row {
  std::size_t id{};
  tick planned{};
  std::string kind;
  std::size_t argument{};
  tick planned_stop{};
  unsigned pattern{};
  std::optional<tick> submit, decision, accept, rejected, delivery, finish,
      retire;
  std::optional<tick> arrival;
  std::optional<unsigned> rejection;
  char const *seal_phase{};
  std::size_t attempt{};
  std::optional<fl::flow_handle> handle;
};

struct input {
  std::string mode;
  std::string successor_format;
  tick cutoff{};
  tick seal{};
  tick spacing{};
  bool timeout_control{};
  bool no_observers{};
  bool alternate_policy{};
  std::vector<row> rows;
};

void require(bool ok, char const *message);
[[noreturn]] void fail_live(char const *message) noexcept;
auto elapsed(clock::time_point origin) noexcept -> tick;

// Each ledger entry has a preallocated mailbox. The producer publishes on
// the absolute schedule even while the consumer is settling the prior row.
// The published prefix also makes every missed admission visible after join.
class offer_schedule {
public:
  offer_schedule(input &fixture, clock::time_point origin);
  auto reached(row const &item) const noexcept -> bool;
  void join() { producer_.join(); }

private:
  std::atomic<std::size_t> published_{};
  std::jthread producer_;
};

template <typename T> void field(char const *key, std::optional<T> value) {
  std::cout << ",\"" << key << "\":";
  if (value)
    std::cout << *value;
  else
    std::cout << "null";
}

// If an unexpected failure leaves execution live, stop this isolated process
// without unwinding any storage still borrowed by its execution agents.
class session {
public:
  session(sf::runtime_config config);
  ~session();
  auto runtime() noexcept -> sf::runtime & {
    if (!owner_)
      fail_live("runtime owner is unavailable");

    return **owner_;
  }
  void join();
  void destroy();
  void write_runtime_limits() const;

private:
  sf::runtime_control control_;
  std::unique_ptr<void, decltype(&std::free)> backing_{nullptr, &std::free};
  std::optional<sf::runtime_owner> owner_;
  std::size_t runtime_bytes_{};
  unsigned runtime_threads_{};
  bool joined_{};
};

struct completion {
  clock::time_point origin;
  std::atomic<unsigned> calls{};
  tick received{};
  fl::flow_handle identity;
  sf::runtime_node_result result;
  bool file_closed{};

  auto callback() noexcept -> sf::runtime_flow_completion;
};

struct captured_trace {
  captured_trace();
  void collect(sf::runtime &runtime, sf::runtime_trace_lane lane) noexcept;
  std::vector<sf::runtime_trace_event> events;
};

void submit_result(
    row &item, clock::time_point origin,
    std::expected<fl::flow_handle, fl::flow_error> result) noexcept;
void validate_capture(input &fixture, sf::runtime_metrics const &metrics,
                      captured_trace const &trace, clock::time_point origin);
void write_counts(sf::runtime_metrics const &metrics);
void write_rows(input const &fixture);
void cancellation(input &fixture, int cpu);
void memory_ramp(input &fixture, int cpu);
void shutdown(input &fixture, int cpu);
} // namespace pressure

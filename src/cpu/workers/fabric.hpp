#pragma once

#include "ledger.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>

namespace sched_flow::cpu::workers {

enum class placement : std::uint8_t { task, vector };
enum class publication : std::uint8_t { accepted, closed, full, busy, invalid };
enum class outcome : std::uint8_t { value, stopped, expired, rejected };

struct lane {
  std::size_t core;
  bool vector_allowed;
};

struct service_policy {
  std::array<unsigned, admission::class_count> weight{4, 3, 2, 1, 1, 1};
  admission::tick age{100'000'000};
  unsigned bypass{16};
};

struct work {
  admission::plan plan;
  placement view;
  void *context;
  void (*execute)(void *) noexcept;
  void (*complete)(void *, outcome) noexcept;
  std::optional<std::size_t> core{};
  unsigned priority{};
  bool ready{true};
  void (*retire)(void *, control::operation_control::drain_ref &&) noexcept {};
};

struct delivery {
  void *context;
  void (*complete)(void *, outcome) noexcept;
  outcome result;
};

class fabric;

struct slot {
  struct record {
    record(fabric &owner, admission::ledger &ledger, work descriptor,
           admission::tick entered, lane fallback,
           std::uint64_t order) noexcept;

    static void transfer(void *self) noexcept;
    static void acknowledge(void *self, control::progress phase) noexcept;
    [[nodiscard]] auto admitted_segment() noexcept -> admission::segment &;

    fabric &owner;
    work item;
    lane fallback;
    admission::tick entered;
    std::uint64_t order;
    unsigned bypassed{};
    bool active{};
    bool stopped{};
    bool retiring{};
    bool retirement_submitted{};
    bool retirement_acknowledged{};
    outcome result{outcome::value};
    delivery *destination{};
    control::operation_control control;
    std::optional<admission::segment> segment;
    admission::decision assessed{admission::status::inactive};
  };
  [[nodiscard]] auto occupied() noexcept -> record &;
  std::optional<record> entry;
};

struct drive_result {
  bool progressed{};
  bool retired{};
  std::optional<admission::tick> wake{};
};

class fabric {
public:
  using clock = std::chrono::steady_clock;
  static constexpr std::size_t max_slots = 1024;
  static constexpr std::size_t max_lanes = 256;

  // The fabric never starts agents or allocates backing. Bind before use.
  fabric(std::span<slot> slots, std::span<admission::core_state> cores,
         std::span<lane const> lanes,
         admission::configuration_policy const &policy,
         admission::traffic maximum, std::uint32_t permits,
         service_policy service, admission::tick now);
  ~fabric();
  fabric(fabric const &) = delete;
  auto operator=(fabric const &) -> fabric & = delete;

  [[nodiscard]] publication publish(work const &item,
                                    bool realtime = false) noexcept;
  [[nodiscard]] bool ready(void const *identity) noexcept;
  [[nodiscard]] bool stop(void const *identity) noexcept;
  void finish() noexcept;

  // Caller-driven: keep time monotonic and drive each lane exclusively.
  // Drive again on publication, readiness, settlement or the returned timer.
  [[nodiscard]] drive_result drive(std::size_t worker,
                                   admission::tick now) noexcept;
  // Runtime-owned: an explicitly started worker uses the steady-clock mode.
  void run(std::size_t worker) noexcept;

private:
  friend struct slot::record;
  using record = slot::record;
  struct selection {
    slot *chosen{};
    bool execute{};
    std::optional<admission::tick> wake{};
  };

  [[nodiscard]] static bool matches(work const &item, lane where) noexcept;
  [[nodiscard]] bool aged(record const &entry) const noexcept;
  [[nodiscard]] bool ranks_before(record const &left,
                                  record const &right) const noexcept;
  [[nodiscard]] selection select(std::size_t worker) noexcept;
  void dispatch(selection selected, lane where,
                std::unique_lock<std::mutex> &lock, bool realtime) noexcept;
  void signal_change() noexcept;
  [[nodiscard]] bool retired() const noexcept;
  [[nodiscard]] admission::tick steady_now() const noexcept;

  std::span<slot> slots_;
  std::span<lane const> lanes_;
  service_policy service_;
  std::array<unsigned, admission::class_count> remaining_;
  std::array<record *, admission::class_count> accumulation_{};
  admission::ledger ledger_;
  std::mutex mutex_;
  std::condition_variable changed_;
  clock::time_point const epoch_{clock::now()};
  admission::tick logical_now_;
  std::size_t next_{};
  std::size_t publication_lane_{};
  std::size_t service_class_{};
  std::size_t occupied_{};
  std::size_t delivering_{};
  std::uint64_t generation_{};
  std::uint64_t publication_order_{};
  std::atomic<bool> closed_{};
  bool prefer_control_{true};
};

} // namespace sched_flow::cpu::workers

#pragma once

#include "ledger.hpp"

#include <sched-flow/detail/observation.hpp>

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
enum class work_transition : std::uint8_t {
  eligible,
  dispatched,
  started,
  ended,
};

struct work_observer {
  // Internal, bounded sink. It may run under the fabric mutex.
  void *context{};
  void (*notify)(void *, work_transition, admission::traffic const &,
                 std::size_t, admission::tick) noexcept {};
  // Optional permit trace, independent of the four existing execution events.
  void (*on_settled)(void *) noexcept {};
};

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
  // Return true to enqueue another independently admitted segment in this slot.
  bool (*step)(void *) noexcept {};
  std::optional<grants::token> grant{};
  bool reserved{};
  work_observer observer{};
  admission::stop_check stop{};
  bool bounded_stop{}; // Only built-in atomic observations run under a gate.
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
    std::optional<std::size_t> wake_worker{};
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
         service_policy service, admission::tick now,
         grants::profile grants = {}, std::size_t reserved_slots = 0);
  // The checked provider constructor leaves an invalid fabric inert.
  struct checked {};
  fabric(checked, std::span<slot> slots, std::span<admission::core_state> cores,
         std::span<lane const> lanes,
         admission::configuration_policy const &policy,
         admission::traffic maximum, std::uint32_t permits,
         service_policy service, admission::tick now, grants::profile grants,
         std::size_t reserved_slots, bool track_usage = false) noexcept;
  [[nodiscard]] bool valid() const noexcept { return valid_; }
  ~fabric();
  fabric(fabric const &) = delete;
  auto operator=(fabric const &) -> fabric & = delete;

  [[nodiscard]] publication publish(work const &item,
                                    bool realtime = false) noexcept;
  [[nodiscard]] bool ready(void const *identity) noexcept;
  [[nodiscard]] bool stop(void const *identity) noexcept;
  void cancel_application() noexcept;
  void finish() noexcept;

  // Provider control path. Use the same clock as drive(), or omit time for
  // the steady-clock run() mode.
  [[nodiscard]] auto
  issue_grant(std::size_t core, admission::service_class service,
              admission::traffic const &amount,
              std::optional<admission::tick> now = {}) noexcept
      -> std::expected<grants::token, admission::error>;
  void recall_grants() noexcept;
  [[nodiscard]] auto recalled_grant(std::size_t core) noexcept
      -> std::expected<std::optional<grants::token>, admission::error>;
  [[nodiscard]] auto prepare_grant_report(grants::token grant,
                                          bool release) noexcept
      -> std::expected<grants::report, admission::error>;
  [[nodiscard]] auto
  settle_grant(grants::report const &report,
               std::optional<admission::tick> now = {}) noexcept
      -> grants::settlement;
  [[nodiscard]] auto
  reconfigure(admission::configuration_policy const &policy,
              std::optional<admission::tick> now = {}) noexcept
      -> std::expected<void, admission::error>;

  using limit_callback = void (*)(void *, unsigned) noexcept;
  [[nodiscard]] auto set_core_limit(std::size_t core, std::uint32_t limit,
                                    void *context = nullptr,
                                    limit_callback applied = nullptr) noexcept
      -> std::expected<void, admission::error>;

  // Caller-driven: keep time monotonic and drive each lane exclusively.
  // Drive again on publication, readiness, settlement or the returned timer.
  [[nodiscard]] drive_result drive(std::size_t worker,
                                   admission::tick now) noexcept;
  [[nodiscard]] drive_result drive_steady(std::size_t worker) noexcept;
  // Runtime-owned: an explicitly started worker uses the steady-clock mode.
  struct maintenance_hook {
    void *context{};
    // The fabric lock and ledger gate are released before this callback.
    void (*run)(void *, std::size_t, std::uint32_t) noexcept {};
  };
  void run(std::size_t worker) noexcept;
  void run(std::size_t worker, maintenance_hook hook) noexcept;

  struct parking {
    bool parked;
    std::uint64_t work_wakes;
    std::optional<admission::tick> timer;
  };
  [[nodiscard]] parking inspect_parking(std::size_t worker) noexcept;
  struct usage {
    std::size_t occupied;
    std::size_t delivering;
    admission::ledger::account_usage permits_and_tokens;
  };
  [[nodiscard]] auto try_usage() const noexcept -> std::optional<usage>;

private:
  friend struct slot::record;
  using record = slot::record;
  struct selection {
    slot *chosen{};
    bool execute{};
    std::optional<grants::token> grant{};
  };
  struct readiness {
    std::array<std::uint32_t, max_lanes> core{};
    std::uint32_t global{};
    // inspect fills the projection before selection or dispatch uses it.
    std::optional<admission::traffic_projection> traffic{};
    std::optional<admission::tick> wake{};
    slot *turn{};
    std::size_t turn_core{};
  };
  struct pending_dispatch {
    std::size_t core;
    admission::plan const &plan;
    std::optional<grants::token> grant;
  };
  struct waiter {
    std::condition_variable changed;
    bool parked{};
    bool signaled{};
    slot *payload{};
    std::uint64_t work_wakes{};
  };
  struct wake_batch {
    // At most one work wake per lane and two timer notifications.
    std::array<waiter *, max_lanes + 2> targets;
    std::size_t count{};
  };

  [[nodiscard]] bool matches(work const &item, lane where) const noexcept;
  [[nodiscard]] bool aged(record const &entry) const noexcept;
  [[nodiscard]] bool ranks_before(record const &left,
                                  record const &right) const noexcept;
  void inspect(readiness &state,
               std::optional<pending_dispatch> committing = {},
               bool allow_recall = true) noexcept;
  [[nodiscard]] bool accumulation_allows(record const &entry) const noexcept;
  [[nodiscard]] bool funded(record const &entry) const noexcept;
  [[nodiscard]] bool control_ready(record const &entry,
                                   lane where) const noexcept;
  [[nodiscard]] bool runnable(record const &entry, std::size_t worker,
                              readiness const &current) const noexcept;
  [[nodiscard]] selection select(std::size_t worker,
                                 readiness const &current) noexcept;
  bool dispatch(selection selected, std::size_t worker,
                std::unique_lock<std::mutex> &lock, bool realtime) noexcept;
  void signal_change(std::optional<pending_dispatch> committing = {},
                     wake_batch *wakes = nullptr) noexcept;
  static void notify_waiter(waiter &waiting, wake_batch *wakes) noexcept;
  void publish_usage() noexcept;
  void spend_permit(readiness &current, std::size_t core) const noexcept;
  void release_wake(std::size_t worker) noexcept;
  void update_timer(std::optional<admission::tick> due,
                    wake_batch *wakes) noexcept;
  void park(std::size_t worker, std::unique_lock<std::mutex> &lock,
            bool maintenance = false) noexcept;
  [[nodiscard]] auto timer_for(std::size_t worker) const noexcept
      -> std::optional<admission::tick>;
  [[nodiscard]] bool retired() const noexcept;
  [[nodiscard]] drive_result drive_locked(std::size_t worker,
                                          admission::tick now,
                                          std::unique_lock<std::mutex> &lock,
                                          bool realtime) noexcept;
  [[nodiscard]] selection select_steady(std::size_t worker) noexcept;
  [[nodiscard]] admission::tick steady_now() const noexcept;
  [[nodiscard]] admission::accounting_time
  control_time(std::optional<admission::tick> now) noexcept;

  std::span<slot> slots_;
  std::size_t reserved_slots_;
  std::span<admission::core_state const> cores_;
  std::span<lane const> lanes_;
  std::array<std::size_t, max_lanes> core_representative_{};
  service_policy service_;
  std::array<unsigned, admission::class_count> remaining_;
  std::array<record *, admission::class_count> accumulation_{};
  admission::ledger ledger_;
  std::mutex mutex_;
  std::array<waiter, max_lanes> waiters_;
  std::size_t parked_{};
  std::size_t wake_cursor_{};
  std::optional<std::size_t> timer_owner_;
  std::optional<admission::tick> timer_due_;
  clock::time_point const epoch_{clock::now()};
  admission::tick logical_now_;
  std::size_t next_{};
  std::size_t publication_lane_{};
  std::size_t service_class_{};
  std::size_t occupied_{};
  std::size_t delivering_{};
  std::size_t live_grants_{};
  std::uint64_t publication_order_{};
  std::atomic<bool> closed_{};
  bool prefer_control_{true};
  bool valid_{};
  bool application_cancelled_{};
  bool const track_usage_;
  sched_flow::detail::observation<11> usage_;
};

} // namespace sched_flow::cpu::workers

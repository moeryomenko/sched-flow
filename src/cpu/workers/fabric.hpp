#pragma once

#include "ledger.hpp"

#include <sched-flow/detail/observation.hpp>

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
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
  using index = std::uint16_t;
  static constexpr index absent = std::numeric_limits<index>::max();
  static constexpr std::uint64_t paused_bypass = std::uint64_t{1} << 63U;
  enum class queue : std::uint8_t {
    task,
    vector,
    control,
    dependency_check,
    dependency,
    claimed,
    retirement,
    none
  };

  struct record {
    record(fabric &owner, slot &storage, admission::ledger &ledger,
           work descriptor, admission::tick entered, index fallback,
           std::uint64_t order) noexcept;

    static void transfer(void *self) noexcept;
    static void acknowledge(void *self, control::progress phase) noexcept;
    [[nodiscard]] auto admitted_segment() noexcept -> admission::segment &;

    fabric &owner;
    slot &storage;
    work item;
    index fallback;
    admission::tick entered;
    std::uint64_t order;
    // Eligible records store the epoch at which they saturate. Paused
    // records store their accumulated count above the high-bit boundary.
    // Zero denotes saturation in either state.
    std::uint64_t bypass{paused_bypass};
    queue membership{queue::none};
    bool stopped{};
    bool retiring{};
    bool retirement_submitted{};
    bool retirement_acknowledged{};
    bool const static_assessment;
    std::optional<std::size_t> wake_worker{};
    outcome result{outcome::value};
    delivery *destination{};
    control::operation_control control;
    std::optional<admission::segment> segment;
    admission::decision assessed{admission::status::inactive};
  };
  [[nodiscard]] auto occupied() noexcept -> record &;
  std::optional<record> entry;

private:
  friend class fabric;
  index previous{absent};
  index next{absent};
  // Slots with indices equal to an owner number hold that owner's metadata.
  std::array<index, static_cast<std::size_t>(queue::claimed)> heads{};
  std::array<index, 2> first_free{absent, absent};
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
  friend struct fabric_test_access;
  using record = slot::record;
  using index = slot::index;
  using queue = slot::queue;
  static constexpr auto absent = slot::absent;
  static constexpr auto last_bypass_epoch =
      slot::paused_bypass - 1 - std::numeric_limits<unsigned>::max();
  static constexpr unsigned continuation_turns = 4;
  template <std::size_t Capacity> struct bitmap {
    void insert(std::size_t item) noexcept;
    void erase(std::size_t item) noexcept;
    [[nodiscard]] bool contains(std::size_t item) const noexcept;
    [[nodiscard]] auto word(std::size_t index) const noexcept -> std::uint64_t;
    [[nodiscard]] auto next(std::size_t first = 0) const noexcept -> index;
    [[nodiscard]] bool empty() const noexcept { return used_words == 0; }
    [[nodiscard]] bool intersects(bitmap const &other) const noexcept;
    void clear() noexcept { used_words = 0; }
    void retain(bitmap const &other) noexcept;
    void exclude(bitmap const &other) noexcept;

    static constexpr unsigned word_bits = 64;
    static constexpr auto word_count = (Capacity + word_bits - 1) / word_bits;
    static_assert(word_count <= word_bits);
    std::array<std::uint64_t, word_count> words;
    std::uint64_t used_words{};
  };
  using index_set = bitmap<max_slots>;
  using lane_set = bitmap<max_lanes>;
  struct selection {
    slot *chosen{};
    bool execute{};
    bool adopted_ingress{};
    std::optional<grants::token> grant{};
  };
  struct grant_scratch {
    std::optional<admission::projected_grants> data;
    bool borrowed{};
  };
  struct release_scratch {
    void operator()(grant_scratch *scratch) const noexcept {
      scratch->data.reset();
      scratch->borrowed = false;
    }
  };
  struct readiness {
    std::array<std::uint32_t, max_lanes> core{};
    std::uint32_t global{};
    // inspect fills the projection before selection or dispatch uses it.
    admission::traffic_projection_view traffic;
    std::unique_ptr<grant_scratch, release_scratch> scratch;
    bool projected{};
    std::optional<admission::tick> wake{};
    slot *turn{};
    std::size_t turn_core{};
    // A provisional dispatch can temporarily change the classification
    // used for wake routing without moving the underlying queue entry.
    index_set extra_control;
    index_set extra_payload;

    void release_projection() noexcept {
      projected = false;

      traffic.release_grants();
      scratch.reset();
    }
  };
  struct pending_dispatch {
    std::size_t worker;
    admission::plan const &plan;
    std::optional<grants::token> grant;
  };
  struct waiter {
    std::condition_variable changed;
    slot *payload{};
    std::uint64_t work_wakes{};
  };
  struct wake_batch {
    // At most one work wake per lane and two timer notifications.
    std::array<waiter *, max_lanes + 2> targets;
    std::size_t count{};
  };
  enum class ingress_window : std::uint8_t { shut, open, pending };

  publication reserve_publication(work const &item, bool realtime,
                                  bool staged) noexcept;
  publication try_ingress(work const &item) noexcept;
  [[nodiscard]] bool adopt_ingress(index_set &adopted) noexcept;
  [[nodiscard]] bool matches(work const &item, lane where) const noexcept;
  void match_lanes(lane_set &workers, record const &entry) const noexcept;
  [[nodiscard]] auto index_of(slot const &item) const noexcept -> index;
  [[nodiscard]] auto owner_of(index item) const noexcept -> std::size_t;
  [[nodiscard]] auto find_identity(void const *identity) noexcept -> record *;
  [[nodiscard]] std::size_t
  identity_bucket(void const *identity) const noexcept;
  [[nodiscard]] std::size_t identity_probe(void const *identity) noexcept;
  void erase_identity(void const *identity) noexcept;
  [[nodiscard]] auto choose_free(work const &item) const noexcept -> index;
  void take_free(index item, bool reserved) noexcept;
  void return_free(index item, bool reserved) noexcept;
  void set_queue(slot &item, queue destination) noexcept;
  void mark_stopped(record &entry) noexcept;
  void queue_retirement(slot &item) noexcept;
  static auto pending_queue(record const &entry) noexcept -> queue;
  [[nodiscard]] auto queued(queue kind) const noexcept -> index_set const &;
  [[nodiscard]] auto next_pending(std::size_t first,
                                  bool vector = true) const noexcept -> index;
  void index_placement(index item, record const &entry, bool insert) noexcept;
  void compatible_pending(index_set &result, std::size_t worker) const noexcept;
  [[nodiscard]] bool aged(record const &entry) const noexcept;
  [[nodiscard]] unsigned bypass_count(record const &entry) const noexcept;
  void resume_bypass(record &entry) const noexcept;
  void pause_bypass(record &entry) const noexcept;
  void rebase_bypass() noexcept;
  [[nodiscard]] bool ranks_before(record const &left,
                                  record const &right) const noexcept;
  void prepare_readiness(readiness &state,
                         std::optional<pending_dispatch> committing,
                         bool full = false) noexcept;
  [[nodiscard]] bool
  prepare_incremental_readiness(readiness &state,
                                index_set const &adopted) noexcept;
  void inspect(readiness &state,
               std::optional<pending_dispatch> committing = {},
               bool allow_recall = true) noexcept;
  [[nodiscard]] bool accumulation_allows(record const &entry) const noexcept;
  [[nodiscard]] bool funded(record const &entry) const noexcept;
  [[nodiscard]] static bool traffic_fits(record const &entry,
                                         readiness const &current) noexcept;
  [[nodiscard]] bool control_ready(record const &entry,
                                   lane where) const noexcept;
  [[nodiscard]] bool payload_ready(record const &entry,
                                   readiness const &current) const noexcept;
  [[nodiscard]] bool permit_available(record const &entry, std::size_t worker,
                                      readiness const &current) const noexcept;
  [[nodiscard]] bool runnable(record const &entry, std::size_t worker,
                              readiness const &current) const noexcept;
  [[nodiscard]] selection select(std::size_t worker,
                                 readiness const &current) noexcept;
  void charge_service_turn(std::size_t service) noexcept;
  [[nodiscard]] bool try_continue_segment(record &entry,
                                          std::size_t worker) noexcept;
  unsigned dispatch(selection selected, std::size_t worker,
                    std::unique_lock<std::mutex> &lock, bool realtime,
                    unsigned turn_budget = 1) noexcept;
  void signal_change(std::optional<pending_dispatch> committing = {},
                     wake_batch *wakes = nullptr,
                     readiness *prepared = nullptr) noexcept;
  void signal_change_and_unlock(std::unique_lock<std::mutex> &lock) noexcept;
  void route_wakes(readiness &spare, wake_batch *wakes) noexcept;
  static void notify_waiter(waiter &waiting, wake_batch *wakes) noexcept;
  void publish_usage() noexcept;
  [[nodiscard]] auto core_permits(readiness const &current,
                                  std::size_t worker) const noexcept
      -> std::uint32_t;
  void spend_permit(readiness &current, std::size_t worker) const noexcept;
  void release_wake(std::size_t worker) noexcept;
  void update_timer(std::optional<admission::tick> due,
                    wake_batch *wakes) noexcept;
  void park(std::size_t worker, std::unique_lock<std::mutex> &lock,
            readiness &current, bool maintenance = false) noexcept;
  [[nodiscard]] auto timer_for(std::size_t worker) const noexcept
      -> std::optional<admission::tick>;
  [[nodiscard]] bool retired() const noexcept;
  [[nodiscard]] drive_result drive_locked(std::size_t worker,
                                          admission::tick now,
                                          std::unique_lock<std::mutex> &lock,
                                          bool realtime) noexcept;
  [[nodiscard]] selection select_steady(std::size_t worker,
                                        readiness &current) noexcept;
  [[nodiscard]] admission::tick steady_now() const noexcept;
  [[nodiscard]] admission::accounting_time
  control_time(std::optional<admission::tick> now) noexcept;

  std::span<slot> slots_;
  std::size_t reserved_slots_;
  std::span<admission::core_state const> cores_;
  std::span<lane const> lanes_;
  std::array<index_set, static_cast<std::size_t>(queue::claimed)> scheduled_;
  index_set assessable_;
  index_set assessment_required_;
  index_set core_bound_;
  std::array<index_set, std::bit_width(max_lanes - 1)> placement_bits_;
  std::array<index_set, 2> free_;
  index_set identities_;
  std::array<index, 2 * max_slots> identity_table_;
  std::size_t identity_mask_{};
  std::array<std::size_t, max_lanes> core_representative_{};
  std::array<lane_set, max_lanes> core_lanes_{};
  lane_set core_groups_{};
  lane_set useful_lanes_{};
  lane_set vector_lanes_{};
  service_policy service_;
  std::array<unsigned, admission::class_count> remaining_;
  std::array<record *, admission::class_count> accumulation_{};
  admission::ledger ledger_;
  std::mutex mutex_;
  // During an ingress window the coordinator exclusively owns the scheduled
  // queues. The ingress gate owns free slots and identity insertion.
  std::mutex ingress_mutex_;
  std::atomic<ingress_window> ingress_window_{ingress_window::shut};
  index ingress_head_{absent};
  index ingress_tail_{absent};
  std::size_t ingress_count_{};
  std::array<waiter, max_lanes> waiters_;
  lane_set parked_lanes_{};
  lane_set signaled_lanes_{};
  lane_set reserved_lanes_{};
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
  std::uint64_t bypass_epoch_{};
  std::atomic<bool> closed_{};
  bool prefer_control_{true};
  bool valid_{};
  bool application_cancelled_{};
  bool const track_usage_;
  sched_flow::detail::observation<11> usage_;
  // A prepared selection and its nested wake fallback can coexist.
  std::unique_ptr<std::array<grant_scratch, 2>> grant_storage_;
};

} // namespace sched_flow::cpu::workers

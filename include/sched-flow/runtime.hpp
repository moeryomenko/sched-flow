#pragma once

#include <sched-flow/cpu.hpp>
#include <sched-flow/detail/observation.hpp>
#include <sched-flow/flow.hpp>
#include <sched-flow/io.hpp>
#include <sched-flow/memory/worker.hpp>
#include <sched-flow/runtime-provider.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <ratio>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

namespace sched_flow {

enum class shutdown_mode : std::uint8_t { drain, cancel };
enum class runtime_agent_mode : std::uint8_t {
  unspecified,
  caller_driven,
  runtime_owned,
};
enum class runtime_lane : std::uint8_t { cpu, retirement, io };
enum class runtime_progress : std::uint8_t {
  idle,
  progress,
  retired,
  wrong_agent
};
enum class runtime_join : std::uint8_t { joined, would_deadlock };

// Last I/O-owner checkpoint. See docs/api/runtime.md for obligation coverage.
enum class runtime_io_shutdown_obligation : std::uint8_t {
  none,
  application_callback,
  scheduled_io,
  arena_returns,
  notifier_publishers,
  ring_close,
  ring_commands,
  ring_service,
  ring_publishers,
  ring_native,
  lane_retirement,
};

struct runtime_shutdown_status {
  bool requested{};
  // The actual when_quiescent() publication, independent of thread join.
  bool execution_quiescent{};
  // The fields below are independent observations. Empty/clear does not
  // prove quiescence.
  bool root_publications_pending{};
  bool managed_slot_occupied{};
  std::optional<bool> cpu_work_pending{}; // Empty if no sample is available.
  bool callback_retirement_pending{};
  runtime_io_shutdown_obligation last_io_obligation{};
};

enum class runtime_error : std::uint8_t {
  closed,
  busy,
  capacity,
  invalid_request,
  invalid_deadline,
  invalid_shard,
  self_dependency,
};
enum class runtime_field : std::uint8_t {
  agent_mode,
  cpu,
  provider,
  backing,
  control,
  storage,
  retirement,
  native_io,
  adaptive_prefetch,
  worker_resources,
};

// Opt-in controller for managed probe stages that request prefetch. All
// durations are positive; see docs/api/runtime.md for validation and scope.
struct runtime_prefetch_config {
  std::chrono::nanoseconds window{};
  std::chrono::nanoseconds dwell{};
  std::chrono::nanoseconds trial_limit{};
  std::chrono::nanoseconds service_regression{};
  std::chrono::nanoseconds service_improvement{};
  std::chrono::nanoseconds queue_growth{};
  std::size_t minimum_samples{};
};

enum class runtime_prefetch_reason : std::uint8_t {
  observing,
  reference_recorded,
  insufficient_samples,
  service_stable,
  awaiting_confirmation,
  dwell,
  service_regressed,
  service_improved,
  insufficient_improvement,
  queue_regressed,
  unfinished_age_regressed,
  rejections_increased,
  expirations_increased,
  awaiting_recovery,
  deadline_rate_increased,
  deadline_miss_without_reference,
};

struct runtime_prefetch_status {
  bool demand_only{};
  bool trial{};
  std::uint64_t changes{};
  runtime_prefetch_reason last_change{};
  runtime_prefetch_reason last_decision{};
  std::size_t samples{};
  std::optional<std::chrono::nanoseconds> service_median{};
  std::optional<std::chrono::nanoseconds> queue_median{};
  std::uint64_t windows{};
  std::uint64_t deadline_misses{};
  std::uint64_t deadline_eligible{};
};

enum class runtime_trace_lane : std::uint8_t { submission, io, cpu };
inline constexpr std::size_t runtime_trace_capacity = 32; // Per producer.
inline constexpr std::size_t runtime_submission_producers = 8;

enum class runtime_transition : std::uint8_t {
  offered,
  accepted,
  rejected,
  dependency_ready,
  admission_eligible,
  dispatched,
  execution_started,
  execution_ended,
  native_committed,
  native_result,
  callback_retirement_started,
  callback_retired,
  node_terminal,
  memory_released,
  receiver_delivered,
  skipped,
  prefetch_changed,
};

struct runtime_cpu_charge {
  std::uint64_t read_lines{};
  std::uint64_t write_work{};
  std::uint64_t irregular_accesses{};
  std::uint64_t prefetch_requests{};
  bool operator==(runtime_cpu_charge const &) const noexcept = default;
};

struct runtime_trace_event {
  std::chrono::steady_clock::time_point time{};
  std::uint64_t owner_generation{};
  std::uint64_t offer{};
  std::uint64_t producer{}; // Nonzero for external submission producers.
  flow::flow_handle flow{};
  std::optional<flow::node_id> node{};
  std::optional<io::request_identity> request{};
  runtime_transition transition{};
  flow::route route{};
  std::optional<flow::flow_error> rejection{};
  std::optional<runtime_error> runtime_rejection{};
  std::optional<flow::outcome> outcome{};
  io::stop_reason stop{};
  std::optional<int> native_result{};
  std::optional<std::error_code> file_error{};
  runtime_cpu_charge cpu_charge{};
  std::size_t bytes{};
  std::optional<std::size_t> queue_depth{};
  std::optional<runtime_prefetch_status> prefetch{};
};

// Each count is for (previous upper bound, current upper bound], with a
// final overflow bucket. Durations start at zero.
inline constexpr std::array runtime_latency_bounds{
    std::chrono::microseconds{10},      std::chrono::microseconds{100},
    std::chrono::microseconds{1'000},   std::chrono::microseconds{10'000},
    std::chrono::microseconds{100'000}, std::chrono::microseconds{1'000'000}};
using runtime_latency_histogram =
    std::array<std::uint64_t, runtime_latency_bounds.size() + 1>;

struct runtime_unfinished_offer {
  std::uint64_t offer{};
  std::chrono::steady_clock::duration age{};
};

struct runtime_offer_metrics {
  std::uint64_t offered{};
  std::uint64_t accepted{};
  std::uint64_t rejected{};
  std::uint64_t delivered{};
  std::uint64_t expired{};
  std::uint64_t validating{};
  std::optional<runtime_unfinished_offer> unfinished{};
  runtime_latency_histogram acceptance_latency{};
  runtime_latency_histogram rejection_latency{};
  runtime_latency_histogram offered_to_delivery{};
  runtime_latency_histogram expiration_latency{};
  runtime_latency_histogram dependency_delay{};
  runtime_latency_histogram cpu_queue_delay{};
  std::optional<runtime_latency_histogram> token_delay{};
  runtime_latency_histogram device_service{};
  runtime_latency_histogram callback_retirement{};
  runtime_latency_histogram downstream_delivery{};
};

struct runtime_cpu_usage {
  std::size_t occupied_slots{};
  std::size_t delivering{};
  std::uint32_t active_permits{};
  std::array<std::uint64_t, 4> root_token_credits{};
  runtime_cpu_charge modeled_traffic;
};

struct runtime_device_usage {
  unsigned operations{};
  std::uint64_t bytes{};
};

struct runtime_pmu_scaling {
  std::chrono::nanoseconds time_enabled{};
  std::chrono::nanoseconds time_running{};

  [[nodiscard]] auto scale(std::uint64_t raw) const noexcept
      -> std::optional<long double>;
};

struct runtime_pmu_count {
  std::uint64_t raw{};
  runtime_pmu_scaling timing;
};

struct runtime_hardware_metrics {
  std::optional<std::uint64_t> page_faults;
  std::optional<std::uint64_t> reclaim_events;
  std::optional<std::uint64_t> compaction_events;
  std::optional<std::uint64_t> cache_events;
  std::optional<std::uint64_t> memory_traffic;
  std::optional<std::size_t> mapped_bytes;
  std::optional<std::size_t> resident_bytes;
  std::optional<runtime_pmu_scaling> pmu_scaling;
  std::optional<std::uint64_t> minor_page_faults;
  std::optional<std::uint64_t> major_page_faults;
  std::optional<std::uint64_t> cpu_cycles;
  std::optional<runtime_pmu_count> cache_misses;
  std::optional<runtime_pmu_count> last_level_read_misses;
};

struct runtime_hardware_config {
  std::span<std::byte const> mapping{};
  std::span<unsigned char> residency_scratch{};
  bool sample_host_vmstat{};
  bool sample_thread_pmu{true};
};

// Off-path Linux collection. The runtime only reads the published sample.
class runtime_hardware_sampler {
public:
  runtime_hardware_sampler() noexcept = default;
  ~runtime_hardware_sampler();
  runtime_hardware_sampler(runtime_hardware_sampler const &) = delete;
  auto operator=(runtime_hardware_sampler const &)
      -> runtime_hardware_sampler & = delete;

  [[nodiscard]] bool prepare(runtime_hardware_config config = {}) noexcept;
  void collect() noexcept;
  [[nodiscard]] auto latest() const noexcept -> runtime_hardware_metrics;

private:
  runtime_hardware_config config_{};
  std::size_t page_bytes_{};
  std::uint64_t cache_line_bytes_{};
  bool prepared_{};
  std::array<int, 3> counters_{-1, -1, -1};
  detail::observation<18> published_;
};

struct runtime_metrics {
  std::uint64_t owner_generation{};
  std::optional<memory::retention_usage> retention{};
  std::size_t active_flows{};
  bool managed_slot_occupied{};
  std::optional<runtime_cpu_usage> cpu{};
  runtime_device_usage device{};
  runtime_offer_metrics offers{};
  runtime_hardware_metrics hardware{};
  std::array<std::uint64_t, 3> trace_losses{}; // Indexed by runtime_trace_lane.
  std::uint64_t submission_producer_losses{};
  std::optional<runtime_prefetch_status> prefetch{};
};

enum class initialization_failure : std::uint8_t {
  invalid_configuration,
  overflow,
  short_backing,
  misaligned_backing,
  overlapping_backing,
  busy,
  unsupported,
  native_failure,
};

struct initialization_error {
  initialization_failure cause{};
  runtime_field field{};
  int native_status{};
  int provider_stage{-1};
};

struct runtime_layout {
  std::size_t bytes{};
  std::size_t alignment{};
  std::size_t control_bytes{};
  std::size_t control_alignment{};
  std::size_t threads{};
  unsigned ring_entries{};
  unsigned notifier_descriptors{};
  unsigned file_descriptors{};
  std::size_t cpu_application_slots{};
  std::size_t io_application_slots{};
  std::size_t quiescence_slots{};
  flow::frontier_limits managed_frontier{};
  // Discovery counts are populated for topology-based worker policies.
  std::size_t eligible_worker_cpus{};
  std::size_t worker_cache_groups{};
  // A successful startup pins these agents to the reported CPU.
  std::optional<int> io_cpu{};
  std::optional<int> retirement_cpu{};
};

class runtime;
class runtime_owner;
class runtime_control;
struct runtime_config;

namespace runtime_detail {
struct state;
class transform_sender;

struct trace_buffer {
  void record(runtime_trace_event const &) noexcept;
  auto drain(std::span<runtime_trace_event>) noexcept -> std::size_t;
  auto losses() const noexcept -> std::uint64_t;

private:
  std::atomic_flag reading_{};
  std::atomic<std::uint64_t> lost_{};
  std::array<runtime_trace_event, runtime_trace_capacity> records_{};
  std::atomic<std::uint64_t> read_{};
  std::atomic<std::uint64_t> written_{};
};

struct offer_stamp {
  std::uint64_t id;
  std::chrono::steady_clock::time_point time;
  std::uint64_t producer{};
  trace_buffer *trace{};
};

// Starts through retained sender handles can arrive after execution detaches.
// The control identity keeps their submission telemetry live.
struct offer_observer {
  auto offer() noexcept -> offer_stamp;
  void reject(offer_stamp, flow::flow_error) noexcept;
  void reject(offer_stamp, runtime_error) noexcept;

  void record(offer_stamp, runtime_trace_event) noexcept;
  auto drain(std::span<runtime_trace_event>) noexcept -> std::size_t;
  auto losses() const noexcept -> std::uint64_t;
  std::uint64_t generation{};
  std::atomic<std::uint64_t> offered{};
  std::atomic<std::uint64_t> rejected{};
  std::atomic<std::uint64_t> validating{};
  std::array<std::atomic<std::uint64_t>, runtime_latency_histogram{}.size()>
      rejection_latency{};
  std::atomic<std::uint64_t> producer_losses{};

private:
  struct producer_buffer {
    std::atomic<std::uint64_t> owner{};
    trace_buffer trace;
  };
  std::array<producer_buffer, runtime_submission_producers> producers_;
  std::atomic<std::size_t> next_reader_{};
  void reject(offer_stamp, runtime_trace_event) noexcept;
};

struct observer {
  void *context;
  void (*complete)(void *, std::optional<runtime_error>) noexcept;
};
struct io_work {
  std::chrono::steady_clock::time_point deadline;
  void *context;
  void (*complete)(void *, std::optional<runtime_error>, bool) noexcept;
  bool (*stopping)(void *) noexcept;
};
} // namespace runtime_detail

// Keep this independent caller-owned identity alive until idle, including
// after join if any scheduler, sender, observer or kernel handle survives.
class runtime_control {
public:
  runtime_control() noexcept = default;
  ~runtime_control();
  runtime_control(runtime_control const &) = delete;
  auto operator=(runtime_control const &) -> runtime_control & = delete;
  [[nodiscard]] bool idle() const noexcept;

private:
  friend struct runtime_detail::state;
  friend class runtime_owner;
  friend class runtime;
  friend class runtime_reference;
  friend class runtime_detail::transform_sender;

  void retain() noexcept;
  void release() noexcept;
  bool enter() noexcept;
  void leave() noexcept;
  void observe(runtime_detail::observer) noexcept;
  auto submit(runtime_detail::io_work const &) noexcept
      -> std::optional<runtime_error>;

  std::atomic<unsigned> references_{};
  std::atomic<unsigned> gate_{};
  std::atomic<bool> quiescent_{};
  std::atomic<bool> detached_{};
  execution::detail::hosted_mutex observers_mutex_;
  std::array<runtime_detail::observer, 8> observers_{};
  runtime_detail::offer_observer offers_;
  runtime_detail::state *state_{};
  execution::detail::pool_backend cpu_{};
};

class runtime_reference {
public:
  explicit runtime_reference(runtime_control &control) noexcept
      : control_(&control) {
    control_->retain();
  }
  runtime_reference(runtime_reference const &other) noexcept
      : runtime_reference(*other.control_) {}
  auto operator=(runtime_reference const &other) noexcept
      -> runtime_reference & {
    if (this != &other) {
      other.control_->retain();

      control_->release();
      control_ = other.control_;
    }

    return *this;
  }
  ~runtime_reference() { control_->release(); }
  bool operator==(runtime_reference const &) const noexcept = default;

  void observe(runtime_detail::observer observer) const noexcept {
    control_->observe(observer);
  }
  auto submit(runtime_detail::io_work const &work) const noexcept {
    return control_->submit(work);
  }

private:
  friend struct runtime_detail::state;
  friend class runtime_detail::transform_sender;
  friend class runtime;
  runtime_control *control_;
};

namespace io {
using shard_id = std::uint32_t;
class scheduler;

namespace detail {
class runtime_schedule_sender {
  using signatures =
      execution::completion_signatures<execution::set_value_t(),
                                       execution::set_error_t(runtime_error),
                                       execution::set_stopped_t()>;

  template <class Receiver> class operation {
  public:
    using operation_state_concept = execution::operation_state_t;
    template <class R>
    operation(runtime_schedule_sender const &sender, R &&receiver) noexcept
        : ref_(sender.ref_), deadline_(sender.deadline_), id_(sender.id_),
          receiver_(std::forward<R>(receiver)) {}
    operation(operation &&) = delete;

    void start() & noexcept {
      if (id_ != 0) {
        complete(this, runtime_error::invalid_shard, false);
      } else if (!deadline_) {
        complete(this, runtime_error::invalid_deadline, false);
      } else if (stopping(this)) {
        complete(this, {}, true);
      } else if (auto error =
                     ref_.submit({*deadline_, this, complete, stopping})) {
        complete(this, error, *error == runtime_error::closed);
      }
    }

  private:
    static bool stopping(void *context) noexcept {
      return execution::detail::schedule_stop_requested(
          static_cast<operation *>(context)->receiver_);
    }
    static void complete(void *context, std::optional<runtime_error> error,
                         bool stopped) noexcept {
      auto &receiver = static_cast<operation *>(context)->receiver_;
      if (stopped)
        execution::set_stopped(std::move(receiver));
      else if (error)
        execution::set_error(std::move(receiver), *error);
      else
        execution::set_value(std::move(receiver));
    }
    runtime_reference ref_;
    std::optional<std::chrono::steady_clock::time_point> deadline_;
    shard_id id_;
    Receiver receiver_;
  };

public:
  using sender_concept = execution::sender_t;
  using completion_signatures = signatures;
  auto get_env() const noexcept;

  template <execution::receiver_of<signatures> R>
    requires std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
             std::is_nothrow_destructible_v<std::remove_cvref_t<R>>
  auto connect(R &&receiver) const noexcept {
    return operation<std::remove_cvref_t<R>>{*this, std::forward<R>(receiver)};
  }

private:
  friend class io::scheduler;
  runtime_schedule_sender(
      runtime_reference const &ref,
      std::optional<std::chrono::steady_clock::time_point> deadline,
      shard_id id) noexcept
      : ref_(ref), deadline_(deadline), id_(id) {}

  runtime_reference ref_;
  std::optional<std::chrono::steady_clock::time_point> deadline_;
  shard_id id_;
};
} // namespace detail

class scheduler {
public:
  using scheduler_concept = execution::scheduler_t;
  using clock = std::chrono::steady_clock;
  auto schedule_at(clock::time_point deadline) const noexcept {
    return detail::runtime_schedule_sender{ref_, deadline, id_};
  }
  auto schedule() const noexcept {
    return schedule_at(clock::time_point::min());
  }
  template <std::integral Rep, class Period>
    requires std::convertible_to<std::chrono::duration<Rep, Period>,
                                 clock::duration>
  auto schedule_after(std::chrono::duration<Rep, Period> delay) const noexcept {
    const auto now = clock::now();
    if (delay <= decltype(delay)::zero())
      return schedule_at(now);

    using scale = std::ratio_divide<Period, clock::period>;

    const auto ticks = static_cast<std::uintmax_t>(delay.count());
    const auto limit =
        static_cast<std::uintmax_t>(clock::duration::max().count());
    if (ticks > limit / scale::num)
      return detail::runtime_schedule_sender{ref_, std::nullopt, id_};

    const clock::duration elapsed{static_cast<clock::rep>(ticks * scale::num)};
    if (now > clock::time_point::max() - elapsed)
      return detail::runtime_schedule_sender{ref_, std::nullopt, id_};

    return schedule_at(now + elapsed);
  }
  bool operator==(scheduler const &) const noexcept = default;

private:
  friend class sched_flow::runtime;
  friend class detail::runtime_schedule_sender;
  scheduler(runtime_reference const &ref, shard_id id) noexcept
      : ref_(ref), id_(id) {}
  runtime_reference ref_;
  shard_id id_;
};

inline auto detail::runtime_schedule_sender::get_env() const noexcept {
  return execution::detail::schedule_attributes<scheduler, false>{
      scheduler{ref_, id_}};
}
} // namespace io

// Two application-prepared arenas from the declared account and reclamation
// domain. The binding is exclusive to this runtime through return detachment.
struct runtime_storage {
  memory::root_account *account{};
  memory::reclamation_domain *reclamation{};
  memory::arena *input{};
  memory::arena *output{};
};

enum class runtime_startup_step : std::uint8_t {
  bind_control,
  start_cpu,
  start_retirement,
  start_io,
  ready_io,
};

enum class runtime_cpu_policy : std::uint8_t {
  single_cpu,
  one_worker_per_core,
  one_worker_per_logical_cpu,
};

struct runtime_config {
  runtime_agent_mode agent_mode{};
  int cpu{-1};
  std::size_t authorized_threads{};
  // Leave both empty for capability-only startup. Supply both to require
  // the running kernel's exact release and build.
  std::string_view kernel_release{};
  std::string_view kernel_build{};
  // Legacy explicit development entry point; requires both pins empty.
  bool development_probe{};
  runtime_storage storage{};
  runtime_control *control{};
  std::span<std::byte> backing{};
  // Optional external setup checkpoint. Return a positive status to fail.
  void *checkpoint_context{};
  int (*checkpoint)(void *, runtime_startup_step) noexcept {};
  runtime_hardware_sampler const *hardware_sampler{};
  std::optional<runtime_prefetch_config> adaptive_prefetch{};
  // Topology policies require runtime_owned mode. An empty set uses the
  // starter's effective affinity. A supplied set must include cpu.
  runtime_cpu_policy cpu_policy{};
  std::span<int const> allowed_worker_cpus{};
  // An empty placement inherits the starter's affinity.
  std::optional<int> io_cpu{};
  std::optional<int> retirement_cpu{};
  // Optional, one distinct prepared resource per owned CPU lane.
  std::span<std::shared_ptr<memory::worker_resource> const> worker_resources{};
};

// Startup-only normal-class and root budget. Rate is in modeled units/second;
// burst is in whole modeled units. All rates must be positive.
struct runtime_fixed_cpu_profile {
  runtime_cpu_charge rate;
  runtime_cpu_charge burst;
};

// A validated, still caller-owned buffered descriptor. Keep it open and its
// status flags unchanged until admission decides whether ownership transfers.
class runtime_file {
public:
  [[nodiscard]] static auto inspect(int descriptor) noexcept
      -> std::expected<runtime_file, io::io_error>;

private:
  friend struct runtime_detail::state;
  int fd_{-1};
  std::uint64_t max_request_{};
  unsigned access_{};
};

// Indexed by flow::node_id; graph edges, ranges and authorization come from
// flow::description. A callback only borrows its stage for the invocation.
struct runtime_task_stage {
  void *context{};
  flow::outcome (*run)(void *, flow::node_id, flow::stage const &) noexcept {};
};

struct runtime_vector_stage {
  cpu::kernel_handle kernel;
  std::size_t input{};
  std::size_t output{};
  std::optional<std::size_t> starts{};
  cpu::dispatch_options options{};
};

enum class runtime_file_action : std::uint8_t { read_exactly, write_all };
struct runtime_file_stage {
  runtime_file_action action{};
  std::size_t file{};
  std::size_t access{};
  std::uint64_t offset{};
  std::optional<std::chrono::steady_clock::time_point> deadline{};
};

using runtime_stage =
    std::variant<runtime_task_stage, runtime_vector_stage, runtime_file_stage>;

struct runtime_node_result {
  flow::outcome outcome{};
  std::variant<std::monostate, io::transfer_result, io::io_error,
               cpu::dispatch_error>
      detail{};
};

struct runtime_flow_result {
  flow::flow_handle identity;
  std::span<runtime_node_result const> nodes;
  std::span<memory::lease> future; // Move out owned leases during completion.
  std::span<std::optional<io::io_error> const> file_close_errors;
};

struct runtime_flow_completion {
  void *context{};
  void (*complete)(void *, runtime_flow_result) noexcept {};
};

struct file_transform_request {
  runtime_file input;
  runtime_file output;
  memory::buffer_lease read_buffer;
  memory::buffer_lease output_buffer;
  std::uint64_t input_offset{};
  std::uint64_t output_offset{};
  cpu::dispatch_options affine{};
  std::optional<std::chrono::steady_clock::time_point> deadline{};
};

struct file_transform_result {
  io::transfer_result read;
  io::transfer_result written;
  memory::buffer_lease output;
};

enum class file_transform_stage : std::uint8_t { read, vector, write, close };
// Emitted only after acceptance. Cleanup errors do not erase I/O effects.
struct file_transform_error {
  file_transform_stage stage{};
  std::variant<io::io_error, cpu::dispatch_error, io::stop_reason> cause;
  io::transfer_result read;
  io::transfer_result written;
  std::array<std::optional<io::io_error>, 2> cleanup_errors;
};

namespace runtime_detail {
using transform_outcome =
    std::variant<file_transform_result, file_transform_error, runtime_error>;
using transform_done = void (*)(void *, transform_outcome) noexcept;

class transform_sender {
  using signatures = execution::completion_signatures<
      execution::set_value_t(file_transform_result),
      execution::set_error_t(file_transform_error),
      execution::set_error_t(runtime_error)>;

  static void submit(runtime_reference const &ref,
                     file_transform_request &request, inplace_stop_token token,
                     transform_done, void *) noexcept;

  template <class Receiver> class operation {
  public:
    using operation_state_concept = execution::operation_state_t;
    template <class R>
    operation(transform_sender &&sender, R &&receiver) noexcept
        : ref_(sender.ref_), request_(std::move(sender.request_)),
          receiver_(std::forward<R>(receiver)) {}
    operation(operation &&) = delete;
    void start() & noexcept {
      const auto &token =
          get_stop_token(execution::get_env(std::as_const(receiver_)));
      if constexpr (std::same_as<std::remove_cvref_t<decltype(token)>,
                                 inplace_stop_token>)
        submit(ref_, request_, token, &complete, this);
      else
        submit(ref_, request_, {}, &complete, this);
    }

  private:
    static void complete(void *context, transform_outcome result) noexcept {
      auto &receiver = static_cast<operation *>(context)->receiver_;
      std::visit(
          [&receiver]<class T>(T &&value) noexcept {
            if constexpr (std::same_as<T, file_transform_result>)
              execution::set_value(std::move(receiver), std::forward<T>(value));
            else
              execution::set_error(std::move(receiver), std::forward<T>(value));
          },
          std::move(result));
    }
    runtime_reference ref_;
    file_transform_request request_;
    Receiver receiver_;
  };

public:
  using sender_concept = execution::sender_t;
  using completion_signatures = signatures;

  template <execution::receiver_of<signatures> R>
    requires std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
             std::is_nothrow_destructible_v<std::remove_cvref_t<R>> &&
             (std::same_as<stop_token_of_t<execution::env_of_t<
                               std::remove_cvref_t<R> const &>>,
                           never_stop_token> ||
              std::same_as<stop_token_of_t<execution::env_of_t<
                               std::remove_cvref_t<R> const &>>,
                           inplace_stop_token>)
  auto connect(R &&receiver) && noexcept {
    return operation<std::remove_cvref_t<R>>{std::move(*this),
                                             std::forward<R>(receiver)};
  }

private:
  friend class sched_flow::runtime;
  transform_sender(runtime_reference const &ref,
                   file_transform_request request) noexcept
      : ref_(ref), request_(std::move(request)) {}
  runtime_reference ref_;
  file_transform_request request_;
};

class quiescence_sender {
  using signatures =
      execution::completion_signatures<execution::set_value_t(),
                                       execution::set_error_t(runtime_error)>;

  template <class Receiver> class operation {
  public:
    using operation_state_concept = execution::operation_state_t;
    template <class R>
    operation(runtime_reference const &ref, R &&receiver) noexcept
        : ref_(ref), receiver_(std::forward<R>(receiver)) {}
    operation(operation &&) = delete;
    void start() & noexcept { ref_.observe({this, &complete}); }

  private:
    static void complete(void *context,
                         std::optional<runtime_error> error) noexcept {
      auto &receiver = static_cast<operation *>(context)->receiver_;
      if (error)
        execution::set_error(std::move(receiver), *error);
      else
        execution::set_value(std::move(receiver));
    }
    runtime_reference ref_;
    Receiver receiver_;
  };

public:
  using sender_concept = execution::sender_t;
  using completion_signatures = signatures;
  explicit quiescence_sender(runtime_reference const &ref) noexcept
      : ref_(ref) {}

  template <execution::receiver_of<signatures> R>
    requires std::is_nothrow_constructible_v<std::remove_cvref_t<R>, R> &&
             std::is_nothrow_destructible_v<std::remove_cvref_t<R>>
  auto connect(R &&receiver) const noexcept {
    return operation<std::remove_cvref_t<R>>{ref_, std::forward<R>(receiver)};
  }

private:
  runtime_reference ref_;
};
} // namespace runtime_detail

class runtime {
public:
  runtime(runtime const &) = delete;
  auto operator=(runtime const &) -> runtime & = delete;

  [[nodiscard]] auto task_scheduler() const noexcept -> cpu::task_scheduler;
  [[nodiscard]] auto vector_scheduler() const noexcept -> cpu::vector_scheduler;
  [[nodiscard]] auto io_scheduler(io::shard_id shard = 0) const noexcept
      -> io::scheduler {
    return io::scheduler{ref_, shard};
  }
  [[nodiscard]] auto transform_file(file_transform_request request) noexcept {
    return runtime_detail::transform_sender{ref_, std::move(request)};
  }
  [[nodiscard]] auto try_submit(flow::description const &plan,
                                std::span<runtime_stage const> stages,
                                std::span<runtime_file const> files,
                                runtime_flow_completion completion,
                                inplace_stop_token stop = {}) noexcept
      -> std::expected<flow::flow_handle, flow::flow_error>;
  // Submits one useful CPU node with no FLOW resources or edges. Acceptance
  // keeps an independent provider reference through completion return.
  [[nodiscard]] auto try_submit_provider_task(
      flow::description const &plan, provider_task const &task,
      runtime_flow_completion completion, inplace_stop_token stop = {}) noexcept
      -> std::expected<flow::flow_handle, flow::flow_error>;
  // Nonblocking samples of individual ledgers; not a cross-lane transaction.
  [[nodiscard]] auto metrics() const noexcept -> runtime_metrics;
  // Copy and remove up to output.size() events; zero on contention or empty.
  [[nodiscard]] auto drain_trace(runtime_trace_lane lane,
                                 std::span<runtime_trace_event> output) noexcept
      -> std::size_t;
  void request_shutdown(shutdown_mode mode) noexcept;
  // No allocation, waiting or progress. Concurrent observations are safe
  // while the runtime owner remains alive; serialize against destruction.
  [[nodiscard]] auto shutdown_status() const noexcept
      -> runtime_shutdown_status;
  [[nodiscard]] auto when_quiescent() const noexcept {
    return runtime_detail::quiescence_sender{ref_};
  }
  [[nodiscard]] auto drive(runtime_lane lane, std::size_t limit) noexcept
      -> runtime_progress;
  [[nodiscard]] auto join() noexcept -> runtime_join;

private:
  friend struct runtime_detail::state;
  explicit runtime(runtime_control &control) noexcept : ref_(control) {}
  auto submit_managed(flow::description const &plan,
                      std::span<runtime_stage const> stages,
                      std::span<runtime_file const> files,
                      runtime_flow_completion completion,
                      inplace_stop_token stop,
                      provider_task const *provider) noexcept
      -> std::expected<flow::flow_handle, flow::flow_error>;
  runtime_reference ref_;
};

class runtime_owner {
public:
  runtime_owner(runtime_owner &&) noexcept;
  auto operator=(runtime_owner &&) noexcept -> runtime_owner &;
  ~runtime_owner();
  [[nodiscard]] auto operator->() const noexcept -> runtime *;
  [[nodiscard]] auto operator*() const noexcept -> runtime & {
    return *operator->();
  }

private:
  friend struct runtime_detail::state;
  explicit runtime_owner(runtime_detail::state *state) noexcept
      : state_(state) {}
  runtime_detail::state *state_;
};

[[nodiscard]] auto runtime_requirements(runtime_config const &) noexcept
    -> std::expected<runtime_layout, initialization_error>;
[[nodiscard]] auto make_runtime(runtime_config const &) noexcept
    -> std::expected<runtime_owner, initialization_error>;
[[nodiscard]] auto
runtime_requirements_fixed_cpu(runtime_config const &,
                               runtime_fixed_cpu_profile) noexcept
    -> std::expected<runtime_layout, initialization_error>;
[[nodiscard]] auto make_runtime_fixed_cpu(runtime_config const &,
                                          runtime_fixed_cpu_profile) noexcept
    -> std::expected<runtime_owner, initialization_error>;

} // namespace sched_flow

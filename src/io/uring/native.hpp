#pragma once

#include "callback_retirement.hpp"
#include "owner_cycle.hpp"
#include "registration.hpp"

#include <sched-flow/io.hpp>

#include <liburing.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <variant>
#include <vector>

namespace sched_flow::io::uring {

using clock = std::chrono::steady_clock;
inline constexpr std::uint64_t native_id_bit = std::uint64_t{1} << 63U;
inline constexpr std::uint64_t storage_lane_bit = native_id_bit >> 1U;

class native_service;

// Owner-local absolute tickets. Normal rings qualify the consumed prefix
// using the shared head. SQPOLL qualifies the release-published prefix;
// its CQ may become visible before its asynchronous shared head update.
class submission_progress {
public:
  void observe(unsigned before, unsigned after, int result) noexcept;
  void observe_flush(unsigned tail) noexcept;
  [[nodiscard]] std::uint64_t ticket(unsigned pending) const noexcept;
  [[nodiscard]] bool published(std::uint64_t ticket) const noexcept;

private:
  std::uint64_t qualified_{};
  unsigned flushed_{};
};

// Only the ring owner commits and observes tickets. Wake and post are remote
// entry points on an independently-lived port.
class native_port {
public:
  virtual ~native_port() = default;
  virtual bool post(command &record) noexcept = 0;
  virtual void wake() noexcept = 0;
  virtual std::optional<std::uint64_t> commit(io_uring_sqe const &sqe,
                                              bool management) noexcept = 0;
  virtual bool published(std::uint64_t ticket) const noexcept = 0;
  virtual bool can_cancel(std::uint64_t) const noexcept { return true; }
  virtual void bind(native_service *) noexcept {}
  virtual registration_table *registrations() noexcept { return nullptr; }
};

struct device_limit {
  unsigned operations;
  std::uint64_t bytes;
};

// The fixed list contains every participating port and outlives the service
// registrations. Ports remain alive through all release notification tails.
class device_group {
public:
  class account {
  public:
    [[nodiscard]] auto usage() const noexcept -> device_limit;

  private:
    friend class device_group;
    std::atomic<std::uint64_t> state_{};
  };

  device_group(device_limit limit,
               std::initializer_list<native_port *> participants);
  device_group(device_limit limit, native_port &port) noexcept;
  // Bind exclusive, zero-initialized backing that can outlive the group.
  device_group(device_limit limit, native_port &port, account &) noexcept;

private:
  void validate() const noexcept;
  friend class native_service;
  [[nodiscard]] unsigned index(native_port const &port) const noexcept;
  [[nodiscard]] bool fits(std::uint64_t bytes, unsigned owner) const noexcept;
  [[nodiscard]] bool try_turn(unsigned owner) noexcept;
  [[nodiscard]] bool try_acquire(std::uint64_t bytes, unsigned owner) noexcept;
  void release(std::uint64_t bytes) noexcept;
  void release_turn(unsigned owner) noexcept;
  void notify() const noexcept;

  const device_limit limit_;
  const std::vector<native_port *> owned_participants_;
  native_port *single_{};
  const std::span<native_port *const> participants_;
  account local_account_;
  std::atomic<std::uint64_t> &state_;
  std::atomic<std::uint64_t> admissions_{};
};

enum class descriptor_kind : std::uint8_t { ordinary, direct };
struct native_descriptor {
  int number;
  descriptor_kind kind;
};

struct positional_file {
  std::uint64_t max_request;
  std::uint32_t memory_alignment = 1;
  std::uint32_t offset_alignment = 1;
};

class native_close;
struct native_sync_epoch;

// Stable private control storage. The creator keeps it alive through teardown,
// all remote publication tails and all connected waiters. It is not a public
// descriptor handle. Successful attachment transfers descriptor ownership.
class native_resource {
public:
  native_resource() = default;
  ~native_resource();
  native_resource(native_resource const &) = delete;
  native_resource &operator=(native_resource const &) = delete;

private:
  friend class native_service;
  friend class native_transfer;
  friend class registration_table;
  native_service *service_{};
  native_descriptor descriptor_{-1, descriptor_kind::ordinary};
  fixed_file fixed_{};
  bool fixed_retiring_{};
  int fixed_close_error_{};
  std::optional<positional_file> file_;
  native_sync_epoch *sync_head_{};
  native_sync_epoch *sync_tail_{};
  std::uint64_t last_write_{};
  std::optional<io_error> write_failure_;
  // Optional managed storage remains alive until the descriptor retires.
  std::shared_ptr<void> attachment_;
  publication_gate transfers_{publication_gate::max_capacity};
  std::atomic<native_close *> waiters_{};
  std::atomic<bool> cleanup_{};
  std::optional<io_error> close_error_;
  bool recovery_ = false;
  std::uint64_t close_logical_{};
  std::uint64_t close_id_{};
  std::uint64_t close_ticket_{};
};

enum class start_result : std::uint8_t { accepted, capacity, closing };
enum class traffic_class : std::uint8_t { foreground, background };
enum class transfer_transition : std::uint8_t {
  eligible,
  committed,
  result,
  callback_retiring,
  retired,
};

struct transfer_event {
  transfer_transition transition;
  request_identity request;
  std::uint64_t bytes;
  std::size_t active;
  stop_reason stop;
  int result;
};

struct transfer_observer {
  // Internal, bounded observation on the native owner thread.
  void *context{};
  void (*notify)(void *, transfer_event const &) noexcept {};
};
struct stop_binding {
  void *context{};
  void *(*construct)(void *, void (*)(void *) noexcept, void *) noexcept {};
  void (*destroy)(void *) noexcept {};
};

struct transfer_options {
  std::optional<clock::time_point> deadline{};
  traffic_class traffic = traffic_class::foreground;
  std::uint8_t priority = 0;
  std::uint64_t ordering_key = 0; // Zero means unordered.
  inplace_stop_token stop_token{};
  bool exact = false;
  stop_binding stop{};
  transfer_observer observer{};
};

struct stopped {};
using transfer_outcome = std::variant<transfer_result, io_error, stopped>;

using native_stop_callback =
    stop_callback_for_t<inplace_stop_token, control::stop_notification>;
using native_callback_retirement =
    control::callback_retirement_service<sizeof(native_stop_callback),
                                         alignof(native_stop_callback)>;

// Caller retains the operation, buffer, and stop token notification context
// through delivery and synchronizes remote calls that refer to the operation.
class native_transfer {
public:
  using completion = void (*)(void *, transfer_outcome) noexcept;
  native_transfer(native_resource &resource, mutable_buffer bytes,
                  std::uint64_t offset, completion done, void *context,
                  transfer_options options = {}) noexcept;
  native_transfer(native_resource &resource, const_buffer bytes,
                  std::uint64_t offset, completion done, void *context,
                  transfer_options options = {}) noexcept;
  native_transfer(native_resource &resource, operation_kind sync,
                  completion done, void *context,
                  transfer_options options) noexcept;
  native_transfer(native_resource &resource, fixed_buffer buffer,
                  memory::buffer_lease access, operation_kind kind,
                  std::uint64_t offset, completion done, void *context,
                  transfer_options options = {}) noexcept;

private:
  friend class native_service;
  static void adopt(void *record) noexcept;
  static void finish(void *record) noexcept;
  static void wake(void *context, control::progress) noexcept;
  static void notify_stop(void *record) noexcept;
  static control::operation_control::notification
  notification(native_resource &resource) noexcept;
  void record_stop(stop_reason reason) noexcept;
  [[nodiscard]] stop_reason reason() const noexcept;

  native_resource &resource_;
  std::optional<fixed_buffer> fixed_buffer_;
  memory::buffer_lease access_;
  const_buffer buffer_;
  std::byte *read_address_;
  operation_kind kind_;
  std::uint64_t offset_;
  completion done_;
  void *context_;
  transfer_options options_;
  command command_{adopt, this};
  native_service *service_{};
  std::atomic<unsigned> control_{};
  control::operation_control lifetime_;
  std::optional<control::operation_control::work_ref> work_;
  std::optional<native_callback_retirement::reservation> callback_;
  transfer_outcome terminal_{stopped{}};
};

class native_close {
public:
  using completion = void (*)(void *, std::optional<io_error>) noexcept;
  native_close(native_resource &resource, completion done,
               void *context) noexcept;
  ~native_close();
  native_close(native_close const &) = delete;
  native_close &operator=(native_close const &) = delete;

private:
  friend class native_service;
  native_close() noexcept = default; // The retired-list marker.
  native_resource *resource_{};
  completion done_{};
  void *context_{};
  publication_gate *quota_{};
  native_close *next_{};
  bool started_ = false;
};

struct native_limits {
  unsigned operations = 32;
  unsigned native_requests = 16;
  unsigned resources = 16;
  unsigned payloads = 32;
  unsigned timers = 16;
  unsigned deliveries = 32;
  unsigned close_waiters = 16;
  unsigned stop_callbacks = 16;
  unsigned bypass_limit = 8;
  unsigned foreground_weight = 3;
  unsigned background_weight = 1;
  std::uint64_t context_generation = 1;
  std::uint32_t owner_index = 0;
};

class native_service {
public:
  struct static_backing;
  native_service(native_port &port, device_group &device,
                 native_limits limits = {});
  native_service(native_port &port, device_group &device, native_limits limits,
                 static_backing &backing,
                 native_callback_retirement &callbacks) noexcept;
  ~native_service();
  native_service(native_service const &) = delete;
  native_service &operator=(native_service const &) = delete;

  // Owner-only setup. Failure does not transfer the descriptor.
  [[nodiscard]] bool attach(native_resource &, native_descriptor,
                            std::optional<positional_file> = {},
                            std::shared_ptr<void> attachment = {}) noexcept;
  // Pre-start reservation: a started waiter has no capacity failure path.
  [[nodiscard]] bool reserve(native_close &) noexcept;
  [[nodiscard]] start_result post(native_transfer &) noexcept;
  void stop(native_transfer &, stop_reason = stop_reason::requested) noexcept;
  void start(native_close &) noexcept;
  // Last-handle cleanup can use existing resource storage without a waiter.
  void request_cleanup(native_resource &) noexcept;
  // Owner-only, after close delivery. Transfers unresolved descriptor
  // ownership for reconciliation. A numeric descriptor is never a retry token.
  [[nodiscard]] std::optional<native_descriptor>
  take_recovery(native_resource &) noexcept;

  [[nodiscard]] bool service_one(phase current) noexcept;
  [[nodiscard]] bool pending() const noexcept;
  [[nodiscard]] bool stop_pending(std::uint64_t &cancel_ticket) const noexcept;
  [[nodiscard]] std::optional<clock::time_point> deadline() const noexcept;
  [[nodiscard]] bool quiescent() const noexcept;
  void require_cleanup_requested() const noexcept;
  [[nodiscard]] std::uint64_t completion_burst() const noexcept;
  void complete(std::uint64_t identity, unsigned flags, int result) noexcept;

private:
  friend class native_transfer;
  friend class registration_table;
  struct record {
    native_transfer *op{};
    native_sync_epoch *sync{};
    std::uint64_t logical{};
    std::uint64_t entered{};
    std::uint64_t target{};
    std::uint64_t target_ticket{};
    std::uint64_t last_target{};
    std::uint64_t cancel{};
    std::uint64_t cancel_ticket{};
    std::uint64_t confirmed{};
    std::uint64_t request_size{};
    std::optional<transfer_outcome> outcome;
    registration_table::buffer_access buffer_access;
    bool target_retired = false;
  };

public:
  struct static_backing {
    std::array<record, 1> records{};
    std::array<native_resource *, 2> resources{};
  };

private:
  void bind() noexcept;
  void check_owner() const noexcept;
  void adopt(native_transfer &) noexcept;
  void adopt_sync(record &) noexcept;
  void finish_sync(native_sync_epoch &, transfer_outcome) noexcept;
  [[nodiscard]] bool try_admit_sync(native_sync_epoch &) noexcept;
  [[nodiscard]] bool sync_ready(native_sync_epoch const &) const noexcept;
  void stop_waiting(record &, stop_reason) noexcept;
  [[nodiscard]] bool control() noexcept;
  [[nodiscard]] bool expire() noexcept;
  [[nodiscard]] bool admit() noexcept;
  [[nodiscard]] bool deliver() noexcept;
  [[nodiscard]] bool blocked_by_order(record const &) const noexcept;
  [[nodiscard]] bool valid_range(native_transfer const &) const noexcept;
  [[nodiscard]] std::uint64_t request_size(record const &) const noexcept;
  [[nodiscard]] bool try_admit(record &) noexcept;
  void observe(record const &, transfer_transition, std::uint64_t charge = 0,
               int result = 0) noexcept;
  void retire_target(record &, int result) noexcept;
  void advance_suffix(record &) noexcept;
  void drop_turn(record &) noexcept;
  void finish_close(native_resource &, int result) noexcept;
  [[nodiscard]] std::uint64_t next_logical() noexcept;
  [[nodiscard]] std::uint64_t identity() noexcept;
  [[nodiscard]] io_error error(record const &, std::error_code, effect_state,
                               stop_reason = {}) const noexcept;
  [[nodiscard]] io_error error(record const &r, std::errc code,
                               effect_state effects,
                               stop_reason reason = {}) const noexcept {
    return error(r, std::make_error_code(code), effects, reason);
  }
  static void deliver_close(native_close &) noexcept;

  native_port &port_;
  device_group &device_;
  const native_limits limits_;
  const unsigned owner_slot_;
  const std::thread::id thread_;
  publication_gate operations_;
  publication_gate sync_reservations_;
  publication_gate payloads_;
  publication_gate timers_;
  publication_gate deliveries_;
  publication_gate close_waiters_;
  std::optional<native_callback_retirement> owned_callbacks_;
  native_callback_retirement &callbacks_;
  std::vector<record> owned_records_;
  std::vector<native_sync_epoch> sync_epochs_;
  std::vector<native_resource *> owned_resources_;
  std::span<record> records_;
  std::span<native_resource *> resources_;
  static native_close retired_;
  native_close *ready_close_{};
  record *turn_{};
  native_sync_epoch *sync_turn_{};
  std::uint64_t sequence_{};
  std::uint64_t logical_{};
  unsigned active_{};
  unsigned class_index_{};
  unsigned class_served_{};
  bool more_control_{};
  bool more_deadlines_{};
  bool more_admission_{};
  bool more_delivery_{};
};

[[noreturn]] void control_failure(const char *action, int error = 0) noexcept;
[[nodiscard]] auto next_context_generation() noexcept -> std::uint64_t;

} // namespace sched_flow::io::uring

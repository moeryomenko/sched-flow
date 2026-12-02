#pragma once

#include "device/block_discard.hpp"
#include "native.hpp"
#include "poll/profile.hpp"

#include <liburing.h>
#include <sys/types.h>
#include <sys/utsname.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>

namespace sched_flow::io::uring {

namespace poll {
class batch_issuer;
}

struct baseline_pin {
  std::string_view kernel_release;
  std::string_view kernel_build;
};

struct ring_config {
  unsigned entries = 32;
  std::uint32_t commands = 128;
  phase_budgets budgets{};
  unsigned cq_entries{};
  fixed_config fixed{};
  unsigned direct_files{};
  linux_uring::polling_options polling{};
  bool allow_batch_issuer = false;
};

inline constexpr std::array mandatory_opcodes{
    IORING_OP_READ,         IORING_OP_WRITE,   IORING_OP_CLOSE,
    IORING_OP_FSYNC,        IORING_OP_SEND,    IORING_OP_RECV,
    IORING_OP_CONNECT,      IORING_OP_ACCEPT,  IORING_OP_POLL_ADD,
    IORING_OP_ASYNC_CANCEL, IORING_OP_SENDMSG, IORING_OP_RECVMSG,
    IORING_OP_SHUTDOWN};

struct ring_manifest {
  utsname kernel;
  int liburing_major;
  int liburing_minor;
  unsigned setup_flags; // Effective flags returned by liburing setup.
  unsigned features;
  std::array<bool, mandatory_opcodes.size()> supported;
  bool development;
  bool zero_copy_send;
  fixed_config fixed;
  bool bundles;
  bool cloned_buffers;
  bool block_discard;
  unsigned storage_setup_flags;
  unsigned storage_features;
  linux_uring::polling_capabilities polling;
};

enum class startup_stage : std::uint8_t {
  configuration,
  kernel_identity,
  baseline_provisioning,
  liburing_identity,
  notifier,
  setup,
  features,
  opcode_probe,
  missing_opcode,
  fixed_registration,
  direct_accept,
  device_provisioning,
  enable,
  wake_poll,
  polling_profile,
  minimum_wait,
  io_workers
};

struct startup_error {
  startup_stage stage;
  int native_error = 0; // Positive errno, if a native call failed.
  int opcode = -1;      // Missing mandatory opcode, if applicable.
};

// Internal phase hooks. Each invocation may service one bounded unit. External
// wake sources publish through their reserved lanes before calling notify().
class owner_work {
public:
  virtual ~owner_work() = default;
  virtual bool service_one(phase current) noexcept = 0;
  virtual bool pending() noexcept = 0;
  virtual std::optional<clock::time_point> deadline() noexcept = 0;
};

// A second service family on the same ring. Its IDs occupy the namespace
// between wake IDs and native_service IDs.
inline constexpr std::uint64_t client_id_bit = native_id_bit >> 1U;
struct client_event {
  std::uint64_t identity;
  unsigned flags;
  int result;
};

class ring_client : public owner_work {
public:
  virtual void complete(client_event event) noexcept = 0;
  virtual bool quiescent() const noexcept = 0;
  virtual std::uint64_t completion_burst() const noexcept = 0;
  virtual unsigned send_notification_capacity() const noexcept { return 0; }
};

enum class turn_result : std::uint8_t { active, wake, deadline, interrupted };
enum class close_result : std::uint8_t {
  commands_pending,
  service_pending,
  publishers_pending,
  native_pending,
  closed
};

// The constructing thread owns startup, turns and teardown. Only post/notify
// are remote entry points; their caller retains the ring_owner object itself.
class ring_owner : public native_port {
public:
  explicit ring_owner(ring_config config) noexcept;
  ~ring_owner();

  ring_owner(const ring_owner &) = delete;
  ring_owner &operator=(const ring_owner &) = delete;

  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start(bool probe_bundles = false) noexcept;
  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start(baseline_pin pin, bool probe_bundles = false) noexcept;
  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start_cloned(ring_owner &source) noexcept;
  // The trusted caller grants a command and range on this exclusively opened
  // target. The owner retains its own reference to the same open description.
  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start_device(std::optional<baseline_pin> pin, exclusive_block_target const &,
               device_authorization grant) noexcept;
  [[nodiscard]] std::error_code submit_device(device_request const &) noexcept;
  [[nodiscard]] std::optional<device_result> poll_device() noexcept;
  [[nodiscard]] std::uint64_t device_active_bytes() const noexcept;
  [[nodiscard]] std::expected<unsigned, std::error_code>
  clone_source_count() const noexcept;

  // Explicit local probe; never qualifies a host for the pinned baseline.
  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start_development_probe(bool enable_zero_copy_send = false,
                          bool enable_bundles = false) noexcept;
  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start_polling_probe(std::optional<baseline_pin> pin = {}) noexcept;
  [[nodiscard]] registration_table &fixed() noexcept { return registrations_; }
  [[nodiscard]] bool zero_copy_send_enabled() const noexcept;
  [[nodiscard]] bool direct_accept_enabled() const noexcept;
  [[nodiscard]] bool direct_accept_configured() const noexcept {
    return config_.direct_files != 0;
  }
  [[nodiscard]] bool bundles_enabled() const noexcept;
  [[nodiscard]] unsigned send_bundle_capacity() const noexcept;

  // False leaves the command with its producer. True transfers the record
  // even when adoption races the notification tail.
  [[nodiscard]] bool post(command &record) noexcept override;
  // False means no guard could be acquired. A caller that cannot lose a
  // notification must use the declared offline/teardown path after refusal.
  [[nodiscard]] bool notify() noexcept;

  [[nodiscard]] turn_result run_one(owner_work &work,
                                    bool *did_work = nullptr) noexcept;
  [[nodiscard]] std::uint64_t wake_events() const noexcept;

  // Owner-only binding before startup and unbinding after quiescence.
  void bind_client(ring_client *) noexcept;
  [[nodiscard]] bool client_accepting() const noexcept;
  [[nodiscard]] std::optional<std::uint64_t>
  commit_client(io_uring_sqe const &, bool management) noexcept;
  [[nodiscard]] bool client_published(std::uint64_t ticket) const noexcept;

  // Owner-only provided-buffer registrations for the socket client.
  static constexpr std::size_t provided_groups = 8;
  [[nodiscard]] auto open_buffer_group(std::uint16_t group, unsigned flags = 0,
                                       unsigned entries = 1) noexcept
      -> std::expected<io_uring_buf_ring *, int>;
  void close_buffer_group(std::uint16_t group) noexcept;
  static constexpr std::uint16_t send_bundle_group = provided_groups;
  [[nodiscard]] std::uint16_t buffer_group_head(std::uint16_t group) noexcept;

  void seal_commands() noexcept;
  // After external lanes quiesce, call until closed. Drive run_one() only
  // for commands_pending or service_pending; for other pending results retry
  // try_close(). The caller must initiate cleanup for attached resources.
  [[nodiscard]] close_result try_close() noexcept;

private:
  friend class block_discard_provider;
  [[nodiscard]] std::expected<ring_manifest, startup_error>
  start_impl(std::optional<baseline_pin> pin, bool enable_zero_copy_send,
             bool enable_bundles, ring_owner *source = nullptr,
             bool development = false,
             exclusive_block_target const *device = nullptr,
             device_authorization grant = {}) noexcept;
  [[nodiscard]] std::expected<void, startup_error>
  start_storage(ring_manifest &) noexcept;
  [[nodiscard]] int probe_sqpoll_wake() noexcept;
  void check_owner() const noexcept;
  void release_native() noexcept;
  void signal(bool control = true) noexcept;
  static void batch_progress(void *owner) noexcept;
  void drain_notifier() noexcept;
  [[nodiscard]] bool prepare_poll() noexcept;
  void wake() noexcept override;
  std::optional<std::uint64_t> commit(io_uring_sqe const &sqe,
                                      bool management) noexcept override;
  std::optional<std::uint64_t> commit_sqe(io_uring_sqe const &sqe,
                                          bool management) noexcept;
  bool published(std::uint64_t ticket) const noexcept override;
  bool can_cancel(std::uint64_t ticket) const noexcept override;
  void bind(native_service *) noexcept override;
  registration_table *registrations() noexcept override {
    return &registrations_;
  }
  void check_loss(io_uring const &) const noexcept;
  void submit(io_uring &, submission_progress &) noexcept;
  [[nodiscard]] bool progress() noexcept;
  [[nodiscard]] bool consume_one() noexcept;
  [[nodiscard]] bool consume_one(io_uring &, bool storage) noexcept;

  const ring_config config_;
  const std::thread::id owner_;
  mailbox commands_;
  publication_gate publishers_{publication_gate::max_capacity};
  park_notification notified_;
  std::atomic<bool> batch_owner_armed_{false};
  std::atomic<bool> online_{false};
  io_uring ring_{};
  registration_table registrations_{ring_, config_.fixed, config_.direct_files};
  block_discard_provider discard_provider_{*this};
  std::optional<device_commands> device_;
  struct buffer_group {
    io_uring_buf_ring *ring{};
    unsigned entries{};
  };
  std::array<buffer_group, provided_groups + 1> buffer_groups_{};
  io_uring storage_{};
  int notifier_ = -1;
  bool ring_live_ = false;
  bool storage_live_ = false;
  bool prefer_storage_ = false;
  bool started_ = false;
  pid_t started_process_{};
  bool commands_sealed_ = false;
  bool closed_ = false;
  bool in_turn_ = false;
  bool poll_live_ = false;
  bool cancel_live_ = false;
  bool retiring_ = false;
  std::uint64_t poll_id_ = 1;
  std::uint64_t wake_events_ = 0;
  submission_progress submissions_;
  submission_progress storage_submissions_;
  unsigned storage_outstanding_ = 0;
  std::unique_ptr<poll::batch_issuer> batch_;
  native_service *service_{};
  ring_client *client_{};
  bool client_first_{};
  bool zero_copy_send_{};
  unsigned send_bundle_capacity_{};
};

} // namespace sched_flow::io::uring

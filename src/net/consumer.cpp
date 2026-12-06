#include <sched-flow/linux_uring/net.hpp>

#include "callback_retirement.hpp"
#include "streams/streams.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <limits>
#include <thread>

namespace sched_flow::net {
namespace native = linux_native;
namespace ring = io::uring;

namespace detail {
namespace {
struct recorded_stop_token;

// Keep receiver-specific callback storage in the connected operation. The
// shared retirement service owns this small registration until deregistration
// is acknowledged, off the I/O owner.
class registered_stop {
public:
  registered_stop(recorded_stop_token const &,
                  control::stop_notification) noexcept;
  ~registered_stop() { destroy_(callback_); }
  registered_stop(registered_stop const &) = delete;
  auto operator=(registered_stop const &) -> registered_stop & = delete;

private:
  void *callback_;
  void (*destroy_)(void *) noexcept;
};

struct recorded_stop_token {
  template <class> using callback_type = registered_stop;
  detail::stop_binding binding;
  std::atomic<bool> const *requested;

  [[nodiscard]] bool stop_requested() const noexcept {
    return requested->load(std::memory_order_acquire);
  }
  [[nodiscard]] bool stop_possible() const noexcept {
    return binding.construct != nullptr;
  }
  bool operator==(recorded_stop_token const &other) const noexcept {
    return requested == other.requested;
  }
};

registered_stop::registered_stop(
    recorded_stop_token const &token,
    control::stop_notification notification) noexcept
    : callback_(token.binding.construct(
          token.binding.context, {notification.signal, notification.context})),
      destroy_(token.binding.destroy) {}

using retirement_service =
    control::callback_retirement_service<sizeof(registered_stop),
                                         alignof(registered_stop)>;

constexpr native::socket_limits limits{};

constexpr auto socket_cq_entries(receive_profile profile, bool bundles) noexcept
    -> unsigned {
  if (bundles)
    return std::bit_ceil(ring::send_bundle_segments - 1 +
                         2U * limits.native_requests + 2U);

  if (profile == receive_profile::one_shot)
    return 0;

  const auto groups = static_cast<unsigned>(ring::ring_owner::provided_groups);
  const auto burst = profile == receive_profile::incremental_multishot
                         ? groups * ring::receive::incremental_bytes
                         : groups;
  // Target finals, cancel acknowledgements and wake traffic are additional.
  return std::bit_ceil(burst + 2U * limits.native_requests + 2U);
}

auto new_limits() noexcept -> native::socket_limits {
  static std::atomic<std::uint64_t> last{};

  auto generation = last.load(std::memory_order_relaxed);
  for (;;) {
    if (generation == std::numeric_limits<std::uint64_t>::max())
      ring::control_failure("socket context generation exhausted");
    if (last.compare_exchange_weak(generation, generation + 1,
                                   std::memory_order_relaxed)) {
      auto configured = limits;

      configured.context_generation = generation + 1;

      return configured;
    }
  }
}
} // namespace

class provider_context : public ring::owner_work {
public:
  provider_context(receive_profile profile, bool direct_accept, bool bundles)
      : owner{ring::ring_config{
            .budgets = {},
            .cq_entries = socket_cq_entries(profile, bundles),
            .fixed = {.files = direct_accept ? ring::direct_accept::slots : 0U},
            .direct_files = direct_accept ? ring::direct_accept::slots : 0U}} {
    link->owner.store(this, std::memory_order_release);
  }

  ~provider_context() override {
    link->owner.store(nullptr, std::memory_order_release);
  }

  bool service_one(ring::phase phase) noexcept override {
    if (phase == ring::phase::delivery) {
      for (auto &delivery : deliveries) {
        if (!delivery)
          continue;

        if (auto final = delivery->try_take_finalizer()) {
          delivery = nullptr;

          std::move(*final).deliver();

          return true;
        }
      }
    }

    return streams.service_one(phase);
  }

  // Retirement acknowledgements notify the ring independently of the
  // operation. The configured delivery budget covers all reserved slots.
  bool pending() noexcept override { return streams.pending(); }
  auto deadline() noexcept -> native::deadline override {
    const auto next = streams.deadline();
    return next ? std::min(latest_wake, *next) : latest_wake;
  }
  [[nodiscard]] bool has_waiters() const noexcept {
    return streams.has_waiters() ||
           std::ranges::any_of(deliveries, [](auto *slot) { return slot; });
  }
  [[nodiscard]] bool on_owner() const noexcept {
    return owner_thread == std::this_thread::get_id();
  }

  const std::shared_ptr<provider_link> link = std::make_shared<provider_link>();
  const std::thread::id owner_thread = std::this_thread::get_id();
  ring::ring_owner owner;
  native::socket_service sockets{owner, new_limits()};
  stream_service streams{owner, sockets};
  retirement_service retirement{limits.operations};
  std::array<control::operation_control *, limits.operations> deliveries{};
  ring::clock::time_point latest_wake{};
  bool started{};
  bool closed{};
  bool driving{};
  bool native_retiring{};
};

namespace {
auto setup_failure(ring::startup_error failure) noexcept -> std::error_code {
  if (failure.native_error)
    return {failure.native_error, std::generic_category()};

  return std::make_error_code(std::errc::not_supported);
}

auto native_family(address_family family) noexcept -> native::address_family {
  return static_cast<native::address_family>(family);
}
auto operation_type(socket_action action) noexcept -> io::operation_kind {
  using enum socket_action;

  switch (action) {
  case make_tcp:
  case make_udp:
    return io::operation_kind::open;
  case listen:
  case bind:
  case local_endpoint:
    return io::operation_kind::provider_management;
  case connect:
    return io::operation_kind::connect;
  case accept:
  case accept_direct:
  case open_accept_stream:
  case next_accept:
    return io::operation_kind::accept;
  case receive_some:
  case receive_exactly:
  case open_receive_stream:
  case next_receive:
    return io::operation_kind::receive;
  case send_some:
  case send_all:
  case send_owned:
  case send_bundle:
    return io::operation_kind::send;
  case receive_from:
    return io::operation_kind::receive_datagram;
  case send_to:
    return io::operation_kind::send_datagram;
  case shutdown_send:
    return io::operation_kind::shutdown_send;
  case close:
    return io::operation_kind::close;
  }

  std::terminate();
}

auto prepare(socket_request request) -> native::operation {
  auto const &socket = request.control->socket;

  auto const deadline = request.options.deadline;
  const auto prefer_zero_copy = request.options.prefer_zero_copy_send;

  using enum socket_action;

  switch (request.action) {
  case make_tcp:
    return native::make_tcp_socket(native_family(request.family), deadline);
  case make_udp:
    return native::make_udp_socket(native_family(request.family), deadline);
  case listen:
    return native::listen(request.peer, request.backlog, deadline);
  case bind:
    return native::bind(socket, request.peer, deadline);
  case local_endpoint:
    return native::local_endpoint(socket, deadline);
  case connect:
    return native::connect(socket, request.peer, deadline);
  case accept:
    return native::accept(socket, deadline);
  case accept_direct:
    return native::accept_direct(socket, deadline);
  case receive_some:
    return native::receive_some(socket, request.output, deadline);
  case receive_exactly:
    return native::receive_exactly(socket, request.output, deadline);
  case send_some:
    return native::send_some(socket, request.input, deadline, prefer_zero_copy);
  case send_all:
    return native::send_all(socket, request.input, deadline, prefer_zero_copy);
  case send_owned:
    return native::send_owned(socket, std::move(request.lease), deadline,
                              prefer_zero_copy);
  case send_bundle:
    return native::send_bundle(
        socket, std::span{request.bundle}.first(request.bundle_size), deadline,
        prefer_zero_copy);
  case receive_from:
    return native::receive_from(socket, request.output, deadline);
  case send_to:
    return native::send_to(socket, request.input, request.peer, deadline);
  case shutdown_send:
    return native::shutdown_send(socket, deadline);
  case close:
  case open_receive_stream:
  case open_accept_stream:
  case next_receive:
  case next_accept:
    std::terminate();
  }

  std::terminate();
}
} // namespace

struct socket_storage::state {
  state(socket_request request, stop_binding stop, completion done,
        void *target)
      : resource(request.stream ? request.stream->source : request.control),
        stream(std::move(request.stream)), action(request.action),
        binding(stop), complete(done), target(target),
        stream_consumer{requested, request.options.deadline, stream_done,
                        this} {
    if (action == socket_action::close) {
      const native::socket_handle empty;
      closing.emplace(resource ? resource->socket : empty, native_done, this);

      return;
    }

    if (!resource)
      return;
    if (action == socket_action::open_receive_stream ||
        action == socket_action::open_accept_stream) {
      stream = std::make_shared<stream_state>(
          resource, action == socket_action::open_accept_stream);

      return;
    }
    if (action == socket_action::next_receive ||
        action == socket_action::next_accept) {
      if (action == socket_action::next_accept)
        accept_credit_record.emplace(
            accept_credit{{},
                          std::make_shared<socket_control>(
                              socket_control{resource->link, {}})});

      return;
    }
    if (action == socket_action::accept)
      accepted =
          std::make_shared<socket_control>(socket_control{resource->link, {}});
    if (action == socket_action::accept_direct) {
      for (auto &credit : direct_sockets)
        credit = std::make_shared<socket_control>(
            socket_control{resource->link, {}});
    }

    operation.emplace(prepare(std::move(request)));
  }

  void start() noexcept {
    if (closing) {
      if (stream) {
        stream->close_requested.store(true, std::memory_order_release);
        // A failed stream can have a cached socket close but still own
        // queued results. Wake the owner even when close finishes inline.
        if (auto *context =
                resource->link->owner.load(std::memory_order_acquire))
          static_cast<void>(context->owner.notify());
      }

      closing->start();

      return;
    }

    if (!resource) {
      finish(error(std::errc::bad_file_descriptor));
      return;
    }

    auto *context = resource->link->owner.load(std::memory_order_acquire);
    if (!context) {
      finish(error(std::errc::operation_canceled, io::stop_reason::shutdown));
      return;
    }

    owner = context;
    if (context->on_owner()) {
      if (context->closed || context->native_retiring)
        finish(error(std::errc::operation_canceled, io::stop_reason::shutdown));
      else
        on_adopt();

      return;
    }
    if (!context->owner.post(command))
      finish(error(std::errc::resource_unavailable_try_again));
  }

  static void adopt(void *record) noexcept {
    auto &self = *static_cast<state *>(record);

    self.on_adopt();
  }

  void on_adopt() noexcept {
    if (binding.construct) {
      auto &deliveries = owner->deliveries;

      auto free = std::ranges::find(deliveries, nullptr);

      auto claim = owner->retirement.try_reserve();
      if (free == deliveries.end() || !claim) {
        finish(error(std::errc::no_buffer_space));
        return;
      }

      retirement.emplace(std::move(*claim));
      progress.emplace(
          control::operation_control::notification{&owner->owner, wake},
          control::operation_control::completion{this, retired});
      *free = &*progress;

      retirement->register_callback(recorded_stop_token{binding, &requested},
                                    {this, notify_stop});
      if (requested.load(std::memory_order_acquire)) {
        finish(stopped{});
        return;
      }
    }

    using enum socket_action;

    if (action == open_receive_stream || action == open_accept_stream) {
      if (stream_consumer.deadline &&
          *stream_consumer.deadline <= ring::clock::now()) {
        finish(error(std::errc::timed_out, io::stop_reason::deadline));
        return;
      }

      finish(owner->streams.open(stream));

      return;
    }
    if (action == next_receive || action == next_accept) {
      auto ready = owner->streams.attach(*stream, stream_consumer,
                                         std::move(accept_credit_record));
      if (ready)
        finish(std::move(*ready));

      return;
    }

    if (!operation)
      std::terminate();

    const auto posted =
        owner->sockets.post(std::move(*operation), native_done, this,
                            binding.construct ? &requested : nullptr);
    operation.reset();

    if (!posted)
      finish(posted.error());
  }

  static void notify_stop(void *record) noexcept {
    auto &self = *static_cast<state *>(record);

    self.requested.store(true, std::memory_order_release);
    static_cast<void>(self.owner->owner.notify());
  }

  static void wake(void *context, control::progress) noexcept {
    static_cast<void>(static_cast<ring::ring_owner *>(context)->notify());
  }

  static void native_done(void *record, native::outcome value) noexcept {
    auto &self = *static_cast<state *>(record);

    if (auto *accepted = std::get_if<native::accepted_socket>(&value)) {
      self.accepted->socket = std::move(accepted->socket);
      self.finish(accepted_socket{
          socket_access::handle(std::move(self.accepted)), accepted->peer});
    } else if (auto *direct =
                   std::get_if<native::direct_accept_result>(&value)) {
      direct_accept_result result{.size = direct->size,
                                  .tail_error = direct->tail_error};

      static_assert(result.sockets.size() == ring::direct_accept::slots);

      for (unsigned i = 0; i != direct->size; ++i) {
        self.direct_sockets[i]->socket = std::move(direct->sockets[i]);
        result.sockets[i].socket =
            socket_access::handle(std::move(self.direct_sockets[i]));
      }

      self.finish(std::move(result));
    } else if (auto *socket = std::get_if<native::socket_handle>(&value)) {
      self.resource->socket = std::move(*socket);
      self.finish(socket_access::handle(self.resource));
    } else if (auto *local = std::get_if<endpoint>(&value)) {
      self.finish(*local);
    } else if (auto *result = std::get_if<io::transfer_result>(&value)) {
      self.finish(*result);
    } else if (auto *bundle = std::get_if<native::bundle_send_result>(&value)) {
      self.finish(send_bundle_result{bundle->bytes, std::move(bundle->unsent),
                                     bundle->unsent_count});
    } else if (auto *datagram = std::get_if<datagram_result>(&value)) {
      self.finish(*datagram);
    } else if (auto *error = std::get_if<io::io_error>(&value)) {
      self.finish(*error);
    } else if (std::holds_alternative<native::stopped>(value)) {
      self.finish(stopped{});
    } else if (std::holds_alternative<std::monostate>(value)) {
      self.finish(std::monostate{});
    } else {
      std::terminate();
    }
  }

  static void stream_done(void *record, socket_outcome result) noexcept {
    static_cast<state *>(record)->finish(std::move(result));
  }

  void finish(socket_outcome result) noexcept {
    operation.reset();
    resource.reset();
    stream.reset();
    accept_credit_record.reset();
    accepted.reset();

    direct_sockets = {};

    if (!progress) {
      complete(target, std::move(result));
      return;
    }

    terminal.emplace(std::move(result));
    progress->seal();

    auto drain = progress->try_take_drain();
    if (!drain || !retirement)
      std::terminate();

    std::move(*retirement).retire(std::move(*drain));
  }

  static void retired(void *record) noexcept {
    auto &self = *static_cast<state *>(record);

    if (!self.terminal)
      std::terminate();

    auto result = std::move(*self.terminal);
    self.complete(self.target, std::move(result));
  }

  [[nodiscard]] auto error(std::errc condition,
                           io::stop_reason stop = {}) const noexcept
      -> io::io_error {
    return {std::make_error_code(condition),
            operation_type(action),
            {},
            0,
            io::effect_state::none,
            stop};
  }

  std::shared_ptr<socket_control> resource;
  std::shared_ptr<stream_state> stream;
  const socket_action action;
  const stop_binding binding;
  completion complete;
  void *target;
  std::shared_ptr<socket_control> accepted;
  std::array<std::shared_ptr<socket_control>, ring::direct_accept::slots>
      direct_sockets;
  std::optional<native::operation> operation;
  std::optional<native::close_waiter> closing;
  provider_context *owner{};
  std::atomic<bool> requested{};
  stream_waiter stream_consumer;
  std::optional<accept_credit> accept_credit_record;
  ring::command command{adopt, this};
  std::optional<control::operation_control> progress;
  std::optional<retirement_service::reservation> retirement;
  std::optional<socket_outcome> terminal;
};

socket_storage::socket_storage(socket_request request, stop_binding stop,
                               completion done, void *target)
    : state_(std::make_unique<state>(std::move(request), stop, done, target)) {}
socket_storage::~socket_storage() = default;
void socket_storage::start() noexcept { state_->start(); }
} // namespace detail

struct linux_uring_context::state : detail::provider_context {
  using provider_context::provider_context;
};

linux_uring_context::linux_uring_context(receive_profile profile,
                                         bool direct_accept, bool bundles)
    : state_(std::make_unique<state>(profile, direct_accept, bundles)) {}

linux_uring_context::~linux_uring_context() {
  if (!state_->started || state_->closed)
    return;
  // Idle contexts can finish retiring the wake request on destruction.
  // Outstanding operations require explicit draining by the owner.
  if (!state_->on_owner() || state_->driving || state_->has_waiters())
    std::terminate();

  state_->owner.seal_commands();

  state_->sockets.request_shutdown();
  for (;;) {
    if (!state_->streams.seal_returns())
      continue;
    switch (state_->owner.try_close()) {
    case ring::close_result::closed:
      state_->streams.retire_buffers();

      return;
    case ring::close_result::native_pending:
    case ring::close_result::publishers_pending:
      break;
    case ring::close_result::commands_pending:
      std::terminate();
    case ring::close_result::service_pending:
      if (!state_->streams.has_streams() ||
          state_->sockets.has_public_operations())
        std::terminate();

      state_->latest_wake = clock::now();
      static_cast<void>(state_->owner.run_one(*state_));

      break;
    }
  }
}

auto linux_uring_context::start_with_capabilities()
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_configured({}, {}, false, false, false);
}

auto linux_uring_context::start(std::string_view kernel_release,
                                std::string_view kernel_build)
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_configured(kernel_release, kernel_build, false, false, true);
}

auto linux_uring_context::start_direct_accept_with_capabilities()
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_configured({}, {}, true, false, false);
}

auto linux_uring_context::start_direct_accept(std::string_view kernel_release,
                                              std::string_view kernel_build)
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_configured(kernel_release, kernel_build, true, false, true);
}

auto linux_uring_context::start_bundle()
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_configured({}, {}, false, true, false);
}

auto linux_uring_context::start_bundle_qualification_probe(
    std::string_view kernel_release, std::string_view kernel_build)
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_configured(kernel_release, kernel_build, false, true, true);
}

auto linux_uring_context::start_configured(std::string_view kernel_release,
                                           std::string_view kernel_build,
                                           bool direct_accept, bool bundles,
                                           bool pinned)
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  std::unique_ptr<linux_uring_context> context{new linux_uring_context{
      receive_profile::one_shot, direct_accept, bundles}};
  auto &owner = context->state_->owner;

  auto started = pinned ? owner.start({kernel_release, kernel_build}, bundles)
                        : owner.start(bundles);
  if (!started)
    return std::unexpected(detail::setup_failure(started.error()));

  context->state_->started = true;

  if (bundles && !started->bundles)
    return std::unexpected(std::make_error_code(std::errc::not_supported));

  if (auto streams = context->state_->streams.start(); !streams)
    return std::unexpected(
        std::error_code{streams.error(), std::generic_category()});

  return context;
}

auto linux_uring_context::start_development_probe()
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_development(false);
}

auto linux_uring_context::start_development_zero_copy_probe()
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_development(true);
}

bool linux_uring_context::zero_copy_send_enabled() const noexcept {
  return state_->owner.zero_copy_send_enabled();
}

auto linux_uring_context::start_development_receive_probe(
    receive_profile profile)
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_development(false, profile);
}

auto linux_uring_context::receive_stream_profile() const noexcept
    -> receive_profile {
  if (!state_->on_owner())
    std::terminate();

  return state_->streams.profile();
}
auto linux_uring_context::start_development_bundle_probe()
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  return start_development(false, receive_profile::one_shot, true);
}

bool linux_uring_context::bundles_enabled() const noexcept {
  return state_->owner.bundles_enabled();
}

auto linux_uring_context::start_development(bool enable_zero_copy_send,
                                            receive_profile profile,
                                            bool enable_bundles)
    -> std::expected<std::unique_ptr<linux_uring_context>, std::error_code> {
  using result =
      std::expected<std::unique_ptr<linux_uring_context>, std::error_code>;

  const bool incremental = profile == receive_profile::incremental_multishot;
  if ((!incremental && profile != receive_profile::multishot) ||
      !ring::receive::probe(incremental))
    profile = receive_profile::one_shot;

  const auto start = [&](receive_profile selected) -> result {
    std::unique_ptr<linux_uring_context> context{
        new linux_uring_context{selected}};

    auto started = context->state_->owner.start_development_probe(
        enable_zero_copy_send, enable_bundles);
    if (!started)
      return std::unexpected(detail::setup_failure(started.error()));

    context->state_->started = true;
    if (auto streams = context->state_->streams.start(selected); !streams)
      return std::unexpected(
          std::error_code{streams.error(), std::generic_category()});

    return context;
  };
  if (profile != receive_profile::one_shot) {
    if (auto selected = start(profile))
      return selected;
  }

  return start(receive_profile::one_shot);
}

void linux_uring_context::run_one(clock::time_point latest_wake) noexcept {
  if (!state_->on_owner() || state_->driving)
    std::terminate();
  if (state_->closed)
    return;
  if (state_->native_retiring) {
    static_cast<void>(try_close());
    return;
  }

  state_->driving = true;
  state_->latest_wake = latest_wake;
  static_cast<void>(state_->owner.run_one(*state_));
  state_->driving = false;
}

bool linux_uring_context::try_close() noexcept {
  if (!state_->on_owner() || state_->driving)
    std::terminate();
  if (state_->closed)
    return true;

  state_->owner.seal_commands();

  state_->sockets.request_shutdown();
  if (!state_->streams.seal_returns() || state_->has_waiters())
    return false;

  const auto status = state_->owner.try_close();
  state_->native_retiring = status == ring::close_result::native_pending;

  state_->closed = status == ring::close_result::closed;
  if (state_->closed)
    state_->streams.retire_buffers();

  return state_->closed;
}

namespace {
auto setup_sender(detail::provider_context &context,
                  detail::socket_request request) {
  request.control = std::make_shared<detail::socket_control>(
      detail::socket_control{context.link, {}});

  return detail::socket_access::sender_with<socket_handle>(std::move(request));
}
} // namespace

auto linux_uring_context::make_tcp_socket(address_family family,
                                          socket_options options)
    -> detail::socket_sender<socket_handle, true> {
  return setup_sender(*state_, {.action = detail::socket_action::make_tcp,
                                .family = family,
                                .options = options});
}

auto linux_uring_context::make_udp_socket(address_family family,
                                          socket_options options)
    -> detail::socket_sender<socket_handle, true> {
  return setup_sender(*state_, {.action = detail::socket_action::make_udp,
                                .family = family,
                                .options = options});
}

auto linux_uring_context::listen(endpoint local, int backlog,
                                 socket_options options)
    -> detail::socket_sender<socket_handle, true> {
  return setup_sender(*state_, {.action = detail::socket_action::listen,
                                .peer = local,
                                .backlog = backlog,
                                .options = options});
}

auto linux_uring_context::bind(socket_handle const &socket, endpoint local,
                               socket_options options) noexcept
    -> detail::socket_sender<void, true> {
  auto resource = detail::socket_access::control(socket);
  if (resource && resource->link != state_->link)
    resource.reset();

  return detail::socket_access::sender_with<void>(
      {.control = std::move(resource),
       .action = detail::socket_action::bind,
       .peer = local,
       .options = options});
}

auto linux_uring_context::local_endpoint(socket_handle const &socket,
                                         socket_options options) noexcept
    -> detail::socket_sender<endpoint, true> {
  auto resource = detail::socket_access::control(socket);
  if (resource && resource->link != state_->link)
    resource.reset();

  return detail::socket_access::sender_with<endpoint>(
      {.control = std::move(resource),
       .action = detail::socket_action::local_endpoint,
       .options = options});
}

auto connect(socket_handle const &socket, endpoint peer,
             socket_options options) noexcept -> detail::socket_sender<void> {
  return detail::socket_access::sender_for<void>(
      socket, {.action = detail::socket_action::connect,
               .peer = peer,
               .options = options});
}

auto accept(socket_handle const &socket, socket_options options) noexcept
    -> detail::socket_sender<accepted_socket> {
  return detail::socket_access::sender_for<accepted_socket>(
      socket, {.action = detail::socket_action::accept, .options = options});
}

auto accept_direct(socket_handle const &socket, socket_options options) noexcept
    -> detail::socket_sender<direct_accept_result> {
  return detail::socket_access::sender_for<direct_accept_result>(
      socket,
      {.action = detail::socket_action::accept_direct, .options = options});
}

auto receive_some(socket_handle const &socket, io::mutable_buffer bytes,
                  socket_options options) noexcept
    -> detail::socket_sender<io::transfer_result> {
  return detail::socket_access::sender_for(
      socket, {.action = detail::socket_action::receive_some,
               .output = bytes,
               .options = options});
}

auto receive_exactly(socket_handle const &socket, io::mutable_buffer bytes,
                     socket_options options) noexcept
    -> detail::socket_sender<io::transfer_result> {
  return detail::socket_access::sender_for(
      socket, {.action = detail::socket_action::receive_exactly,
               .output = bytes,
               .options = options});
}

auto send_some(socket_handle const &socket, io::const_buffer bytes,
               socket_options options) noexcept
    -> detail::socket_sender<io::transfer_result> {
  return detail::socket_access::sender_for(
      socket, {.action = detail::socket_action::send_some,
               .input = bytes,
               .options = options});
}

auto send_all(socket_handle const &socket, io::const_buffer bytes,
              socket_options options) noexcept
    -> detail::socket_sender<io::transfer_result> {
  return detail::socket_access::sender_for(
      socket, {.action = detail::socket_action::send_all,
               .input = bytes,
               .options = options});
}

auto send_owned(socket_handle const &socket, memory::const_buffer_lease lease,
                socket_options options) noexcept
    -> detail::socket_sender<io::transfer_result> {
  return detail::socket_access::sender_for(
      socket, {.action = detail::socket_action::send_owned,
               .lease = std::move(lease),
               .options = options});
}

auto send_bundle(socket_handle const &socket,
                 std::span<memory::const_buffer_lease const> buffers,
                 socket_options options) noexcept
    -> detail::socket_sender<send_bundle_result> {
  detail::socket_request request{.action = detail::socket_action::send_bundle,
                                 .options = options};

  if (buffers.size() <= request.bundle.size()) {
    std::ranges::copy(buffers, request.bundle.begin());
    request.bundle_size = static_cast<unsigned>(buffers.size());
  }

  return detail::socket_access::sender_for<send_bundle_result>(
      socket, std::move(request));
}

auto receive_from(socket_handle const &socket, io::mutable_buffer bytes,
                  socket_options options) noexcept
    -> detail::socket_sender<datagram_result> {
  return detail::socket_access::sender_for<datagram_result>(
      socket, {.action = detail::socket_action::receive_from,
               .output = bytes,
               .options = options});
}

auto send_to(socket_handle const &socket, io::const_buffer bytes, endpoint peer,
             socket_options options) noexcept
    -> detail::socket_sender<io::transfer_result> {
  return detail::socket_access::sender_for(
      socket, {.action = detail::socket_action::send_to,
               .peer = peer,
               .input = bytes,
               .options = options});
}

auto shutdown_send(socket_handle const &socket, socket_options options) noexcept
    -> detail::socket_sender<void> {
  return detail::socket_access::sender_for<void>(
      socket,
      {.action = detail::socket_action::shutdown_send, .options = options});
}

auto close(socket_handle const &socket) noexcept
    -> detail::socket_sender<void, false> {
  return detail::socket_access::sender_for<void, false>(
      socket, {.action = detail::socket_action::close});
}

auto open_receive_stream(socket_handle const &socket,
                         socket_options options) noexcept
    -> detail::socket_sender<receive_stream> {
  return detail::socket_access::sender_for<receive_stream>(
      socket, {.action = detail::socket_action::open_receive_stream,
               .options = options});
}

auto open_accept_stream(socket_handle const &socket,
                        socket_options options) noexcept
    -> detail::socket_sender<accept_stream> {
  return detail::socket_access::sender_for<accept_stream>(
      socket, {.action = detail::socket_action::open_accept_stream,
               .options = options});
}

auto next(receive_stream const &stream, socket_options options) noexcept
    -> detail::socket_sender<std::optional<received_chunk>> {
  return detail::socket_access::sender_for_stream<
      std::optional<received_chunk>>(
      stream,
      {.action = detail::socket_action::next_receive, .options = options});
}

auto next(accept_stream const &stream, socket_options options) noexcept
    -> detail::socket_sender<std::optional<accepted_socket>> {
  return detail::socket_access::sender_for_stream<
      std::optional<accepted_socket>>(
      stream,
      {.action = detail::socket_action::next_accept, .options = options});
}

auto close(receive_stream const &stream) noexcept
    -> detail::socket_sender<void, false> {
  return detail::socket_access::sender_for_stream<void, false>(
      stream, {.action = detail::socket_action::close});
}

auto close(accept_stream const &stream) noexcept
    -> detail::socket_sender<void, false> {
  return detail::socket_access::sender_for_stream<void, false>(
      stream, {.action = detail::socket_action::close});
}

} // namespace sched_flow::net

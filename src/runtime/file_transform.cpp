#include "state.hpp"

#include <fcntl.h>

namespace sched_flow {
auto runtime_file::inspect(int descriptor) noexcept
    -> std::expected<runtime_file, io::io_error> {
  auto const profile = io::files::inspect_file(descriptor);
  if (!profile)
    return std::unexpected(profile.error());
  if (profile->direct)
    return std::unexpected(
        io::io_error{std::make_error_code(std::errc::operation_not_supported),
                     io::operation_kind::open,
                     {},
                     0,
                     io::effect_state::none});

  runtime_file result;

  result.fd_ = descriptor;
  result.max_request_ = profile->positional.max_request;
  result.access_ = profile->access;

  return result;
}

namespace runtime_detail {
namespace {
constexpr std::size_t read_node = 0;
constexpr std::size_t vector_node = 1;
constexpr std::size_t write_node = 2;
constexpr std::size_t cleanup_node = 3;
constexpr std::array edges{
    flow::edge{read_node, vector_node}, flow::edge{vector_node, write_node},
    flow::edge{write_node, cleanup_node, flow::dependency::after_terminal}};

auto stage_name(std::size_t node) noexcept -> file_transform_stage {
  return static_cast<file_transform_stage>(node);
}

bool valid_buffer(memory::lease const &buffer) noexcept {
  auto const address = reinterpret_cast<std::uintptr_t>(buffer.bytes().data());

  return !buffer.bytes().empty() &&
         buffer.bytes().size() % alignof(float) == 0 &&
         address % alignof(float) == 0 &&
         buffer.mode() == memory::access_mode::read_write;
}
} // namespace

pipeline::vector_work::vector_work(pipeline &pipeline,
                                   cpu::kernel_handle kernel,
                                   cpu::kernel_bindings bindings,
                                   cpu::dispatch_options options,
                                   std::atomic<unsigned> const &gate) noexcept
    : kernel_work{std::move(kernel), std::move(bindings), options,
                  +[](kernel_work const &item) noexcept {
                    auto const &vector = static_cast<vector_work const &>(item);

                    return vector.owner.cancel.observe(
                               vector.gate, vector.owner.external_stop) !=
                           io::stop_reason::none;
                  },
                  +[](kernel_work &item, bool stopped) noexcept {
                    auto &self = static_cast<vector_work &>(item).owner;

                    auto &runtime = self.runtime;
                    self.vector_result.store(stopped ? 2U : 1U,
                                             std::memory_order_release);

                    runtime.wake_io();
                  }},
      owner(pipeline), gate(gate) {}

auto state::accept(file_transform_request &request, inplace_stop_token token,
                   transform_done done, void *context,
                   offer_stamp offer) noexcept -> std::optional<runtime_error> {
  if (request.input.fd_ < 0 || request.output.fd_ < 0 ||
      request.input.fd_ == request.output.fd_ ||
      request.input.access_ == O_WRONLY || request.output.access_ == O_RDONLY ||
      !valid_buffer(request.read_buffer) ||
      !valid_buffer(request.output_buffer) ||
      request.read_buffer.bytes().size() !=
          request.output_buffer.bytes().size() ||
      !config.storage.input || !config.storage.output ||
      !config.storage.input->owns(request.read_buffer) ||
      !config.storage.output->owns(request.output_buffer))
    return runtime_error::invalid_request;

  bool empty = false;
  if (!managed_occupied.compare_exchange_strong(empty, true,
                                                std::memory_order_acquire))
    return runtime_error::capacity;

  auto association = ext::scope_detail::association::acquire(&scope);
  if (!association)
    std::terminate(); // The root publication guard precedes scope close.

  const auto size = request.read_buffer.bytes().size();

  using enum memory::access_mode;

  const std::array read_access{flow::access{0, 0, size, read_write}};
  const std::array vector_access{flow::access{0, 0, size, read_only},
                                 flow::access{1, 0, size, read_write}};
  const std::array write_access{flow::access{1, 0, size, read_only}};
  const std::array nodes{flow::node{routes[0], read_access},
                         flow::node{routes[1], vector_access},
                         flow::node{routes[0], write_access},
                         flow::node{routes[2], {}, flow::stage_kind::cleanup}};

  const std::array bindings{
      flow::binding{&request.read_buffer, request.read_buffer.identity()},
      flow::binding{&request.output_buffer, request.output_buffer.identity()}};

  auto accepted = roots.try_accept(work.slot, {nodes, edges, bindings, {}},
                                   work.graph_scratch);
  if (!accepted) {
    managed_occupied.store(false, std::memory_order_release);

    return accepted.error() == flow::flow_error::contended
               ? runtime_error::busy
               : runtime_error::invalid_request;
  }
  // The slot owns the only managed native record, callback and CPU handoff
  // slot, two close records, and two already charged leases. No other root
  // can consume any of these reservations.
  association.accept();
  work.association.emplace(std::move(association));

  work.accepted = *accepted;
  work.request = std::move(request);
  work.external_stop = token;
  work.done = done;
  work.context = context;

  work.observed.begin(observation, offer, *accepted, nodes, edges);
  work.ready.store(true, std::memory_order_release);

  return {};
}

void transform_sender::submit(runtime_reference const &ref,
                              file_transform_request &request,
                              inplace_stop_token token, transform_done done,
                              void *context) noexcept {
  auto &identity = *ref.control_;

  const auto offer = identity.offers_.offer();
  if (!identity.enter()) {
    identity.offers_.reject(offer, runtime_error::closed);

    done(context, runtime_error::closed);

    return;
  }

  auto &state = *identity.state_;

  const auto error = state.accept(request, token, done, context, offer);
  if (!error)
    state.wake_io();
  else
    identity.offers_.reject(offer, *error);

  identity.leave();

  if (error)
    done(context, *error);
}

bool state::flow_turn(unsigned mode) noexcept {
  if (!work.ready.load(std::memory_order_acquire))
    return false;

  if (!work.attached) {
    attach_file(work.request.input, work.files[0].emplace());
    attach_file(work.request.output, work.files[1].emplace());

    work.attached = true;

    return true;
  }

  const auto reason =
      work.cancel.observe(control.gate_, work.external_stop, mode);

  return advance_pipeline(reason);
}

bool state::advance_pipeline(io::stop_reason reason) noexcept {
  auto &item = work;

  const bool new_cancel =
      reason != io::stop_reason::none && !item.cancel.applied;
  if (new_cancel) {
    if (!roots.try_cancel(item.accepted))
      std::terminate();

    item.cancel.applied = true;

    if (item.transfer && !item.native_result) {
      active_provider().service.stop(*item.transfer, reason);

      if (!item.transfer_stop)
        std::terminate();

      item.transfer_stop->request_stop();
    }

    if (item.kernel)
      static_cast<void>(
          fabric.stop(static_cast<cpu::detail::kernel_work *>(&*item.kernel)));
  }

  if (item.transfer) {
    if (!item.native_result)
      return new_cancel;

    auto result = *item.native_result;
    item.native_result.reset();
    item.transfer.reset();
    item.transfer_stop.reset();

    auto outcome = flow::outcome::stopped;

    if (auto *value = std::get_if<io::transfer_result>(&result)) {
      (item.next == read_node ? item.read : item.written) = *value;
      outcome = flow::outcome::success;
    } else if (auto *error = std::get_if<io::io_error>(&result)) {
      item.failure.emplace(stage_name(item.next), *error);

      outcome = flow::outcome::failed;
    } else {
      item.failure.emplace(stage_name(item.next), reason);
    }

    item.active_stage().finish(outcome);
    item.observed.terminal(item.next, outcome, false,
                           std::get_if<io::io_error>(&result));
    item.stage.reset();
    ++item.next;

    return true;
  }

  if (item.kernel) {
    const auto result = item.vector_result.load(std::memory_order_acquire);
    if (!result)
      return new_cancel;

    item.kernel.reset();
    item.vector_result.store(0, std::memory_order_relaxed);

    const auto outcome =
        result == 1 ? flow::outcome::success : flow::outcome::stopped;

    item.active_stage().finish(outcome);
    if (outcome == flow::outcome::stopped) {
      // The acquire of vector_result also observes the CPU's cancel decision,
      // even when this I/O turn entered with an older shutdown snapshot.
      const auto stop = item.cancel.reason();
      item.observed.nodes[item.next].terminal_stop = stop;
      item.failure.emplace(file_transform_stage::vector, stop);
    }

    item.observed.terminal(item.next, outcome);
    item.stage.reset();
    ++item.next;

    return true;
  }

  if (item.next == cleanup_node && item.stage) {
    if (!item.file_at(0).closed || !item.file_at(1).closed)
      return new_cancel;

    finish_pipeline();

    return true;
  }

  if (!item.stage) {
    auto stage = roots.try_start(item.accepted, item.next);
    if (!stage) {
      if (stage.error() != flow::flow_error::skipped)
        std::terminate();

      if (!item.failure)
        item.failure.emplace(stage_name(item.next), reason);

      item.observed.nodes[item.next].terminal_stop = reason;
      item.observed.terminal(item.next, flow::outcome::stopped, true);
      ++item.next;

      return true;
    }

    item.stage.emplace(std::move(*stage));
  }

  if (item.next != cleanup_node && item.cancel.applied) {
    if (!item.failure)
      item.failure.emplace(stage_name(item.next), reason);

    item.stage->finish(flow::outcome::stopped);
    item.observed.nodes[item.next].terminal_stop = reason;
    item.observed.terminal(item.next, flow::outcome::stopped);
    item.stage.reset();
    ++item.next;

    return true;
  }

  switch (item.next) {
  case read_node:
    start_io(false);

    break;
  case vector_node:
    return start_vector();
  case write_node:
    start_io(true);

    break;
  case cleanup_node:
    item.observed.nodes[item.next].local_start();

    start_cleanup();

    break;
  default:
    std::terminate();
  }

  return true;
}

void state::start_io(bool write) noexcept {
  auto &item = work;

  auto done = +[](void *context, native::transfer_outcome outcome) noexcept {
    static_cast<pipeline *>(context)->native_result.emplace(outcome);
  };

  item.transfer_stop.emplace();
  const native::transfer_options options{
      .deadline = item.request.deadline,
      .stop_token = item.transfer_stop->get_token(),
      .exact = true,
      .observer = item.observed.nodes[item.next].file_observer()};

  if (write) {
    auto bytes = item.active_stage().bytes(0);
    if (!bytes)
      std::terminate();

    item.transfer.emplace(item.file_at(1).resource, *bytes,
                          item.request.output_offset, done, &item, options);
  } else {
    auto bytes = item.active_stage().writable_bytes(0);
    if (!bytes)
      std::terminate();

    item.transfer.emplace(item.file_at(0).resource, *bytes,
                          item.request.input_offset, done, &item, options);
  }

  if (active_provider().service.post(*item.transfer) !=
      native::start_result::accepted)
    std::terminate(); // The one transfer and callback record cannot be stolen.
}

bool state::start_vector() noexcept {
  auto &item = work;

  auto const input = memory::const_buffer_lease::slice(
      item.request.read_buffer, 0, item.request.read_buffer.bytes().size());
  if (!input || !affine)
    std::terminate();

  item.kernel.emplace(item, *affine,
                      cpu::kernel_bindings{*input, item.request.output_buffer},
                      item.request.affine, control.gate_);

  auto const result = cpu::detail::kernel_access::start(
      facade.vector_scheduler(), *item.kernel, &fabric,
      item.observed.nodes[item.next].cpu_observer());
  if (result == cpu::detail::kernel_publication::accepted)
    return true;

  item.kernel.reset();

  if (result != cpu::detail::kernel_publication::busy)
    std::terminate(); // Configuration and admission prevalidate this route.
  return false;
}

void state::start_cleanup() noexcept {
  for (std::size_t index = 0; index != work.files.size(); ++index) {
    auto &file = work.file_at(index);

    if (!file.operation)
      std::terminate();

    active_provider().service.start(*file.operation);
  }
}

void state::finish_pipeline() noexcept {
  auto &item = work;

  std::array<std::optional<io::io_error>, 2> cleanup_errors;

  for (std::size_t index = 0; index != item.files.size(); ++index) {
    auto error = retire_file(item.file_at(index));

    cleanup_errors[index] = error;
    if (error && !item.failure)
      item.failure.emplace(file_transform_stage::close, *error);

    item.files[index].reset();
  }

  item.active_stage().finish(flow::outcome::success);
  item.observed.nodes[cleanup_node].emit(runtime_transition::execution_ended);
  item.observed.terminal(cleanup_node, flow::outcome::success);
  item.stage.reset();

  if (!roots.try_retire(item.accepted))
    std::terminate();

  transform_outcome outcome;

  if (item.failure) {
    item.failure->read = item.read;
    item.failure->written = item.written;
    item.failure->cleanup_errors = cleanup_errors;
    outcome = *item.failure;
  } else {
    outcome = file_transform_result{item.read, item.written,
                                    std::move(item.request.output_buffer)};
  }

  item.request = {};
  item.failure.reset();
  item.attached = false;
  item.cancel.reset();
  item.read = {};
  item.written = {};
  item.next = 0;
  item.observed.memory_released();
  item.observed.deliver();

  last_io_obligation.store(runtime_io_shutdown_obligation::application_callback,
                           std::memory_order_release);

  item.done(item.context, std::move(outcome));

  last_io_obligation.store(runtime_io_shutdown_obligation::none,
                           std::memory_order_release);

  item.association.reset(); // Delivery and receiver tails precede scope join.
  item.ready.store(false, std::memory_order_relaxed);

  observation.complete();
  managed_occupied.store(false, std::memory_order_release);
}
} // namespace runtime_detail
} // namespace sched_flow

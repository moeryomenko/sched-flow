#include "state.hpp"

#include <algorithm>
#include <bit>
#include <fcntl.h>
#include <limits>

namespace sched_flow {
auto runtime::try_submit(flow::description const &plan,
                         std::span<runtime_stage const> stages,
                         std::span<runtime_file const> files,
                         runtime_flow_completion completion,
                         inplace_stop_token stop) noexcept
    -> std::expected<flow::flow_handle, flow::flow_error> {
  return submit_managed(plan, stages, files, completion, stop, nullptr);
}

auto runtime::try_submit_provider_task(flow::description const &plan,
                                       provider_task const &task,
                                       runtime_flow_completion completion,
                                       inplace_stop_token stop) noexcept
    -> std::expected<flow::flow_handle, flow::flow_error> {
  const runtime_stage binding{runtime_task_stage{}};

  return submit_managed(plan, std::span{&binding, 1}, {}, completion, stop,
                        &task);
}

auto runtime::submit_managed(flow::description const &plan,
                             std::span<runtime_stage const> stages,
                             std::span<runtime_file const> files,
                             runtime_flow_completion completion,
                             inplace_stop_token stop,
                             provider_task const *provider) noexcept
    -> std::expected<flow::flow_handle, flow::flow_error> {
  auto &identity = *ref_.control_;

  const auto offer = identity.offers_.offer();
  if (!identity.enter()) {
    identity.offers_.reject(offer, flow::flow_error::roots_sealed);
    return std::unexpected(flow::flow_error::roots_sealed);
  }

  auto &state = *identity.state_;

  auto result = state.accept_managed(plan, stages, files, completion, stop,
                                     offer, provider);
  if (result)
    state.wake_io();
  else
    identity.offers_.reject(offer, result.error());

  identity.leave();

  return result;
}

namespace runtime_detail {
namespace {
bool overlaps(std::span<std::byte const> bytes, void const *address,
              std::size_t extent) noexcept {
  if (bytes.empty())
    return false;

  auto const left = reinterpret_cast<std::uintptr_t>(bytes.data());

  auto const right = reinterpret_cast<std::uintptr_t>(address);

  return left <= right ? right - left < bytes.size() : left - right < extent;
}

bool valid_access(flow::node const &node, std::size_t index,
                  memory::access_mode mode) noexcept {
  return index < node.accesses.size() &&
         (mode == memory::access_mode::read_only ||
          node.accesses[index].mode == mode);
}

auto validate_file_order(void *context, flow::description const &plan,
                         std::span<std::uint8_t const> reachable) noexcept
    -> std::expected<void, flow::flow_error> {
  auto const stages = *static_cast<std::span<runtime_stage const> *>(context);

  const auto size = [&](auto i, auto const &file) {
    return plan.nodes[i].accesses[file.access].length;
  };

  constexpr auto max_offset =
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

  for (std::size_t i = 0; i != stages.size(); ++i) {
    auto const *file = std::get_if<runtime_file_stage>(&stages[i]);
    if (!file)
      continue;

    auto const begin = file->offset;

    auto const length = size(i, *file);
    if (begin > max_offset || length > max_offset - begin)
      return std::unexpected(flow::flow_error::invalid_range);

    for (std::size_t j = 0; j != i; ++j) {
      auto const *previous = std::get_if<runtime_file_stage>(&stages[j]);
      if (!previous || previous->file != file->file ||
          (previous->action == runtime_file_action::read_exactly &&
           file->action == runtime_file_action::read_exactly) ||
          reachable[i * stages.size() + j] || reachable[j * stages.size() + i])
        continue;
      if (begin < previous->offset + size(j, *previous) &&
          previous->offset < begin + length)
        return std::unexpected(flow::flow_error::conflicting_access);
    }
  }

  return {};
}
} // namespace

void managed_flow::execution::publish_cpu_result() noexcept {
  auto &runtime = graph->runtime;
  const auto bit = 1U << (this - graph->active.data());
  graph->cpu_done.fetch_or(bit, std::memory_order_release);
  // The I/O owner may now reuse this node's execution storage.
  runtime.wake_io();
}

managed_flow::vector_work::vector_work(execution &node,
                                       runtime_vector_stage const &binding,
                                       cpu::kernel_bindings buffers) noexcept
    : kernel_work{binding.kernel, std::move(buffers), binding.options,
                  +[](kernel_work const &work) noexcept {
                    auto &item = static_cast<vector_work const &>(work).owner;

                    return item.useful() &&
                           item.graph->observe_stop() != io::stop_reason::none;
                  },
                  +[](kernel_work &work, bool stopped) noexcept {
                    auto &item = static_cast<vector_work &>(work).owner;

                    item.cpu_outcome = stopped ? flow::outcome::stopped
                                               : flow::outcome::success;
                    item.publish_cpu_result();
                  }},
      owner(node) {}

auto state::accept_managed(flow::description const &plan,
                           std::span<runtime_stage const> stages,
                           std::span<runtime_file const> files,
                           runtime_flow_completion completion,
                           inplace_stop_token stop, offer_stamp offer,
                           provider_task const *provider) noexcept
    -> std::expected<flow::flow_handle, flow::flow_error> {
  using enum flow::flow_error;

  std::optional<provider_task> retained;

  if (provider) {
    if (plan.nodes.size() != 1 || !plan.edges.empty() ||
        !plan.bindings.empty() || !plan.future.empty() ||
        !plan.nodes.front().accesses.empty() ||
        plan.nodes.front().kind != flow::stage_kind::useful ||
        plan.nodes.front().target.resource != flow::domain::cpu)
      return std::unexpected(invalid_binding);

    auto pin = provider->retain();
    if (!pin) {
      if (pin.error() == provider_error::contended)
        return std::unexpected(contended);
      if (pin.error() == provider_error::capacity)
        return std::unexpected(capacity_exhausted);

      return std::unexpected(invalid_binding);
    }

    retained.emplace(std::move(*pin));
  }

  if (plan.nodes.size() != stages.size() || !completion.complete)
    return std::unexpected(invalid_description);
  if (stages.size() > managed_limits.nodes || files.size() > managed_files ||
      plan.bindings.size() > managed_limits.resources ||
      plan.future.size() > managed_limits.resources - plan.bindings.size())
    return std::unexpected(frontier_exhausted);
  for (std::size_t index = 0; index != files.size(); ++index) {
    auto const fd = files[index].fd_;
    if (fd < 0 || std::ranges::any_of(
                      files.first(index),
                      [fd](auto const &file) { return file.fd_ == fd; }))
      return std::unexpected(invalid_binding);
  }

  auto const vector = facade.vector_scheduler();
  for (std::size_t index = 0; index != stages.size(); ++index) {
    auto const &node = plan.nodes[index];
    auto const &binding = stages[index];

    using enum memory::access_mode;
    if (const auto *task = std::get_if<runtime_task_stage>(&binding)) {
      if ((!task->run && !retained) ||
          (node.target.resource != flow::domain::cpu &&
           node.target.resource != flow::domain::control))
        return std::unexpected(invalid_binding);
    } else if (const auto *kernel =
                   std::get_if<runtime_vector_stage>(&binding)) {
      if (node.target.resource != flow::domain::cpu ||
          !cpu::detail::kernel_access::belongs_to(vector, kernel->kernel) ||
          !valid_access(node, kernel->input, read_only) ||
          !valid_access(node, kernel->output, read_write) ||
          (kernel->starts && !valid_access(node, *kernel->starts, read_only)))
        return std::unexpected(invalid_binding);
    } else {
      const auto &file = std::get<runtime_file_stage>(binding);

      if (node.target.resource != flow::domain::io || file.file >= files.size())
        return std::unexpected(invalid_binding);

      const auto access = files[file.file].access_;
      if (file.action == runtime_file_action::read_exactly) {
        if (access == O_WRONLY || !valid_access(node, file.access, read_write))
          return std::unexpected(invalid_binding);
      } else if (file.action != runtime_file_action::write_all ||
                 access == O_RDONLY ||
                 !valid_access(node, file.access, read_only)) {
        return std::unexpected(invalid_binding);
      }
    }
  }

  // The graph must not alias execution/control storage, including the
  // independently retained identity. FLOW validates the remaining ranges.
  const auto disjoint = [this](std::span<std::byte const> bytes) {
    return !overlaps(bytes, this, sizeof(*this)) &&
           !overlaps(bytes, &control, sizeof(control));
  };
  for (auto const &bound : plan.bindings) {
    if (bound.lease && !disjoint(bound.lease->bytes()))
      return std::unexpected(invalid_storage);
  }

  for (auto const &request : plan.future) {
    if (!disjoint(request.backing) ||
        (request.unit && !disjoint(std::as_bytes(std::span{request.unit, 1}))))
      return std::unexpected(invalid_storage);
  }

  bool empty = false;
  if (!managed_occupied.compare_exchange_strong(empty, true,
                                                std::memory_order_acquire))
    return std::unexpected(frontier_exhausted);

  auto association = ext::scope_detail::association::acquire(&scope);
  if (!association)
    std::terminate(); // The root publication guard precedes scope close.

  auto &item = graph;

  auto accepted = roots.try_accept_with(item.slot, plan, item.scratch,
                                        validate_file_order, &stages);
  if (!accepted) {
    managed_occupied.store(false, std::memory_order_release);
    return accepted;
  }

  std::ranges::copy(stages, item.stages.begin());
  item.provider = std::move(retained);
  std::ranges::copy(files, item.descriptors.begin());
  item.dated_stages = 0;
  item.on_time_stages = 0;
  item.deadline_missed = false;
  item.successors.fill(0);
  item.dependencies.fill(0);
  item.ready_nodes = 0;
  item.terminal_nodes = 0;
  item.handled_failures = 0;

  for (auto const &edge : plan.edges) {
    item.successors[edge.predecessor] |= 1U << edge.successor;
    ++item.dependencies[edge.successor];

    if (edge.policy == flow::dependency::after_terminal) {
      const auto count = plan.nodes.size();
      for (std::size_t id = 0; id != count; ++id) {
        if (id == edge.predecessor ||
            item.scratch[id * count + edge.predecessor])
          item.handled_failures |= 1U << id;
      }
    }
  }

  for (std::size_t index = 0; index != stages.size(); ++index) {
    if (item.dependencies[index] == 0)
      item.ready_nodes |= 1U << index;

    item.kinds[index] = plan.nodes[index].kind;

    item.domains[index] = plan.nodes[index].target.resource;
    if (prefetch && item.kinds[index] == flow::stage_kind::useful) {
      const auto *file = std::get_if<runtime_file_stage>(&stages[index]);
      if (file && file->deadline)
        ++item.dated_stages;
    }
  }

  association.accept();
  item.association.emplace(std::move(association));
  item.accepted = *accepted;
  item.completion = completion;
  item.stop = stop;
  item.count = item.remaining = stages.size();
  item.file_count = files.size();
  item.future_count = plan.future.size();
  item.observed.begin(observation, offer, *accepted, plan.nodes,
                      std::span{item.edges}.first(plan.edges.size()));
  item.ready.store(true, std::memory_order_release);

  return accepted;
}

bool state::managed_turn(unsigned mode) noexcept {
  auto &item = graph;

  if (!item.ready.load(std::memory_order_acquire))
    return false;

  if (!item.attached) {
    for (std::size_t index = 0; index != item.file_count; ++index)
      attach_file(item.descriptors[index], item.files[index].emplace());

    item.attached = true;
  }

  if (item.finishing) {
    for (std::size_t i = 0; i != item.file_count; ++i) {
      if (!item.file_at(i).closed)
        return false;
    }

    finish_managed_flow();

    return true;
  }

  using enum io::stop_reason;

  const auto reason = item.observe_stop(mode);
  if (!item.cancel.applied && reason != none) {
    if (!roots.try_cancel(item.accepted))
      std::terminate();

    item.cancel.applied = true;

    if (item.file_active && item.file_active->useful() && !item.native_result) {
      active_provider().service.stop(*item.transfer, reason);

      if (!item.transfer_stop)
        std::terminate();

      item.transfer_stop->request_stop();
    }

    for (auto &node : item.active) {
      if (node.kernel && node.useful())
        static_cast<void>(fabric.stop(
            static_cast<cpu::detail::kernel_work *>(&*node.kernel)));
    }
  }

  if (item.native_result) {
    auto const result = *item.native_result;
    auto &node = *std::exchange(item.file_active, nullptr);
    item.native_result.reset();
    item.transfer.reset();
    item.transfer_stop.reset();

    if (auto *value = std::get_if<io::transfer_result>(&result))
      finish_managed_node(node, {flow::outcome::success, *value});
    else if (auto *error = std::get_if<io::io_error>(&result))
      finish_managed_node(node, {flow::outcome::failed, *error});
    else
      finish_managed_node(node, {flow::outcome::stopped});

    return true;
  }

  if (const auto done = item.cpu_done.load(std::memory_order_acquire)) {
    const auto index = static_cast<unsigned>(std::countr_zero(done));
    auto &node = item.active[index];
    // Read the reason after acquiring the CPU result. A runtime task can
    // independently report stopped and has its own explicit attribution.
    const auto stop = node.kernel ? item.cancel.reason() : node.task_stop;
    node.kernel.reset();

    item.cpu_done.fetch_and(~(1U << index), std::memory_order_relaxed);

    finish_managed_node(node, {node.cpu_outcome}, stop);

    return true;
  }

  if (!item.remaining) {
    item.finishing = true;

    for (std::size_t index = 0; index != item.file_count; ++index) {
      auto &file = item.file_at(index);

      if (!file.operation)
        std::terminate();

      active_provider().service.start(*file.operation);
    }

    return true;
  }

  unsigned cpu_active{};

  bool progressed{};

  for (auto &node : item.active) {
    if (!node.stage)
      continue;

    cpu_active += node.stage->target().resource == flow::domain::cpu;

    if (node.dispatched)
      continue;

    if (item.cancel.applied && node.useful()) {
      finish_managed_node(node, {flow::outcome::stopped});
      return true;
    }

    progressed |= dispatch_managed_node(node);

    if (!node.stage)
      return true;
  }

  for (auto candidates = item.ready_nodes; candidates != 0;
       candidates &= candidates - 1) {
    const auto id = static_cast<flow::node_id>(std::countr_zero(candidates));

    const bool native = item.domains[id] == flow::domain::io;
    const bool control = item.domains[id] == flow::domain::control;

    auto free = std::ranges::find_if(
        item.active, [](auto const &node) { return !node.stage; });
    if (!control && (free == item.active.end() ||
                     (native ? item.file_active != nullptr
                             : cpu_active == item.cpu_capacity)))
      continue;

    auto stage = roots.try_start(item.accepted, id);
    item.ready_nodes &= ~(1U << id);

    if (!stage) {
      if (stage.error() != flow::flow_error::skipped)
        std::terminate(); // Dependency counters and FLOW agree.

      const auto stop = item.kinds[id] == flow::stage_kind::useful
                            ? reason
                            : io::stop_reason::none;
      record_managed_terminal(id, {flow::outcome::stopped}, stop, true);

      return true;
    }

    managed_flow::execution synchronous;
    auto &node = control ? synchronous : *free;

    node.graph = &item;
    node.id = id;
    node.stage.emplace(std::move(*stage));

    if (control)
      return dispatch_managed_node(node);

    cpu_active += !native;

    static_cast<void>(dispatch_managed_node(node));

    if (!node.stage)
      return true;

    progressed = true;
  }

  return progressed;
}

void state::finish_managed_node(managed_flow::execution &node,
                                runtime_node_result result,
                                std::optional<io::stop_reason> stop) noexcept {
  auto &item = graph;

  auto &observed = item.observed.nodes[node.id];

  if (prefetch && observed.probe_timing &&
      result.outcome == flow::outcome::success &&
      item.observe_stop() == io::stop_reason::none) {
    auto const &timing = *observed.probe_timing;

    prefetch->record({timing.epoch, timing.published, timing.ended,
                      metrics_clock::now(), timing.service, timing.queue});
  }

  node.stage->finish(result.outcome);
  node.stage.reset();
  node.dispatched = false;
  record_managed_terminal(node.id, result, stop, false);
}

void state::record_managed_terminal(flow::node_id id,
                                    runtime_node_result result,
                                    std::optional<io::stop_reason> stop,
                                    bool skipped) noexcept {
  auto &item = graph;

  auto &observed = item.observed.nodes[id];

  const auto bit = 1U << id;
  if ((item.terminal_nodes & bit) != 0)
    std::terminate();

  item.results[id] = result;
  item.terminal_nodes |= bit;
  --item.remaining;

  for (auto next = item.successors[id]; next != 0; next &= next - 1) {
    const auto successor = static_cast<unsigned>(std::countr_zero(next));
    if (--item.dependencies[successor] == 0)
      item.ready_nodes |= 1U << successor;
  }

  const bool useful = item.kinds[id] == flow::stage_kind::useful;
  // An explicit after-terminal path handles failures through declared
  // dependencies, including its other prerequisites.
  if (useful && result.outcome == flow::outcome::failed &&
      !(item.handled_failures & bit))
    static_cast<void>(item.cancel.request(io::stop_reason::requested));
  if (result.outcome == flow::outcome::stopped &&
      observed.terminal_stop == io::stop_reason::none)
    observed.terminal_stop = stop.value_or(item.cancel.reason());

  const auto *error = std::get_if<io::io_error>(&result.detail);

  item.observed.terminal(id, result.outcome, skipped, error);
  if (item.dated_stages && useful) {
    const auto *file = std::get_if<runtime_file_stage>(&item.stages[id]);
    if (file && file->deadline) {
      if (result.outcome == flow::outcome::success) {
        if (item.observed.last_terminal < *file->deadline)
          ++item.on_time_stages;
        else
          item.deadline_missed = true;
      } else if ((error ? error->stop : observed.terminal_stop) ==
                 io::stop_reason::deadline) {
        item.deadline_missed = true;
      }
    }
  }
}

bool state::dispatch_managed_node(managed_flow::execution &node) noexcept {
  auto &item = graph;

  auto const &binding = item.stages[node.id];

  if (auto const *file = std::get_if<runtime_file_stage>(&binding)) {
    dispatch_managed_file(node, *file);

    node.dispatched = true;

    return true;
  }

  if (auto const *vector = std::get_if<runtime_vector_stage>(&binding))
    return dispatch_managed_vector(node, *vector);

  auto const &task = std::get<runtime_task_stage>(binding);

  auto &observed = item.observed.nodes[node.id];

  if (node.stage->target().resource == flow::domain::control) {
    observed.local_start();

    last_io_obligation.store(
        runtime_io_shutdown_obligation::application_callback,
        std::memory_order_release);

    const auto outcome = task.run(task.context, node.id, *node.stage);

    last_io_obligation.store(runtime_io_shutdown_obligation::none,
                             std::memory_order_release);

    observed.emit(runtime_transition::execution_ended);

    finish_managed_node(node, {outcome}, io::stop_reason::none);

    return true;
  }

  node.task_stop = io::stop_reason::none;

  auto const published = fabric.publish(
      {.plan = {admission::service_class::normal, {}, {}},
       .view = workers::placement::task,
       .context = &node,
       .execute =
           +[](void *context) noexcept {
             auto &node = *static_cast<managed_flow::execution *>(context);

             auto &flow = *node.graph;

             if (node.useful()) {
               // Publish the flow-wide decision before reporting this task's
               // bypass. A callback's own result carries no stop attribution.
               node.task_stop = flow.observe_stop();

               if (node.task_stop != io::stop_reason::none) {
                 node.cpu_outcome = flow::outcome::stopped;
                 return;
               }
             }

             if (flow.provider) {
               node.cpu_outcome = flow.provider->run(node.id);
             } else {
               auto const &work =
                   std::get<runtime_task_stage>(flow.stages[node.id]);
               node.cpu_outcome = work.run(work.context, node.id, *node.stage);
             }
           },
       .complete =
           +[](void *context, workers::outcome outcome) noexcept {
             if (outcome != workers::outcome::value)
               std::terminate();

             auto &node = *static_cast<managed_flow::execution *>(context);

             node.publish_cpu_result();
           },
       .reserved = true,
       .observer = observed.cpu_observer()},
      true);
  if (published == workers::publication::busy)
    return false;
  if (published != workers::publication::accepted)
    std::terminate();

  node.dispatched = true;

  return true;
}

bool state::dispatch_managed_vector(
    managed_flow::execution &node,
    runtime_vector_stage const &binding) noexcept {
  auto &item = graph;

  const auto retain = [&](std::size_t index) {
    return node.stage->retain(index, memory::access_mode::read_only);
  };

  auto input = retain(binding.input);
  auto output =
      node.stage->retain(binding.output, memory::access_mode::read_write);

  auto starts = binding.starts
                    ? retain(*binding.starts)
                    : std::expected<memory::lease, flow::flow_error>{};
  if (!input || !output || !starts) {
    finish_managed_node(
        node, {flow::outcome::failed, cpu::dispatch_error::invalid_bindings});

    return true;
  }

  auto const input_view =
      memory::const_buffer_lease::slice(*input, 0, input->bytes().size());

  auto const starts_view =
      *starts
          ? memory::const_buffer_lease::slice(*starts, 0,
                                              starts->bytes().size())
          : std::expected<memory::const_buffer_lease, memory::memory_error>{};
  if (!input_view || !starts_view) {
    finish_managed_node(
        node, {flow::outcome::failed, cpu::dispatch_error::invalid_bindings});

    return true;
  }

  auto &kernel = node.kernel.emplace(
      node, binding,
      cpu::kernel_bindings{*input_view, std::move(*output), *starts_view});
  auto &observed = item.observed.nodes[node.id];

  std::optional<prefetch_controller::probe_shape> shape;

  bool demand_only = false;

  if (prefetch && node.useful()) {
    if (const auto manifest =
            cpu::detail::kernel_access::prefetch_probe(binding.kernel);
        manifest) {
      const prefetch_controller::probe_shape candidate{
          input_view->bytes().size(), starts_view->bytes().size(),
          manifest->probe_hops, manifest->probe_rounds_per_segment};
      if (prefetch->match(candidate)) {
        shape = candidate;

        observed.probe_timing.emplace(prefetch->epoch(), metrics_clock::now());
        demand_only = prefetch->demand_only();
      }
    }
  }

  auto const result = cpu::detail::kernel_access::start(
      facade.vector_scheduler(), kernel, &fabric, observed.cpu_observer(),
      demand_only);
  if (result == cpu::detail::kernel_publication::accepted) {
    if (prefetch && shape)
      prefetch->bind(*shape);

    node.dispatched = true;

    return true;
  }

  observed.probe_timing.reset();

  node.kernel.reset();

  if (result == cpu::detail::kernel_publication::busy)
    return false;
  if (result != cpu::detail::kernel_publication::invalid_bindings)
    std::terminate();

  finish_managed_node(
      node, {flow::outcome::failed, cpu::dispatch_error::invalid_bindings});

  return true;
}

void state::dispatch_managed_file(managed_flow::execution &node,
                                  runtime_file_stage const &binding) noexcept {
  auto &item = graph;

  item.file_active = &node;
  auto &source = item.transfer_stop.emplace();
  const native::transfer_options options{
      .deadline = binding.deadline,
      .stop_token = source.get_token(),
      .exact = true,
      .observer = item.observed.nodes[node.id].file_observer()};

  auto done = +[](void *context, native::transfer_outcome result) noexcept {
    static_cast<managed_flow *>(context)->native_result.emplace(result);
  };

  auto &resource = item.file_at(binding.file).resource;

  if (binding.action == runtime_file_action::write_all) {
    auto bytes = node.stage->bytes(binding.access);
    if (!bytes)
      std::terminate();

    item.transfer.emplace(resource, *bytes, binding.offset, done, &item,
                          options);
  } else {
    auto bytes = node.stage->writable_bytes(binding.access);
    if (!bytes)
      std::terminate();

    item.transfer.emplace(resource, *bytes, binding.offset, done, &item,
                          options);
  }

  if (active_provider().service.post(*item.transfer) !=
      native::start_result::accepted)
    std::terminate();
}

void state::attach_file(runtime_file const &file,
                        managed_file_record &record) noexcept {
  auto &service = active_provider().service;

  if (!service.attach(record.resource,
                      {file.fd_, native::descriptor_kind::ordinary},
                      native::positional_file{file.max_request_}))
    std::terminate(); // Admission reserved every resource record.
  auto &close = record.operation.emplace(
      record.resource,
      +[](void *context, std::optional<io::io_error> error) noexcept {
        auto &file = *static_cast<managed_file_record *>(context);

        file.error = error;
        file.closed = true;
      },
      &record);

  if (!service.reserve(close))
    std::terminate(); // Cleanup cannot depend on useful capacity.
}

auto state::retire_file(managed_file_record &file) noexcept
    -> std::optional<io::io_error> {
  if (active_provider().service.take_recovery(file.resource))
    native::control_failure("managed FILE close did not retire descriptor");

  return file.error;
}

void state::finish_managed_flow() noexcept {
  auto &item = graph;

  if (item.terminal_nodes != (1U << item.count) - 1)
    std::terminate();

  for (std::size_t index = 0; index != item.file_count; ++index) {
    item.close_errors[index] = retire_file(item.file_at(index));
    item.files[index].reset();
  }

  auto future = std::span{item.outputs}.first(item.future_count);
  if (!roots.try_retire(item.accepted, future))
    std::terminate();

  item.observed.memory_released();

  const auto handoff = item.observed.deliver();
  if (prefetch && item.dated_stages &&
      (item.deadline_missed || item.on_time_stages == item.dated_stages) &&
      !(control.gate_.load(std::memory_order_relaxed) & close_mask))
    service_prefetch(handoff, item.deadline_missed);

  last_io_obligation.store(runtime_io_shutdown_obligation::application_callback,
                           std::memory_order_release);

  item.completion.complete(
      item.completion.context,
      {item.accepted, std::span{item.results}.first(item.count), future,
       std::span{item.close_errors}.first(item.file_count)});

  last_io_obligation.store(runtime_io_shutdown_obligation::none,
                           std::memory_order_release);

  for (auto &lease : future)
    lease.reset();

  for (auto &binding : std::span{item.stages}.first(item.count))
    binding = runtime_task_stage{};

  item.provider.reset();
  item.association.reset();
  item.attached = item.finishing = false;
  item.cancel.reset();
  item.ready.store(false, std::memory_order_relaxed);

  observation.complete();
  managed_occupied.store(false, std::memory_order_release);
}
} // namespace runtime_detail
} // namespace sched_flow

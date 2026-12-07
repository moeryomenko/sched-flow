#include "workloads.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sched.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace pressure {
namespace {
constexpr std::array phases{"idle", "queued", "committed"};
constexpr auto payload_size = 64U;
constexpr auto io_lane = sf::runtime_trace_lane::io;

struct descriptor {
  int value{-1};
  ~descriptor() {
    if (value >= 0)
      static_cast<void>(::close(value));
  }
};

struct reclamation {
  mem::reclamation_domain domain;
  reclamation() {
    require(domain.start({0, 1}).has_value(),
            "could not start cancellation reclamation");
  }
  ~reclamation() {
    if (!domain.finish())
      fail_live("cancellation reclamation domain did not finish");
  }
};

struct target {
  sf::inplace_stop_source source;
  completion delivery;
  std::array<std::byte, payload_size> payload{};
  std::optional<tick> stopped;
  std::size_t phase{};
  std::size_t owned_native_at_stop{};
  bool slot_at_stop{};
  std::size_t retained_at_stop{};
  std::optional<tick> commit, target_result, callback_retired, returned;
  std::optional<int> cqe;
  std::optional<sf::io::request_identity> request;
  unsigned confirmed{};
  unsigned observed_bytes{};
  sf::io::effect_state effects{sf::io::effect_state::none};
  std::optional<sf::io::stop_reason> terminal_stop;
};

void drive(sf::runtime &runtime, captured_trace &trace,
           bool retirement_first = false) {
  using enum sf::runtime_lane;

  const std::array lanes = retirement_first ? std::array{retirement, io, cpu}
                                            : std::array{io, retirement, cpu};
  for (auto lane : lanes)
    require(runtime.drive(lane, 1) != sf::runtime_progress::wrong_agent,
            "fixture lost its caller-driven lane");

  trace.collect(runtime, io_lane);
  trace.collect(runtime, sf::runtime_trace_lane::cpu);
}

void collect_target(target &state, row const &item, captured_trace const &trace,
                    clock::time_point origin) {
  using enum sf::runtime_transition;

  for (const auto &event : trace.events) {
    if (event.offer != item.attempt)
      continue;

    const auto at = std::chrono::duration_cast<ns>(event.time - origin).count();

    switch (event.transition) {
    case native_committed:
      require(!state.commit && event.request && event.request->valid() &&
                  event.request->native_id != 0,
              "duplicate or invalid native commitment");
      state.commit = at;
      state.request = event.request;

      break;
    case native_result:
      require(!state.target_result && state.request &&
                  state.request == event.request && event.native_result,
              "duplicate or unmatched target CQE");
      state.target_result = at;
      state.cqe = event.native_result;

      break;
    case callback_retired:
      require(!state.callback_retired, "duplicate native callback retirement");
      state.callback_retired = at;

      break;
    default:
      break;
    }
  }
}

void verify_target(target &state, row &item, int observer) {
  if (!state.stopped)
    fail_live("accepted cancellation target was never stopped");

  require(state.delivery.calls.load() == 1 && item.handle &&
              state.delivery.identity == *item.handle &&
              state.delivery.file_closed,
          "accepted target did not close and deliver once");
  item.finish = state.delivery.received;
  auto const &result = state.delivery.result;

  if (auto const *value =
          std::get_if<sf::io::transfer_result>(&result.detail)) {
    require(result.outcome == fl::outcome::success &&
                value->bytes == payload_size,
            "unexpected successful target effect");
    state.confirmed = static_cast<unsigned>(value->bytes);
    state.effects = sf::io::effect_state::confirmed_prefix;
    state.terminal_stop = sf::io::stop_reason::none;
  } else if (auto const *error =
                 std::get_if<sf::io::io_error>(&result.detail)) {
    require(result.outcome != fl::outcome::success &&
                error->confirmed_bytes <= payload_size,
            "invalid target error effect");
    state.confirmed = static_cast<unsigned>(error->confirmed_bytes);
    state.effects = error->effects;
    state.terminal_stop = error->stop;
  } else {
    require(result.outcome == fl::outcome::stopped,
            "missing target disposition");
    // Managed pre-dispatch bypass has no FILE result to attribute.
  }

  std::array<std::byte, payload_size> observed{};

  require(::pread(observer, observed.data(), observed.size(), 0) ==
              static_cast<ssize_t>(observed.size()),
          "could not independently read target effects");
  for (auto value : observed) {
    require(value == std::byte{} || value == state.payload.front(),
            "unexpected bytes in stopped target");
    state.observed_bytes += value != std::byte{};
  }

  require(state.observed_bytes == state.confirmed &&
              std::equal(observed.begin(), observed.begin() + state.confirmed,
                         state.payload.begin()) &&
              (state.effects != sf::io::effect_state::none ||
               state.observed_bytes == 0),
          "reported target effects disagree with the scratch file");
  const auto stopped = state.stopped.value();
  if (state.phase == 2) {
    require(state.commit && state.target_result && state.callback_retired &&
                *state.commit <= stopped && stopped <= *state.target_result &&
                *state.target_result <= *state.callback_retired &&
                *state.callback_retired <= *item.finish &&
                state.owned_native_at_stop == 1 && state.slot_at_stop &&
                state.cqe &&
                (*state.cqe == static_cast<int>(state.confirmed) ||
                 (*state.cqe == -ECANCELED && !state.confirmed)),
            "committed target did not reconcile its native obligation");
  } else {
    require(!state.commit && !state.target_result && !state.confirmed &&
                result.outcome == fl::outcome::stopped &&
                state.owned_native_at_stop == 0,
            "pre-commit stop started or affected target");
  }
}
} // namespace

void cancellation(input &fixture, int cpu) {
  require(cpu >= 0 && cpu < CPU_SETSIZE, "invalid caller-driven CPU");
  cpu_set_t affinity;
  CPU_ZERO(&affinity);
  CPU_SET(cpu, &affinity);
  require(::sched_setaffinity(0, sizeof(affinity), &affinity) == 0,
          "caller-driven CPU is outside the available affinity");

  mem::root_account root;
  mem::unit_slot unit(root);

  reclamation cleanup;

  std::array<target, 9> targets;

  std::array<completion, 9> backgrounds;

  captured_trace trace;

  require(root.configure(payload_size, 1, 1).has_value(),
          "could not configure cancellation backing");
  session session{
      {.agent_mode = sf::runtime_agent_mode::caller_driven,
       .cpu = cpu,
       .storage = {.account = &root, .reclamation = &cleanup.domain}}};
  auto &runtime = session.runtime();

  const auto origin = clock::now() + 2ms;
  offer_schedule arrivals(fixture, origin);

  struct retention_transition {
    std::size_t id;
    tick before, after;
    std::size_t retained_before, retained_after;
  };

  const bool retention_witness =
      fixture.successor_format == "cancel-successor-v1";

  std::vector<retention_transition> retention;
  if (retention_witness)
    retention.reserve(2 * targets.size());

  const auto usage = [&] {
    const auto value = root.try_usage();
    require(value.has_value(), "cancellation retention snapshot unavailable");

    return value->retained;
  };
  const auto initial_retained = retention_witness ? usage() : 0;
  const auto initial_at = retention_witness ? elapsed(origin) : 0;

  std::size_t submitted = 0;

  std::array<unsigned, 3> reached{};

  const auto sleep = [&](tick offset) {
    std::this_thread::sleep_until(origin + ns{offset});
  };
  const auto reached_offer = [&](row const &item) {
    if (item.planned >= fixture.cutoff)
      return false;

    return arrivals.reached(item) && elapsed(origin) < fixture.cutoff;
  };

  std::size_t post_stop_io_first{}, post_stop_retirement_first{};
  const auto settle = [&](bool after_stop) {
    const auto deadline = clock::now() + 250ms;
    while (runtime.metrics().managed_slot_occupied) {
      require(clock::now() < deadline, "managed work did not settle");

      const bool retirement_first = after_stop && fixture.alternate_policy;

      drive(runtime, trace, retirement_first);
      if (after_stop)
        ++(retirement_first ? post_stop_retirement_first : post_stop_io_first);
    }
  };
  for (std::size_t frame = 0; frame < targets.size(); ++frame) {
    auto &item = fixture.rows[2 * frame];
    auto &background = fixture.rows[2 * frame + 1];
    auto &state = targets[frame];

    state.delivery.origin = origin;
    backgrounds[frame].origin = origin;

    const auto stop = [&] {
      sleep(item.planned_stop);

      const auto metrics = runtime.metrics();

      state.owned_native_at_stop = metrics.device.operations;
      state.slot_at_stop = metrics.managed_slot_occupied;
      require(metrics.retention.has_value(),
              "stop retention sample unavailable");
      state.retained_at_stop = metrics.retention->retained;

      const bool committed =
          std::ranges::any_of(trace.events, [&](auto const &e) {
            return e.offer == item.attempt &&
                   e.transition == sf::runtime_transition::native_committed;
          });
      state.phase = committed ? 2 : state.slot_at_stop ? 1 : 0;
      state.stopped = elapsed(origin);
      require(state.source.request_stop(), "stop source already requested");
    };
    if (item.argument == 0 && item.planned_stop < fixture.cutoff)
      stop();

    descriptor file;

    descriptor observer;

    mem::lease payload;
    if (item.planned < fixture.cutoff) {
      // Prepare independent target backing before stamping the offer attempt.
      file.value = ::memfd_create("sched-flow-storm", MFD_CLOEXEC);
      require(file.value >= 0 && ::ftruncate(file.value, payload_size) == 0,
              "could not create private target file");
      observer.value = ::fcntl(file.value, F_DUPFD_CLOEXEC, 0);
      const auto checked = sf::runtime_file::inspect(file.value);
      require(observer.value >= 0 && checked.has_value(),
              "invalid target file");

      state.payload.fill(static_cast<std::byte>(item.pattern));
      const mem::reserve_request request{&unit, state.payload, payload_size, 1};

      const auto before = retention_witness ? elapsed(origin) : 0;
      const auto retained_before = retention_witness ? usage() : 0;

      mem::reservation reserved;
      require(root.try_reserve(std::span{&request, 1}, std::span{&reserved, 1})
                  .has_value(),
              "could not reserve target payload");
      payload = reserved.materialize();

      if (retention_witness) {
        const auto retained_after = usage();
        retention.push_back({item.id, before, elapsed(origin), retained_before,
                             retained_after});
      }

      const std::array bindings{fl::binding{&payload, payload.identity()}};

      const std::array ranges{fl::access{0, 0, payload_size}};
      const std::array nodes{fl::node{{fl::domain::io, 0, 0}, ranges}};

      const std::array<sf::runtime_stage, 1> stages{
          sf::runtime_file_stage{sf::runtime_file_action::write_all, 0, 0, 0}};

      if (reached_offer(item)) {
        item.submit = elapsed(origin);

        if (*item.submit < fixture.cutoff) {
          item.attempt = ++submitted;

          auto accepted = runtime.try_submit(
              {nodes, {}, bindings, {}}, stages, std::span{&*checked, 1},
              state.delivery.callback(), state.source.get_token());
          if (accepted)
            file.value = -1; // Runtime owns the descriptor even on stop.
          submit_result(item, origin, accepted);

          trace.collect(runtime, sf::runtime_trace_lane::submission);

          require(item.handle.has_value(), "target admitted no work");
        } else {
          item.submit.reset();
        }
      }
    }
    if (item.handle && item.argument == 0)
      settle(false);

    if (item.handle && item.argument == 2) {
      // Progress only to the owner's SQ commitment. Do not reap target CQEs
      // again until after the scheduled stop has been issued.
      const auto deadline = origin + ns{background.planned};
      do {
        drive(runtime, trace);

        if (std::ranges::any_of(trace.events, [&](auto const &event) {
              return event.offer == item.attempt &&
                     event.transition ==
                         sf::runtime_transition::native_committed;
            }))
          break;
      } while (clock::now() < deadline);
    }

    if (reached_offer(background)) {
      constexpr std::array nodes{fl::node{{fl::domain::cpu, 0, 0}, {}}};

      const std::array<sf::runtime_stage, 1> stages{sf::runtime_task_stage{
          nullptr, +[](void *, fl::node_id, fl::stage const &) noexcept {
            return fl::outcome::success;
          }}};

      const auto at = elapsed(origin);
      if (at < fixture.cutoff) {
        background.submit = at;
        background.attempt = ++submitted;

        submit_result(background, origin,
                      runtime.try_submit({nodes, {}, {}, {}}, stages, {},
                                         backgrounds[frame].callback()));

        trace.collect(runtime, sf::runtime_trace_lane::submission);
      }
    }

    if (item.argument != 0 &&
        (item.handle || item.planned_stop < fixture.cutoff))
      stop();

    settle(item.argument != 0 && state.stopped.has_value());

    if (background.handle) {
      auto const &completed = backgrounds[frame];

      require(completed.calls.load() == 1 &&
                  completed.identity == *background.handle &&
                  completed.result.outcome == fl::outcome::success,
              "background admission did not deliver successful work");
      background.finish = completed.received;
    } else if (background.rejection) {
      require(background.rejection ==
                  static_cast<unsigned>(fl::flow_error::frontier_exhausted),
              "unexpected background rejection");
    }

    if (item.handle) {
      require(state.phase == item.argument,
              "scheduled stop missed its target phase");
      ++reached[state.phase];

      collect_target(state, item, trace, origin);

      verify_target(state, item, observer.value);

      const auto before = retention_witness ? elapsed(origin) : 0;
      const auto retained_before = retention_witness ? usage() : 0;

      payload.reset();

      if (retention_witness) {
        const auto retained_after = usage();
        retention.push_back({item.id, before, elapsed(origin), retained_before,
                             retained_after});
      }

      require(unit.idle() && root.try_usage()->retained == 0,
              "target payload still owned after return");

      state.returned = elapsed(origin);
    } else if (retention_witness && item.planned < fixture.cutoff) {
      const auto before = elapsed(origin);

      const auto retained_before = usage();

      payload.reset();

      const auto retained_after = usage();
      retention.push_back(
          {item.id, before, elapsed(origin), retained_before, retained_after});

      require(unit.idle(), "unadmitted target payload still owned");
    }
  }
  if (retention_witness)
    std::this_thread::sleep_until(origin + ns{fixture.cutoff});

  const auto final_retained = retention_witness ? usage() : 0;
  const auto final_at = retention_witness ? elapsed(origin) : 0;

  arrivals.join();

  runtime.request_shutdown(sf::shutdown_mode::drain);

  const auto deadline = clock::now() + 1s;
  while (!runtime.shutdown_status().execution_quiescent) {
    require(clock::now() < deadline, "caller-driven runtime failed to quiesce");

    drive(runtime, trace);
  }

  session.join();

  const auto metrics = runtime.metrics();

  session.destroy();

  validate_capture(fixture, metrics, trace, origin);

  std::cout << "{\"workload\":\"cancel\",\"native_cancel_ack_available\":false,"
               "\"cpu\":"
            << cpu << ",\"policy\":{\"setting\":\""
            << (fixture.alternate_policy ? "retirement-first" : "io-first")
            << "\",\"io_first_turns\":" << post_stop_io_first
            << ",\"retirement_first_turns\":" << post_stop_retirement_first
            << '}';

  session.write_runtime_limits();

  std::cout << ",\"phase_counts\":{\"idle\":" << reached[0]
            << ",\"queued\":" << reached[1] << ",\"committed\":" << reached[2]
            << "},\"stops\":[";

  for (std::size_t frame = 0; frame < targets.size(); ++frame) {
    const auto &state = targets[frame];

    const auto &item = fixture.rows[2 * frame];
    if (frame)
      std::cout << ',';

    std::cout << "{\"id\":" << item.id;

    field("stop_ns", state.stopped);

    if (!state.stopped) {
      std::cout << ",\"phase\":null}";
      continue;
    }

    std::cout << ",\"phase\":\"" << phases[state.phase]
              << "\",\"slot_at_stop\":" << state.slot_at_stop
              << ",\"owned_native_at_stop\":" << state.owned_native_at_stop
              << ",\"retained_at_stop_bytes\":" << state.retained_at_stop
              << ",\"managed_accepted\":" << item.handle.has_value();

    if (item.handle) {
      field("commit_ns", state.commit);
      field("target_cqe_ns", state.target_result);
      field("target_cqe_result", state.cqe);
      field("callback_retired_ns", state.callback_retired);
      field("payload_returned_ns", state.returned);
      field("stop_to_payload_return_ns",
            std::optional{*state.returned - *state.stopped});
      field("outcome_code", std::optional{static_cast<unsigned>(
                                state.delivery.result.outcome)});
      field("terminal_stop_code",
            state.terminal_stop
                ? std::optional{static_cast<unsigned>(*state.terminal_stop)}
                : std::nullopt);

      std::cout << ",\"confirmed_bytes\":" << state.confirmed
                << ",\"observed_written_bytes\":" << state.observed_bytes
                << ",\"effect_code\":" << static_cast<unsigned>(state.effects)
                << ",\"file_closed\":" << state.delivery.file_closed;
      if (state.request)
        std::cout << ",\"native_request\":{\"generation\":"
                  << state.request->context_generation
                  << ",\"owner\":" << state.request->owner_index
                  << ",\"logical\":" << state.request->logical_id
                  << ",\"native\":" << state.request->native_id << '}';
    }

    std::cout << '}';
  }

  std::cout << ']';
  if (retention_witness) {
    std::cout << ",\"retention_witness\":{\"format\":\"cancel-retention-v1\""
              << ",\"initial_ns\":" << initial_at
              << ",\"initial_retained_bytes\":" << initial_retained
              << ",\"final_ns\":" << final_at
              << ",\"final_retained_bytes\":" << final_retained
              << ",\"transitions\":[";

    for (std::size_t index = 0; index < retention.size(); ++index) {
      const auto &event = retention[index];
      if (index)
        std::cout << ',';

      std::cout << "{\"id\":" << event.id << ",\"before_ns\":" << event.before
                << ",\"after_ns\":" << event.after
                << ",\"before_bytes\":" << event.retained_before
                << ",\"after_bytes\":" << event.retained_after << '}';
    }

    std::cout << "]}";
  }

  write_counts(metrics);

  write_rows(fixture);
}
} // namespace pressure

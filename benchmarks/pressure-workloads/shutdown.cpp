#include "workloads.hpp"

#include <array>
#include <sched.h>
#include <semaphore>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>

namespace pressure {
namespace {
struct retained_arena {
  mem::root_account root;
  mem::arena arena{root};
  mem::reclamation_domain domain;
  mem::lease held;
  bool started{};

  ~retained_arena() {
    if (!started)
      return;

    held.reset();

    if (!arena.detach_returns())
      fail_live("arena return publishers remain live");

    static_cast<void>(domain.reclaim());
    if (!domain.finish())
      fail_live("could not finish the reclamation domain");
  }
};

struct held_callback {
  std::binary_semaphore release{0};
  std::atomic<bool> entered{};
  tick entered_ns{};
  tick returned_ns{};
  clock::time_point origin;
};

struct observation {
  std::binary_semaphore completed{0};
  clock::time_point origin;
  tick time{};

  struct receiver {
    using receiver_concept = sf::execution::receiver_t;
    observation *result;

    void set_value() && noexcept {
      result->time = elapsed(result->origin);
      result->completed.release();
    }
    void set_error(sf::runtime_error) && noexcept {
      fail_live("runtime rejected the external quiescence observer");
    }
  };
};

struct checkpoint {
  tick time{};
  sf::runtime_shutdown_status status;
  sf::runtime_metrics metrics;
};

void write_checkpoint(checkpoint const &point) {
  const auto &status = point.status;
  const auto &metrics = point.metrics;

  std::cout << "{\"sample_ns\":" << point.time
            << ",\"requested\":" << status.requested
            << ",\"execution_quiescent\":" << status.execution_quiescent
            << ",\"root_publications_pending\":"
            << status.root_publications_pending
            << ",\"managed_slot_occupied\":" << status.managed_slot_occupied
            << ",\"callback_retirement_pending\":"
            << status.callback_retirement_pending << ",\"io_obligation_code\":"
            << static_cast<unsigned>(status.last_io_obligation)
            << ",\"active_flows\":" << metrics.active_flows
            << ",\"validating\":" << metrics.offers.validating
            << ",\"device_operations\":" << metrics.device.operations
            << ",\"device_bytes\":" << metrics.device.bytes;
  if (status.cpu_work_pending)
    std::cout << ",\"cpu_work_pending\":" << *status.cpu_work_pending;
  else
    std::cout << ",\"cpu_work_pending\":null";

  field("unfinished_runtime_offer",
        metrics.offers.unfinished
            ? std::optional{metrics.offers.unfinished->offer}
            : std::nullopt);
  field("unfinished_age_ns",
        metrics.offers.unfinished
            ? std::optional{std::chrono::duration_cast<ns>(
                                metrics.offers.unfinished->age)
                                .count()}
            : std::nullopt);
  field("retained_bytes", metrics.retention
                              ? std::optional{metrics.retention->retained}
                              : std::nullopt);

  std::cout << '}';
}
} // namespace

void shutdown(input &fixture, int cpu) {
  cpu_set_t caller_affinity;
  CPU_ZERO(&caller_affinity);
  require(::sched_getaffinity(0, sizeof(caller_affinity), &caller_affinity) ==
              0,
          "could not observe shutdown coordinator affinity");
  const auto page = ::sysconf(_SC_PAGESIZE);
  require(page > 0 && page <= 64L * 1024, "unsupported arena page size");
  const auto extent = static_cast<std::size_t>(page);

  retained_arena storage;

  require(storage.root.configure(extent, extent, 1).has_value() &&
              storage.domain.start({extent, 1}).has_value(),
          "could not configure shutdown reclamation");

  storage.started = true;

  const auto backend = mem::native_arena_backend();
  require(backend.has_value(), "native arena backend unavailable");
  const auto ready =
      storage.domain.prepare(storage.arena, {extent, extent}, *backend);
  require(ready.has_value(), "could not prepare the shutdown lease backing");
  auto reserve = storage.arena.try_reserve(ready->generation);
  require(reserve.has_value(), "could not reserve the shutdown lease");
  storage.held = reserve->materialize();
  const auto writable = storage.held.writable_bytes();
  require(writable.has_value(), "shutdown lease cannot write backing");
  writable->front() = std::byte{0x5a};

  held_callback held;

  observation quiescence;

  std::array<completion, 24> deliveries;

  captured_trace trace;

  session session{{.agent_mode = sf::runtime_agent_mode::runtime_owned,
                   .cpu = cpu,
                   .authorized_threads = 3,
                   .storage = {.account = &storage.root,
                               .reclamation = &storage.domain,
                               .output = &storage.arena}}};
  auto &runtime = session.runtime();

  rusage cpu_before{}, cpu_after{};

  const bool cpu_witness = fixture.successor_format == "shutdown-successor-v1";
  if (cpu_witness)
    require(::getrusage(RUSAGE_SELF, &cpu_before) == 0,
            "could not measure shutdown CPU start");
  const auto origin = clock::now() + 5ms;
  held.origin = quiescence.origin = origin;

  tick seal_start{}, seal_return{}, joined{}, callback_release{};

  std::optional<tick> observation_deadline;

  checkpoint sealed;

  std::optional<checkpoint> incomplete;

  std::size_t blocking_waits{}, polling_attempts{};
  {
    namespace ex = sf::execution;

    auto observer = ex::connect(runtime.when_quiescent(),
                                observation::receiver{&quiescence});
    ex::start(observer);

    std::jthread producer([&] {
      std::size_t submitted = 0;

      for (auto &item : fixture.rows) {
        if (item.planned >= fixture.cutoff)
          break;

        std::this_thread::sleep_until(origin + ns{item.planned});
        auto &delivery = deliveries[item.id];

        delivery.origin = origin;

        const std::array nodes{fl::node{{fl::domain::control, 0, 0}, {}}};

        const std::array<sf::runtime_stage, 1> stages{sf::runtime_task_stage{
            item.id == 0 ? &held : nullptr,
            +[](void *context, fl::node_id, fl::stage const &) noexcept {
              if (context) {
                auto &gate = *static_cast<held_callback *>(context);

                gate.entered_ns = elapsed(gate.origin);
                gate.entered.store(true, std::memory_order_release);
                // Deliberately hold one development callback to expose its
                // shutdown obligation. The coordinator and this backstop
                // bound the hold even in the timeout-control run.
                if (!gate.release.try_acquire_for(1s))
                  fail_live(
                      "shutdown coordinator did not release its callback");

                gate.returned_ns = elapsed(gate.origin);
              }

              return fl::outcome::success;
            }}};

        const auto at = elapsed(origin);
        if (at >= fixture.cutoff)
          break;

        item.arrival = at;
        item.submit = at;
        item.attempt = ++submitted;

        submit_result(item, origin,
                      runtime.try_submit({nodes, {}, {}, {}}, stages, {},
                                         delivery.callback()));

        trace.collect(runtime, sf::runtime_trace_lane::submission);
      }
    });
    std::this_thread::sleep_until(origin + ns{fixture.seal});
    seal_start = elapsed(origin);

    runtime.request_shutdown(sf::shutdown_mode::drain);

    seal_return = elapsed(origin);
    sealed = {elapsed(origin), runtime.shutdown_status(), runtime.metrics()};

    bool observed{};

    if (fixture.timeout_control) {
      const auto deadline = origin + ns{seal_return} + 5ms;
      observation_deadline = seal_return + ns{5ms}.count();

      observed = quiescence.completed.try_acquire_until(deadline);
      if (!observed)
        incomplete = {elapsed(origin), runtime.shutdown_status(),
                      runtime.metrics()};
    } else {
      std::this_thread::sleep_until(origin + ns{seal_return} + 6ms);
    }

    const auto release_time = clock::now();
    callback_release =
        std::chrono::duration_cast<ns>(release_time - origin).count();

    held.release.release();

    if (!observed) {
      const auto deadline = release_time + 500ms;
      if (fixture.alternate_policy) {
        do {
          ++polling_attempts;

          observed = quiescence.completed.try_acquire();
          if (!observed)
            std::this_thread::yield();
        } while (!observed && clock::now() < deadline);
      } else {
        ++blocking_waits;
        observed = quiescence.completed.try_acquire_until(deadline);
      }

      if (!observed)
        fail_live("shutdown recovery deadline elapsed; retaining live backing");
    }

    producer.join();

    session.join();

    joined = elapsed(origin);
  }

  trace.collect(runtime, sf::runtime_trace_lane::submission);
  trace.collect(runtime, sf::runtime_trace_lane::io);
  trace.collect(runtime, sf::runtime_trace_lane::cpu);

  if (cpu_witness)
    require(::getrusage(RUSAGE_SELF, &cpu_after) == 0,
            "could not measure shutdown CPU end");

  const auto final_metrics = runtime.metrics();

  const auto after_join = storage.domain.used();
  require(after_join == extent &&
              storage.arena.state() == mem::arena_state::closing &&
              storage.domain.reclaim() == 0 &&
              storage.held.bytes().front() == std::byte{0x5a} &&
              storage.root.try_usage()->retained == extent,
          "join did not preserve the independently held lease and backing");

  session.destroy();

  storage.held.reset();
  require(storage.domain.reclaim() == 1 &&
              storage.arena.state() == mem::arena_state::released &&
              storage.root.try_usage()->retained == 0,
          "post-join lease return did not release the arena");

  const auto reclaimed = elapsed(origin);

  unsigned pre_accepted{}, pre_rejected{}, post_rejected{}, boundary{};

  for (auto &item : fixture.rows) {
    const auto &delivery = deliveries[item.id];

    if (item.handle) {
      require(
          delivery.calls.load() == 1 && delivery.identity == *item.handle &&
              delivery.result.outcome == fl::outcome::success,
          "accepted drain work did not deliver successful work exactly once");
      item.finish = delivery.received;
    } else {
      require(delivery.calls.load() == 0, "unaccepted offer delivered work");
    }

    if (!item.submit)
      continue;

    if (!item.decision)
      fail_live("submitted shutdown offer has no admission decision");

    const auto closed = static_cast<unsigned>(fl::flow_error::roots_sealed);
    if (*item.submit >= seal_return) {
      require(item.rejection == closed, "post-seal work passed root admission");
      item.seal_phase = "post";
      ++post_rejected;
    } else if (item.decision.value() < seal_start) {
      require(item.rejection != closed, "open runtime reported roots sealed");
      item.seal_phase = "pre";
      pre_accepted += item.handle.has_value();
      pre_rejected += item.rejection.has_value();
    } else {
      item.seal_phase = "overlap";
      ++boundary;
    }

    if (item.rejection && item.rejection != closed)
      require(item.rejection == static_cast<unsigned>(
                                    fl::flow_error::frontier_exhausted) ||
                  item.rejection ==
                      static_cast<unsigned>(fl::flow_error::contended),
              "unexpected rejection unrelated to load or seal");
  }

  const bool entered = held.entered.load(std::memory_order_acquire);
  require(!fixture.timeout_control ||
              (incomplete && entered && incomplete->status.requested &&
               !incomplete->status.execution_quiescent &&
               incomplete->status.managed_slot_occupied &&
               incomplete->status.last_io_obligation ==
                   sf::runtime_io_shutdown_obligation::application_callback &&
               incomplete->metrics.offers.unfinished &&
               incomplete->metrics.offers.unfinished->offer ==
                   fixture.rows.front().attempt &&
               incomplete->metrics.retention &&
               incomplete->metrics.retention->retained == extent),
          "timeout control did not expose a live application obligation");
  require(quiescence.time <= joined && joined <= reclaimed &&
              (!entered || held.returned_ns <= quiescence.time),
          "quiescence, join and reclamation chronology is invalid");

  validate_capture(fixture, final_metrics, trace, origin);

  std::cout << "{\"workload\":\"shutdown\",\"shutdown_mode\":\"drain\""
            << ",\"cpu\":" << cpu << ",\"seal_start_ns\":" << seal_start
            << ",\"seal_return_ns\":" << seal_return
            << ",\"callback_release_ns\":" << callback_release
            << ",\"quiescent_ns\":" << quiescence.time
            << ",\"joined_ns\":" << joined << ",\"reclaimed_ns\":" << reclaimed
            << ",\"pre_seal_accepted\":" << pre_accepted
            << ",\"pre_seal_rejected\":" << pre_rejected
            << ",\"post_seal_rejected\":" << post_rejected
            << ",\"seal_boundary_offers\":" << boundary
            << ",\"timed_out\":" << incomplete.has_value()
            << ",\"policy\":{\"setting\":\""
            << (fixture.alternate_policy ? "poll-quiescence"
                                         : "park-quiescence")
            << "\",\"blocking_waits\":" << blocking_waits
            << ",\"polling_attempts\":" << polling_attempts << '}';

  if (cpu_witness) {
    const auto micros = [](timeval value) {
      return value.tv_sec * 1'000'000LL + value.tv_usec;
    };
    std::cout << ",\"run_cpu_witness\":{\"format\":\"shutdown-rusage-self-v1\""
              << ",\"quantum_ns\":1000,\"before_user_us\":"
              << micros(cpu_before.ru_utime)
              << ",\"before_system_us\":" << micros(cpu_before.ru_stime)
              << ",\"after_user_us\":" << micros(cpu_after.ru_utime)
              << ",\"after_system_us\":" << micros(cpu_after.ru_stime) << '}';
  }

  session.write_runtime_limits();

  std::cout << ",\"caller_affinity\":[";

  bool first = true;
  for (int index = 0; index < CPU_SETSIZE; ++index) {
    if (CPU_ISSET(index, &caller_affinity)) {
      std::cout << (first ? "" : ",") << index;
      first = false;
    }
  }
  std::cout << ']';

  field("observation_deadline_ns", observation_deadline);

  field("held_callback_entered_ns",
        entered ? std::optional{held.entered_ns} : std::nullopt);
  field("held_callback_returned_ns",
        entered ? std::optional{held.returned_ns} : std::nullopt);

  std::cout << ",\"at_seal\":";

  write_checkpoint(sealed);

  std::cout << ",\"timeout\":";

  if (incomplete)
    write_checkpoint(*incomplete);
  else
    std::cout << "null";

  std::cout << ",\"reclamation\":{\"bytes_after_join\":" << after_join
            << ",\"bytes_after_reclaim\":" << storage.domain.used() << '}';

  write_counts(final_metrics);

  write_rows(fixture);
}
} // namespace pressure

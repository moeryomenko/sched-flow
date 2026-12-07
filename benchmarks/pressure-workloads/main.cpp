#include "workloads.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <numeric>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>

namespace pressure {
void require(bool ok, char const *message) {
  if (!ok)
    throw std::runtime_error(message);
}

[[noreturn]] void fail_live(char const *message) noexcept {
  std::cerr << "sched-flow-pressure: " << message << '\n';

  std::_Exit(2);
}

auto elapsed(clock::time_point origin) noexcept -> tick {
  return std::chrono::duration_cast<ns>(clock::now() - origin).count();
}

offer_schedule::offer_schedule(input &fixture, clock::time_point origin)
    : producer_([this, &fixture, origin] {
        std::size_t count{};

        for (auto &item : fixture.rows) {
          if (item.planned >= fixture.cutoff)
            break;

          std::this_thread::sleep_until(origin + ns{item.planned});

          const auto now = elapsed(origin);
          if (now >= fixture.cutoff)
            break;

          item.arrival = now;

          published_.store(++count, std::memory_order_release);
          published_.notify_one();
        }
        // A terminal watermark also wakes a consumer waiting beyond the
        // published prefix; the row still has no arrival in that case.
        published_.store(fixture.rows.size(), std::memory_order_release);
        published_.notify_one();
      }) {}

auto offer_schedule::reached(row const &item) const noexcept -> bool {
  for (auto count = published_.load(std::memory_order_acquire);
       count <= item.id; count = published_.load(std::memory_order_acquire))
    published_.wait(count, std::memory_order_acquire);

  return item.arrival.has_value();
}

auto read_input() -> input {
  input fixture;

  unsigned timeout{}, no_observers{};

  std::size_t count{};

  require(static_cast<bool>(std::cin >> fixture.mode >> fixture.cutoff >>
                            fixture.seal >> timeout >> no_observers >> count),
          "invalid pressure input header");
  const bool successor_cancel = fixture.mode == "cancel-successor-v1";
  const bool successor_memory = fixture.mode == "memory-successor-v1";

  const bool successor_shutdown = fixture.mode == "shutdown-successor-v1";
  if (successor_cancel || successor_memory || successor_shutdown)
    fixture.successor_format = fixture.mode;
  if (successor_cancel)
    fixture.mode = "cancel";
  else if (successor_memory)
    fixture.mode = "memory";
  else if (successor_shutdown)
    fixture.mode = "shutdown";

  const bool cancel = fixture.mode == "cancel";
  const bool memory = fixture.mode == "memory";
  const bool shutdown = fixture.mode == "shutdown";

  const auto maximum_spacing = cancel ? 20ms : 3ms;
  require((cancel || memory || shutdown) && fixture.cutoff > 0 &&
              ns{fixture.cutoff} <= (cancel     ? 180ms
                                     : shutdown ? 72ms
                                                : 54ms) &&
              timeout <= unsigned{shutdown} &&
              no_observers <= unsigned{memory} &&
              count == (shutdown ? 24 : 18) &&
              (shutdown ? fixture.seal > 0 : fixture.seal == 0),
          "pressure header exceeds the development bounds");
  fixture.timeout_control = timeout != 0;
  fixture.no_observers = no_observers != 0;

  fixture.rows.resize(count);
  for (auto &item : fixture.rows) {
    require(static_cast<bool>(std::cin >> item.id >> item.planned >>
                              item.kind >> item.argument >> item.planned_stop >>
                              item.pattern),
            "invalid pressure offer row");

    const auto index = static_cast<std::size_t>(&item - fixture.rows.data());
    require(item.id == index && item.planned >= 0 && ns{item.planned} < 180ms,
            "pressure offer ID or offset is outside the block");
  }

  fixture.spacing =
      cancel ? fixture.rows[2].planned - 1'000'000 : fixture.rows[1].planned;
  const auto spacing = ns{fixture.spacing};
  require(spacing == maximum_spacing ||
              (cancel ? spacing == 12ms || spacing == 9ms
                      : spacing == 1500us || spacing == 750us),
          "unsupported pressure arrival geometry");

  bool varied_memory = false;

  if (successor_memory) {
    for (std::size_t index = 2; index != count; ++index)
      varied_memory = varied_memory || ns{fixture.rows[index].planned} !=
                                           spacing * static_cast<tick>(index);
  }

  require(
      (!varied_memory ||
       ns{fixture.cutoff} > spacing * 17 + ns{fixture.spacing / 32} * 7) &&
          ns{fixture.cutoff} <= spacing * (cancel ? 9 : count) &&
          (!shutdown || ns{fixture.seal} == spacing * 4 ||
           ns{fixture.seal} == spacing * 7 ||
           ns{fixture.seal} == spacing * 10) &&
          (!successor_shutdown ||
           ns{fixture.cutoff} > spacing * 23 + ns{fixture.spacing / 32} * 7),
      "cutoff or seal exceeds the pressure geometry");

  constexpr std::array<int, 18> ramp{1,  2, 3, 4,  5,  6,  7,  8,  -1,
                                     -2, 7, 8, -3, -4, -5, -6, -7, -8};

  std::array<std::size_t, 8> units{};

  std::array<bool, 8> seen{};

  if (successor_memory) {
    for (std::size_t index = 0; index != units.size(); ++index) {
      const auto unit = fixture.rows[index].argument;
      require(unit < units.size() && !seen[unit],
              "invalid pressure offer row bounds");
      seen[unit] = true;
      units[index] = unit;
    }
  } else {
    for (std::size_t index = 0; index != units.size(); ++index)
      units[index] = index;
  }

  for (std::size_t index = 0; index != count; ++index) {
    const auto &item = fixture.rows[index];
    if (cancel && index % 2 == 0) {
      const auto frame = spacing * static_cast<tick>(index / 2);
      const auto stop_base = frame + (item.argument == 0 ? 0ms : 7ms);
      require(item.kind == "target" && item.argument < 3 &&
                  ns{item.planned} == frame + 1ms &&
                  ns{item.planned_stop} >= stop_base &&
                  ns{item.planned_stop} < stop_base + 1ms && item.pattern > 0 &&
                  item.pattern <= 255,
              "invalid cancellation target row");
    } else {
      const auto expected = cancel
                                ? spacing * static_cast<tick>(index / 2) + 4ms
                                : spacing * static_cast<tick>(index);
      const auto offset = ns{item.planned} - expected;

      const auto quantum = ns{fixture.spacing / 32};
      const bool varied_slot =
          (successor_shutdown && index > 1 && expected != ns{fixture.seal}) ||
          (successor_memory && index > 1);
      const bool valid_offset = varied_slot
                                    ? offset >= 0ns && offset <= quantum * 7 &&
                                          offset.count() % quantum.count() == 0
                                    : offset == 0ns;
      require(
          valid_offset && item.planned_stop == 0 && item.pattern == 0 &&
              (memory ? (item.kind == (ramp[index] > 0 ? "demand" : "return") &&
                         item.argument == units[static_cast<std::size_t>(
                                              std::abs(ramp[index]) - 1)])
                      : (item.kind == (cancel ? "background" : "work") &&
                         item.argument == 0)),
          "invalid pressure offer row bounds");
    }
  }

  std::string extra;
  require(!(std::cin >> extra) && std::cin.eof(), "extra pressure input");

  return fixture;
}

session::session(sf::runtime_config config) {
  config.control = &control_;

  const auto layout = sf::runtime_requirements(config);
  require(layout.has_value(), "invalid pressure runtime configuration");
  runtime_bytes_ = layout->bytes;
  runtime_threads_ = layout->threads;

  void *allocation{};
  require(::posix_memalign(&allocation, layout->alignment, layout->bytes) == 0,
          "could not allocate runtime backing");
  backing_.reset(allocation);
  config.backing = {static_cast<std::byte *>(backing_.get()), layout->bytes};

  auto owner = sf::make_runtime(config);
  if (!owner) {
    const auto error = owner.error();

    throw std::runtime_error(
        "could not start runtime: cause=" +
        std::to_string(static_cast<unsigned>(error.cause)) +
        " field=" + std::to_string(static_cast<unsigned>(error.field)) +
        " native_status=" + std::to_string(error.native_status) +
        " provider_stage=" + std::to_string(error.provider_stage));
  }

  owner_.emplace(std::move(*owner));
}

void session::write_runtime_limits() const {
  std::cout << ",\"runtime_backing_bytes\":" << runtime_bytes_
            << ",\"runtime_threads\":" << runtime_threads_;
}

session::~session() {
  if (owner_ && !joined_)
    fail_live(
        "runtime did not join; preserving live backing until process exit");
}

void session::join() {
  require(runtime().shutdown_status().execution_quiescent,
          "cannot join before execution quiescence");
  require(runtime().join() == sf::runtime_join::joined, "runtime did not join");

  joined_ = true;
}

void session::destroy() {
  require(joined_, "cannot destroy runtime before join");
  owner_.reset();
  require(control_.idle(), "runtime control remains owned after join");
  backing_.reset();
}

auto completion::callback() noexcept -> sf::runtime_flow_completion {
  return {this, +[](void *context, sf::runtime_flow_result response) noexcept {
            auto &state = *static_cast<completion *>(context);

            if (state.calls.load(std::memory_order_relaxed) != 0 ||
                response.nodes.size() != 1)
              fail_live("unexpected managed completion");

            state.received = elapsed(state.origin);
            state.identity = response.identity;
            state.result = response.nodes.front();
            state.file_closed = response.file_close_errors.size() == 1 &&
                                !response.file_close_errors.front();
            state.calls.store(1, std::memory_order_release);
          }};
}

captured_trace::captured_trace() { events.reserve(1024); }

void captured_trace::collect(sf::runtime &runtime,
                             sf::runtime_trace_lane lane) noexcept {
  std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> buffer{};

  const auto count = runtime.drain_trace(lane, buffer);
  if (events.size() + count > events.capacity())
    fail_live("bounded capture storage exhausted");
  for (const auto &event : std::span{buffer}.first(count))
    events.push_back(event);
}

void submit_result(
    row &item, clock::time_point origin,
    std::expected<fl::flow_handle, fl::flow_error> result) noexcept {
  item.decision = elapsed(origin);

  if (result)
    item.handle = *result;
  else
    item.rejection = static_cast<unsigned>(result.error());
}

void validate_capture(input &fixture, sf::runtime_metrics const &metrics,
                      captured_trace const &trace, clock::time_point origin) {
  using enum sf::runtime_transition;

  unsigned submitted{}, accepted_count{}, rejected_count{};

  std::array<row *, 24> attempts{};

  for (auto &item : fixture.rows) {
    if (!item.submit)
      continue;

    require(item.attempt == submitted + 1, "attempt identity misordered");
    attempts[submitted++] = &item;
    accepted_count += item.handle.has_value();
    rejected_count += item.rejection.has_value();
    require(item.handle.has_value() != item.rejection.has_value(),
            "ambiguous offer disposition");
  }

  std::array<bool, 24> offered_seen{};

  for (const auto &event : trace.events) {
    require(event.owner_generation == metrics.owner_generation &&
                event.offer != 0 && event.offer <= submitted,
            "unknown traced runtime offer");
    auto &item = *attempts[event.offer - 1];

    if (event.transition != sf::runtime_transition::offered &&
        event.transition != rejected)
      require(item.handle && event.flow == *item.handle,
              "traced flow identity mismatch");

    const auto time =
        std::chrono::duration_cast<ns>(event.time - origin).count();
    switch (event.transition) {
    case sf::runtime_transition::offered:
      require(!offered_seen[event.offer - 1] && *item.submit <= time &&
                  time <= *item.decision,
              "duplicate or invalid traced attempt");
      offered_seen[event.offer - 1] = true;

      break;
    case accepted:
      require(!item.accept, "duplicate acceptance");
      item.accept = time;

      break;
    case rejected:
      require(!item.rejected && event.rejection &&
                  item.rejection == static_cast<unsigned>(*event.rejection) &&
                  *item.submit <= time && time <= *item.decision,
              "duplicate or mismatched rejection");
      item.rejected = time;

      break;
    case memory_released:
      require(!item.retire, "duplicate FLOW retirement");
      item.retire = time;

      break;
    case receiver_delivered:
      require(!item.delivery, "duplicate receiver delivery observation");
      item.delivery = time;

      break;
    default:
      break;
    }
  }

  for (const auto &item : fixture.rows)
    if (item.submit)
      require(offered_seen[item.attempt - 1] &&
                  (item.handle
                       ? (item.accept && item.finish && item.retire &&
                          item.delivery && *item.accept <= *item.retire &&
                          *item.retire <= *item.delivery &&
                          *item.delivery <= *item.finish)
                       : item.rejected.has_value()),
              "missing acceptance, delivery, retirement or rejection record");

  const auto &totals = metrics.offers;
  require(totals.offered == submitted && totals.accepted == accepted_count &&
              totals.rejected == rejected_count &&
              totals.delivered == accepted_count && totals.expired == 0 &&
              totals.validating == 0 && !totals.unfinished &&
              !metrics.active_flows && !metrics.managed_slot_occupied &&
              metrics.device.operations == 0 && metrics.device.bytes == 0,
          "final authoritative ledgers do not reconcile");
  require(std::ranges::all_of(metrics.trace_losses,
                              [](auto loss) { return loss == 0; }),
          "runtime trace lost records; capture is inconclusive");
}

void write_counts(sf::runtime_metrics const &metrics) {
  const auto &total = metrics.offers;
  std::cout << ",\"lost_records\":"
            << std::accumulate(metrics.trace_losses.begin(),
                               metrics.trace_losses.end(), 0ULL)
            << ",\"runtime_counts\":{\"offered\":" << total.offered
            << ",\"accepted\":" << total.accepted
            << ",\"rejected\":" << total.rejected
            << ",\"delivered\":" << total.delivered << '}';
}

void write_rows(input const &fixture) {
  if (!fixture.successor_format.empty()) {
    std::cout << ",\"input_witness\":{\"format\":\"" << fixture.successor_format
              << "\",\"cutoff_ns\":" << fixture.cutoff
              << ",\"seal_ns\":" << fixture.seal
              << ",\"timeout_control\":" << fixture.timeout_control
              << ",\"no_observers\":" << fixture.no_observers
              << ",\"count\":" << fixture.rows.size() << ",\"rows\":[";

    for (const auto &item : fixture.rows) {
      if (item.id != 0)
        std::cout << ',';

      std::cout << "{\"id\":" << item.id << ",\"offer_ns\":" << item.planned
                << ",\"kind\":\"" << item.kind
                << "\",\"argument\":" << item.argument
                << ",\"stop_ns\":" << item.planned_stop
                << ",\"pattern\":" << item.pattern << '}';
    }

    std::cout << "]}";
  }

  rusage usage{};
  require(::getrusage(RUSAGE_SELF, &usage) == 0,
          "could not sample pressure process usage");
  const auto micros = [](timeval time) {
    return time.tv_sec * 1'000'000LL + time.tv_usec;
  };
  std::cout << ",\"process_lifetime_usage\":{\"user_us\":"
            << micros(usage.ru_utime)
            << ",\"system_us\":" << micros(usage.ru_stime)
            << ",\"peak_rss_bytes\":" << usage.ru_maxrss * 1024LL
            << ",\"minor_faults\":" << usage.ru_minflt
            << ",\"major_faults\":" << usage.ru_majflt << "},\"events\":[";

  for (const auto &item : fixture.rows) {
    if (item.id != 0)
      std::cout << ',';

    std::cout << "{\"id\":" << item.id << ",\"status\":\""
              << (!item.submit     ? "unsubmitted"
                  : item.rejection ? "rejected"
                                   : "accepted")
              << '"';

    if (item.submit) {
      field("submit_ns", item.submit);
      field("decision_ns", item.decision);
    }

    if (item.arrival)
      field("arrival_ns", item.arrival);

    if (item.rejection)
      field("rejection_code", item.rejection);

    if (item.rejected)
      field("reject_ns", item.rejected);

    if (item.accept) {
      field("accept_ns", item.accept);
      field("finish_ns", item.finish);
    }

    if (item.retire)
      field("flow_retired_ns", item.retire);

    if (item.delivery)
      field("receiver_delivery_ns", item.delivery);

    if (item.seal_phase)
      std::cout << ",\"seal_phase\":\"" << item.seal_phase << '"';

    if (item.attempt)
      std::cout << ",\"runtime_offer\":" << item.attempt;

    std::cout << '}';
  }

  std::cout << "]}\n";
}
} // namespace pressure

int main(int argc, char **argv) {
  using namespace pressure;
  try {
    require(argc == 2 || argc == 3,
            "usage: sched-flow-pressure CPU [POLICY] < native-input");

    const std::string_view argument{argv[1]};

    int cpu{};
    const auto parsed = std::from_chars(argument.data(),
                                        argument.data() + argument.size(), cpu);
    require(parsed.ec == std::errc{} && parsed.ptr == argument.end() &&
                cpu >= 0,
            "invalid CPU number");

    auto fixture = read_input();

    if (argc == 3) {
      const std::string_view policy{argv[2]};
      fixture.alternate_policy =
          (fixture.mode == "cancel" && policy == "retirement-first") ||
          (fixture.mode == "memory" && policy == "keep-pages") ||
          (fixture.mode == "shutdown" && policy == "poll-quiescence");
      require(fixture.alternate_policy, "invalid pressure workload policy");
    }

    std::cout << std::boolalpha;

    if (fixture.mode == "cancel")
      cancellation(fixture, cpu);
    else if (fixture.mode == "memory")
      memory_ramp(fixture, cpu);
    else
      shutdown(fixture, cpu);
  } catch (std::exception const &error) {
    std::cerr << "sched-flow-pressure: " << error.what() << '\n';
    return 1;
  }

  return std::cout ? 0 : 1;
}

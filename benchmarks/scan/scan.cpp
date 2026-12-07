#include "../cpu-workloads/fixture.hpp"

#include <sched-flow/runtime.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>

namespace {
namespace sf = sched_flow;
namespace fl = sf::flow;
namespace mem = sf::memory;
using clock = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;

constexpr auto max_window = 5'000'000'000LL;
constexpr auto max_offers = 4096U;
constexpr auto max_elements = 4096U;
// 128 MiB source plus at most 64 MiB of independently verified output.
constexpr auto max_buffer = 32U * 1024U * 1024U;
constexpr sf::cpu::dispatch_options affine{2.0F, 1.0F};
constexpr sf::runtime_fixed_cpu_profile fixed_profile{
    {1'000'000, 1'000'000, 1'000'000, 1'000'000}, {514, 257, 64, 64}};
constexpr float unwritten = std::numeric_limits<float>::lowest();

void require(bool ok, char const *message) {
  if (!ok)
    throw std::runtime_error(message);
}

auto offset_from(clock::time_point origin) noexcept -> ns::rep {
  return std::chrono::duration_cast<ns>(clock::now() - origin).count();
}

// Producer and receiver write disjoint fields. Readers inspect them after join.
struct offer {
  ns::rep scheduled{};
  std::size_t offset{};
  clock::time_point origin{};
  std::optional<ns::rep> submit;
  std::optional<ns::rep> decision;
  std::optional<fl::flow_handle> accepted;
  std::optional<fl::flow_error> rejected;
  std::optional<ns::rep> finished;
  fl::flow_handle delivered;
  unsigned callbacks{};
  bool success{};
  std::optional<ns::rep> accept_time;
  std::optional<ns::rep> reject_time;
  std::optional<ns::rep> start_time;
  std::optional<ns::rep> end_time;
  std::optional<ns::rep> delivery_time;
};

struct fixture {
  ns::rep window{};
  std::uint64_t seed{};
  std::size_t elements{};
  std::size_t buffer{};
  std::vector<offer> offers;
};

auto read_fixture() -> fixture {
  fixture input;

  std::size_t count{};
  require(static_cast<bool>(std::cin >> input.window >> input.seed >>
                            input.elements >> input.buffer >> count) &&
              input.window > 0 && input.window <= max_window &&
              input.seed <= std::numeric_limits<std::uint32_t>::max() &&
              input.elements > 0 && input.elements <= max_elements &&
              input.buffer >= input.elements && input.buffer <= max_buffer &&
              count > 0 && count <= max_offers,
          "invalid scan fixture header");
  input.offers.resize(count);

  ns::rep previous = 0;

  for (std::size_t index = 0; index != count; ++index) {
    std::size_t id{};

    auto &item = input.offers[index];
    require(
        static_cast<bool>(std::cin >> id >> item.scheduled >> item.offset) &&
            id == index && previous <= item.scheduled &&
            item.scheduled < input.window &&
            item.offset <= input.buffer - input.elements,
        "invalid scan offer row");
    previous = item.scheduled;
  }

  std::string extra;
  require(!(std::cin >> extra) && std::cin.eof(), "extra scan input");

  return input;
}

auto retain(mem::root_account &account, mem::unit_slot &slot,
            std::span<float> values) -> mem::lease {
  auto bytes = std::as_writable_bytes(values);
  mem::reserve_request request{&slot, bytes, bytes.size(), alignof(float)};

  mem::reservation reserved;
  require(account.try_reserve(std::span{&request, 1}, std::span{&reserved, 1})
              .has_value(),
          "could not reserve fixture payload");

  return reserved.materialize();
}

struct reclamation {
  mem::reclamation_domain domain;
  reclamation() {
    require(domain.start({0, 1}).has_value(), "could not start reclamation");
  }
  ~reclamation() {
    if (!domain.finish())
      std::abort();
  }
};

struct capture {
  sf::runtime_metrics metrics;
  rusage before{};
  rusage after{};
  unsigned verified{};
  std::optional<std::uint64_t> prime_sum;
  std::array<std::uint64_t, 4> startup_credits{};
  std::size_t runtime_bytes{};
  std::size_t runtime_threads{};
};

auto replay(fixture &input, int cpu, bool defer_trace, std::string_view cache,
            std::size_t line_bytes, bool fixed) -> capture {
  std::vector<float> source(input.buffer);
  std::vector<float> output(input.offers.size() * input.elements, unwritten);

  for (std::size_t index = 0; index != source.size(); ++index) {
    // Keep the historical 24-bit input recipe for existing ledgers. Above
    // that bound use 25-bit half-integers: the inputs stay distinct and
    // 2*x+1 is an exactly representable binary32 integer.
    const auto word = index * 0x9E3779ULL + input.seed;
    if (input.buffer <= 0x1000000U)
      source[index] =
          static_cast<float>(static_cast<int>(word & 0xFFFFFFU) - 0x800000);
    else
      source[index] =
          0.5F *
          static_cast<float>(static_cast<int>(word & 0x1FFFFFFU) - 0x1000000);
  }

  const auto payload_bytes = (source.size() + output.size()) * sizeof(float);

  mem::root_account account;
  require(account.configure(payload_bytes, 1, 2).has_value(),
          "could not configure fixture account");
  mem::unit_slot input_slot(account), output_slot(account);
  auto from = retain(account, input_slot, source);
  auto to = retain(account, output_slot, output);
  const std::array bindings{fl::binding{&from, from.identity()},
                            fl::binding{&to, to.identity()}};

  reclamation cleanup;

  sf::runtime_control control;
  sf::runtime_config config{
      .agent_mode = sf::runtime_agent_mode::runtime_owned,
      .cpu = cpu,
      .authorized_threads = 3,
      .storage = {.account = &account, .reclamation = &cleanup.domain},
      .control = &control};
  const auto layout =
      fixed ? sf::runtime_requirements_fixed_cpu(config, fixed_profile)
            : sf::runtime_requirements(config);
  require(layout.has_value(), "invalid scan runtime configuration");

  void *allocation{};
  require(::posix_memalign(&allocation, layout->alignment, layout->bytes) == 0,
          "could not allocate runtime backing");
  const std::unique_ptr<void, decltype(&std::free)> backing(allocation,
                                                            &std::free);
  config.backing = {static_cast<std::byte *>(backing.get()), layout->bytes};

  auto owner = fixed ? sf::make_runtime_fixed_cpu(config, fixed_profile)
                     : sf::make_runtime(config);
  if (!owner) {
    const auto error = owner.error();

    throw std::runtime_error(
        "could not start runtime: cause=" +
        std::to_string(static_cast<unsigned>(error.cause)) +
        " field=" + std::to_string(static_cast<unsigned>(error.field)) +
        " native_status=" + std::to_string(error.native_status) +
        " provider_stage=" + std::to_string(error.provider_stage));
  }

  auto &runtime = **owner;

  const auto kernel = sf::cpu::register_kernel(runtime.vector_scheduler(), {});
  const auto startup = runtime.metrics();

  const auto generation = startup.owner_generation;

  capture result;

  if (!startup.cpu)
    throw std::runtime_error("missing scan startup CPU budget");

  result.startup_credits = startup.cpu->root_token_credits;
  result.runtime_bytes = layout->bytes;
  result.runtime_threads = layout->threads;

  if (cache != "legacy")
    result.prime_sum = cpu_fixture::prepare_cache(std::span{source},
                                                  cache == "cold", line_bytes);
  const bool usage_ok = ::getrusage(RUSAGE_SELF, &result.before) == 0;
  const auto origin = clock::now();

  const auto bytes = input.elements * sizeof(float);

  std::size_t submitted = 0;

  bool malformed_trace = false;
  const auto collect = [&] {
    using enum sf::runtime_transition;

    std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> buffer{};
    for (auto lane :
         {sf::runtime_trace_lane::submission, sf::runtime_trace_lane::cpu,
          sf::runtime_trace_lane::io}) {
      const auto count = runtime.drain_trace(lane, buffer);
      for (const auto &event : std::span{buffer}.first(count)) {
        // The fresh runtime numbers all try_submit calls 1..n. There is one
        // producer and it attempts ledger rows in order, without retrying.
        if (event.owner_generation != generation || event.offer == 0 ||
            event.offer > submitted) {
          malformed_trace = true;
          continue;
        }

        auto &item = input.offers[event.offer - 1];
        const auto time =
            std::chrono::duration_cast<ns>(event.time - origin).count();

        std::optional<ns::rep> *slot{};
        switch (event.transition) {
        case accepted:
          slot = &item.accept_time;

          break;
        case rejected:
          slot = &item.reject_time;
          malformed_trace |= event.rejection != item.rejected;

          break;
        case execution_started:
          slot = &item.start_time;

          break;
        case execution_ended:
          slot = &item.end_time;

          break;
        case receiver_delivered:
          slot = &item.delivery_time;

          break;
        default:
          continue;
        }

        malformed_trace |= slot->has_value();
        if (event.transition != rejected)
          malformed_trace |= !item.accepted || *item.accepted != event.flow;

        *slot = time;
      }
    }
  };

  if (kernel && usage_ok) {
    const std::array<sf::runtime_stage, 1> stages{
        sf::runtime_vector_stage{*kernel, 0, 1, {}, affine}};

    for (auto &item : input.offers) {
      const std::array ranges{fl::access{0, item.offset * sizeof(float), bytes},
                              fl::access{1, submitted * bytes, bytes,
                                         mem::access_mode::read_write}};
      const std::array nodes{fl::node{{fl::domain::cpu, 0, 0}, ranges}};

      item.origin = origin;

      const sf::runtime_flow_completion completion{
          &item,
          +[](void *context, sf::runtime_flow_result completed) noexcept {
            auto &job = *static_cast<offer *>(context);

            job.finished = offset_from(job.origin);
            ++job.callbacks;
            job.delivered = completed.identity;
            job.success =
                completed.nodes.size() == 1 &&
                completed.nodes.front().outcome == fl::outcome::success;
          }};

      std::this_thread::sleep_until(origin + ns{item.scheduled});

      const auto submit = offset_from(origin);
      if (submit >= input.window)
        break;

      item.submit = submit;

      auto accepted =
          runtime.try_submit({nodes, {}, bindings, {}}, stages, {}, completion);

      item.decision = offset_from(origin);

      if (accepted)
        item.accepted = *accepted;
      else
        item.rejected = accepted.error();

      ++submitted;

      if (!defer_trace)
        collect();
    }

    std::this_thread::sleep_until(origin + ns{input.window});
  }

  runtime.request_shutdown(sf::shutdown_mode::drain);
  const auto joined = runtime.join();
  const bool usage_after = ::getrusage(RUSAGE_SELF, &result.after) == 0;
  collect();

  result.metrics = runtime.metrics();

  require(joined == sf::runtime_join::joined, "runtime did not join");

  require(kernel.has_value(), "runtime did not certify split AVX2 affine");

  require(usage_ok && usage_after, "could not measure process resource use");

  require(!malformed_trace, "duplicate, unknown or mismatched runtime event");

  unsigned rejected = 0;

  for (std::size_t index = 0; index != input.offers.size(); ++index) {
    const auto &item = input.offers[index];

    require(!item.accepted || (item.callbacks == 1 && item.success &&
                               item.delivered == *item.accepted),
            "accepted scan did not deliver successful work exactly once");
    require(item.accepted || item.callbacks == 0,
            "unaccepted scan unexpectedly delivered work");
    require(!item.rejected ||
                *item.rejected == fl::flow_error::frontier_exhausted ||
                *item.rejected == fl::flow_error::contended,
            "scan rejected for a fixture or runtime error");
    rejected += item.rejected.has_value();
    result.verified += item.accepted.has_value();

    for (std::size_t element = 0; element != input.elements; ++element) {
      const auto expected = item.accepted
                                ? 2.0F * source[item.offset + element] + 1.0F
                                : unwritten;
      require(output[index * input.elements + element] == expected,
              "affine output differs from the reference");
    }
  }

  const auto &totals = result.metrics.offers;
  require(totals.offered == submitted && totals.rejected == rejected &&
              totals.accepted == result.verified &&
              totals.delivered == totals.accepted && totals.validating == 0 &&
              totals.expired == 0 && !totals.unfinished &&
              result.metrics.active_flows == 0 &&
              !result.metrics.managed_slot_occupied,
          "runtime counters do not reconcile after drain");

  return result;
}

void write_run(fixture const &input, int cpu, capture const &result,
               std::string_view cache, bool defer_trace, bool fixed,
               bool input_witness) {
  const auto &losses = result.metrics.trace_losses;
  const auto &totals = result.metrics.offers;

  const auto cpu_time = [](rusage const &usage) {
    return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1'000'000'000LL +
           (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1000LL;
  };
  std::cout
      << "{\"accounting\":\"authoritative-v1\",\"cpu\":" << cpu
      << ",\"lost_records\":"
      << std::accumulate(losses.begin(), losses.end(), 0ULL)
      << ",\"trace_losses\":{\"submission\":" << losses[0]
      << ",\"io\":" << losses[1] << ",\"cpu\":" << losses[2]
      << "},\"runtime_counts\":{\"offered\":" << totals.offered
      << ",\"accepted\":" << totals.accepted
      << ",\"rejected\":" << totals.rejected
      << ",\"delivered\":" << totals.delivered
      << "},\"resources\":{\"pre_serialization_cpu_ns\":"
      << cpu_time(result.after) - cpu_time(result.before)
      << ",\"peak_process_rss_bytes\":" << result.after.ru_maxrss * 1024
      << ",\"resident_payload_capacity_bytes\":"
      << (input.buffer + input.offers.size() * input.elements) * sizeof(float)
      << ",\"measurement_minor_faults\":"
      << result.after.ru_minflt - result.before.ru_minflt
      << ",\"measurement_major_faults\":"
      << result.after.ru_majflt - result.before.ru_majflt
      << "},\"work\":{\"kind\":\"split-avx2-affine-f32\",\"scale\":2,\"bias\":1"
      << ",\"bytes_read_per_scan\":" << input.elements * sizeof(float)
      << ",\"bytes_written_per_scan\":" << input.elements * sizeof(float)
      << ",\"verified_scans\":" << result.verified << '}';

  std::cout << ",\"policy\":{\"setting\":\"" << (fixed ? "fixed" : "observe")
            << "\",\"root_rate\":";
  if (fixed) {
    const auto &rate = fixed_profile.rate;

    std::cout << '[' << rate.read_lines << ',' << rate.write_work << ','
              << rate.irregular_accesses << ',' << rate.prefetch_requests
              << ']';
  } else {
    std::cout << "null";
  }

  std::cout << ",\"startup_root_credits\":[";
  for (std::size_t i = 0; i < result.startup_credits.size(); ++i)
    std::cout << (i == 0 ? "" : ",") << result.startup_credits[i];

  std::cout << "]},\"runtime_backing_bytes\":" << result.runtime_bytes
            << ",\"runtime_threads\":" << result.runtime_threads;
  if (result.prime_sum)
    std::cout << ",\"cache_preparation\":{\"mode\":\"" << cache
              << "\",\"prime_sum\":" << *result.prime_sum << '}';

  std::cout << ",\"deferred_trace_drain\":" << (defer_trace ? "true" : "false")
            << ",\"events\":[";

  for (std::size_t id = 0; id != input.offers.size(); ++id) {
    const auto &item = input.offers[id];
    if (id != 0)
      std::cout << ',';

    std::cout << "{\"id\":" << id << ",\"status\":\""
              << (item.accepted   ? "completed"
                  : item.rejected ? "rejected"
                                  : "unsubmitted")
              << '"';

    const auto field = [](char const *name, std::optional<ns::rep> value) {
      if (value)
        std::cout << ",\"" << name << "\":" << *value;
    };
    field("submit_ns", item.submit);
    field("decision_ns", item.decision);
    field("accept_ns", item.accept_time);
    field("reject_ns", item.reject_time);
    field("start_ns", item.start_time);
    field("end_ns", item.end_time);
    field("delivery_ns", item.delivery_time);
    field("finish_ns", item.finished);

    if (item.rejected)
      std::cout << ",\"rejection_code\":"
                << static_cast<unsigned>(*item.rejected);

    std::cout << '}';
  }

  std::cout << "]";
  if (input_witness) {
    std::cout << ",\"input_witness\":{\"format\":\"scan-input-v1\""
              << ",\"window_ns\":" << input.window << ",\"seed\":" << input.seed
              << ",\"elements\":" << input.elements
              << ",\"buffer_elements\":" << input.buffer
              << ",\"count\":" << input.offers.size() << ",\"offers\":[";

    for (std::size_t index = 0; index != input.offers.size(); ++index) {
      const auto &item = input.offers[index];
      std::cout << (index == 0 ? "" : ",") << "{\"id\":" << index
                << ",\"offer_ns\":" << item.scheduled
                << ",\"start_index\":" << item.offset << '}';
    }

    std::cout << "]}";
  }

  std::cout << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    if (argc == 2 && std::string_view{argv[1]} == "--validate-input") {
      const auto input = read_fixture();

      std::cout << "{\"buffer_elements\":" << input.buffer
                << ",\"max_buffer_elements\":" << max_buffer << "}\n";

      return std::cout ? 0 : 1;
    }

    require(argc >= 2,
            "usage: sched-flow-scan CPU [cold/warm LINE_BYTES] "
            "[--defer-trace-drain] [--fixed-admission] [--input-witness]");
    const bool has_cache = argc >= 3 && (std::string_view{argv[2]} == "cold" ||
                                         std::string_view{argv[2]} == "warm");
    require(!has_cache || argc >= 4, "missing scan cache line size");
    const std::string_view cache = has_cache ? argv[2] : "legacy";

    bool defer_trace{}, fixed{}, input_witness{};

    for (int i = has_cache ? 4 : 2; i < argc; ++i) {
      const std::string_view flag{argv[i]};
      if (flag == "--defer-trace-drain" && !defer_trace)
        defer_trace = true;
      else if (flag == "--fixed-admission" && !fixed)
        fixed = true;
      else if (flag == "--input-witness" && !input_witness)
        input_witness = true;
      else
        throw std::runtime_error("invalid scan option");
    }

    const std::string_view argument{argv[1]};

    int cpu{};
    const auto parsed = std::from_chars(argument.data(),
                                        argument.data() + argument.size(), cpu);
    require(parsed.ec == std::errc{} && parsed.ptr == argument.end() &&
                cpu >= 0,
            "invalid CPU number");

    unsigned line_bytes{};

    if (has_cache) {
      const std::string_view line{argv[3]};
      const auto end = std::to_address(line.end());
      const auto size =
          std::from_chars(std::to_address(line.begin()), end, line_bytes);
      require(size.ec == std::errc{} && size.ptr == end && line_bytes >= 4 &&
                  line_bytes <= 1024 && std::has_single_bit(line_bytes),
              "invalid scan cache line size");

      cpu_fixture::observations placement;
      require(placement.pin(cpu), "unable to pin scan cache preparation");
    }

    auto input = read_fixture();
    const auto result =
        replay(input, cpu, defer_trace, cache, line_bytes, fixed);
    write_run(input, cpu, result, cache, defer_trace, fixed, input_witness);
  } catch (std::exception const &error) {
    std::cerr << "sched-flow-scan: " << error.what() << '\n';
    return 1;
  }

  return std::cout ? 0 : 1;
}

#include "replay.hpp"
#include "storage_scratch.hpp"

#include <sched-flow/runtime.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <string>
#include <sys/mman.h>
#include <variant>

namespace replay {
namespace {
namespace sf = sched_flow;
namespace ex = sf::execution;
namespace mem = sf::memory;

using block = std::array<float, 1024>;
constexpr auto block_bytes = sizeof(block);
static_assert(block_bytes == 4096);
constexpr float unwritten = -1;
constexpr std::size_t empty = max_offers;
constexpr std::array lanes{sf::runtime_lane::io, sf::runtime_lane::cpu,
                           sf::runtime_lane::retirement};
constexpr std::array trace_lanes{sf::runtime_trace_lane::submission,
                                 sf::runtime_trace_lane::io,
                                 sf::runtime_trace_lane::cpu};
constexpr std::size_t max_trace = max_offers * 64;
constexpr std::array stage_names{"read", "transform", "write", "close"};

auto fixture_value(fixture const &input, std::size_t coordinate) -> float {
  return static_cast<float>((coordinate * 0x9E3779ULL + input.seed) &
                            0xFFFFFFU) /
         2.0F;
}

void check_block(block const &values, fixture const &input, std::size_t id,
                 bool written) {
  for (std::size_t index = 0; index != values.size(); ++index) {
    const auto expected =
        written ? 2 * fixture_value(input, id * values.size() + index) + 1
                : unwritten;
    require(values[index] == expected, "FILE output bytes did not match");
  }
}

struct arenas {
  alignas(64) block incoming{};
  alignas(64) block outgoing{};
  mem::root_account root;
  mem::arena read{root};
  mem::arena write{root};
  mem::reclamation_domain domain;
  std::uint64_t read_generation{};
  std::uint64_t write_generation{};

  arenas() {
    require(root.configure(2 * block_bytes, 64, 2).has_value() &&
                domain.start({2 * block_bytes, 2}).has_value(),
            "could not initialize FILE arena accounting");
    const mem::arena_descriptor layout{block_bytes, 64};
    auto from = domain.prepare(read, layout,
                               std::as_writable_bytes(std::span{incoming}));
    auto to = domain.prepare(write, layout,
                             std::as_writable_bytes(std::span{outgoing}));
    require(from && to, "could not prepare FILE arena backing");
    read_generation = from->generation;
    write_generation = to->generation;
  }

  auto retained() const -> std::size_t {
    auto usage = root.try_usage();
    require(usage && usage->retained <= 2 * block_bytes,
            "invalid retention sample");

    return usage->retained;
  }
};

struct detail {
  stamp start{absent};
  stamp callback{absent};
  stamp descriptor_check{absent};
  stamp output_return{absent};
  stamp readback{absent};
  std::size_t read_bytes{};
  std::optional<sf::file_transform_stage> failure_stage;
  bool sink_known{true};
  bool verified{};
};

using outcome = std::variant<sf::file_transform_result,
                             sf::file_transform_error, sf::runtime_error>;

struct receiver {
  using receiver_concept = ex::receiver_t;
  std::optional<outcome> *result;
  stamp *callback;
  fixture const *input;

  auto get_env() const noexcept -> ex::empty_env { return {}; }

  void set_value(sf::file_transform_result value) && noexcept {
    *callback = input->now();
    result->emplace(std::move(value));
  }
  void set_error(sf::file_transform_error error) && noexcept {
    *callback = input->now();
    result->emplace(error);
  }
  void set_error(sf::runtime_error error) && noexcept {
    *callback = input->now();
    result->emplace(error);
  }
};

using sender = decltype(std::declval<sf::runtime &>().transform_file({}));

struct operation {
  std::optional<outcome> result;
  ex::connect_result_t<sender, receiver> state;

  operation(sender work, detail &data, fixture const &input)
      : state(ex::connect(std::move(work),
                          receiver{&result, &data.callback, &input})) {}
};

struct observation {
  sf::runtime_trace_lane lane;
  sf::runtime_trace_event event;
};

void collect(sf::runtime &runtime, std::vector<observation> &records) {
  std::array<sf::runtime_trace_event, sf::runtime_trace_capacity> buffer;
  for (auto lane : trace_lanes) {
    const auto count = runtime.drain_trace(lane, buffer);

    require(count <= max_trace - records.size(), "FILE capture limit exceeded");
    for (auto const &event : std::span{buffer}.first(count))
      records.push_back({lane, event});
  }
}

void emit_trace(std::vector<observation> const &records, fixture const &input,
                std::vector<std::size_t> const &ids, std::uint64_t generation) {
  constexpr std::array transitions{"offered",
                                   "accepted",
                                   "rejected",
                                   "dependency_ready",
                                   "admission_eligible",
                                   "dispatched",
                                   "execution_started",
                                   "execution_ended",
                                   "native_committed",
                                   "native_result",
                                   "callback_retirement_started",
                                   "callback_retired",
                                   "node_terminal",
                                   "memory_released",
                                   "receiver_delivered",
                                   "skipped",
                                   "prefetch_changed"};

  std::cout << ",\"runtime_trace\":[";

  bool first = true;

  for (auto const &[lane, event] : records) {
    require(event.owner_generation == generation && event.offer > 0 &&
                event.offer <= ids.size(),
            "FILE trace has an unknown runtime offer");
    auto index = static_cast<std::size_t>(event.transition);
    require(index < transitions.size(), "unknown FILE trace transition");
    std::cout << (std::exchange(first, false) ? "{" : ",{")
              << "\"id\":" << ids[event.offer - 1]
              << ",\"runtime_offer\":" << event.offer
              << ",\"lane\":" << static_cast<unsigned>(lane) << ",\"event\":\""
              << transitions[index] << '"'
              << ",\"ns\":" << input.at(event.time);

    if (event.node) {
      require(*event.node < stage_names.size(), "unknown FILE node");
      std::cout << ",\"stage\":\"" << stage_names[*event.node] << '"';
    }

    if (event.request)
      std::cout << ",\"logical_request\":" << event.request->logical_id
                << ",\"native_request\":" << event.request->native_id;

    if (event.native_result)
      std::cout << ",\"result\":" << *event.native_result;

    if (event.outcome)
      std::cout << ",\"outcome\":" << static_cast<unsigned>(*event.outcome);

    if (event.file_error)
      std::cout << ",\"file_error\":" << event.file_error->value();

    if (event.queue_depth)
      std::cout << ",\"depth\":" << *event.queue_depth;

    if (event.stop != sf::io::stop_reason::none)
      std::cout << ",\"stop\":" << static_cast<unsigned>(event.stop);

    std::cout << '}';
  }

  std::cout << ']';
}
} // namespace

void file(fixture &input, bool wait_for_offer, bool retention_witness,
          char const *scratch_path) {
  std::optional<storage_fixture::scratch_directory> scratch;
  const auto temporary = [&](char const *name) -> int {
    try {
      if (!scratch_path)
        return ::memfd_create(name, MFD_CLOEXEC);
      if (!scratch)
        scratch.emplace(scratch_path);

      return scratch->anonymous_file();
    } catch (storage_fixture::unsupported const &error) {
      std::cerr << "io-workloads: " << error.what() << '\n';

      std::_Exit(77);
    } catch (std::exception const &error) {
      fail(error.what());
    }
  };
  descriptor source(temporary("sched-flow-file-source"));
  descriptor sink(temporary("sched-flow-file-sink"));

  const auto extent = static_cast<off_t>(input.offers.size() * block_bytes);
  require(source.get() >= 0 && sink.get() >= 0 &&
              ::ftruncate(source.get(), extent) == 0 &&
              ::ftruncate(sink.get(), extent) == 0,
          "could not prepare disposable regular files");

  block values, sentinel;
  sentinel.fill(unwritten);

  for (std::size_t id = 0; id != input.offers.size(); ++id) {
    for (std::size_t index = 0; index != values.size(); ++index)
      values[index] = fixture_value(input, id * values.size() + index);

    const auto offset = static_cast<off_t>(id * block_bytes);
    require(::pwrite(source.get(), values.data(), block_bytes, offset) ==
                    block_bytes &&
                ::pwrite(sink.get(), sentinel.data(), block_bytes, offset) ==
                    block_bytes,
            "could not populate disposable file fixtures");
  }

  if (scratch)
    require(::fsync(source.get()) == 0 && ::fsync(sink.get()) == 0,
            "could not flush initial hardware FILE fixtures");

  arenas memory;

  sf::runtime_control control;
  sf::runtime_config config{
      .agent_mode = sf::runtime_agent_mode::caller_driven,
      .cpu = input.cpu,
      .development_probe = true,
      .storage = {&memory.root, &memory.domain, &memory.read, &memory.write},
      .control = &control};
  auto layout = sf::runtime_requirements(config);
  require(layout.has_value(), "invalid FILE runtime requirements");

  void *allocation{};
  require(::posix_memalign(&allocation, layout->alignment, layout->bytes) == 0,
          "could not allocate FILE runtime backing");
  const std::unique_ptr<void, decltype(&std::free)> backing{allocation,
                                                            std::free};
  config.backing = {static_cast<std::byte *>(backing.get()), layout->bytes};

  auto owner = sf::make_runtime(config);
  if (!owner) {
    const auto error = owner.error();

    fail("FILE startup failed: cause=" +
         std::to_string(static_cast<unsigned>(error.cause)) +
         " field=" + std::to_string(static_cast<unsigned>(error.field)) +
         " native=" + std::to_string(error.native_status) +
         " stage=" + std::to_string(error.provider_stage));
  }

  auto &runtime = **owner;

  std::vector<detail> details(input.offers.size());

  std::vector<observation> records;
  records.reserve(max_trace);

  std::vector<std::size_t> runtime_ids;
  runtime_ids.reserve(input.offers.size());

  std::size_t peak_retained{};

  std::atomic<std::size_t> slot{empty};

  std::atomic<bool> producer_done{false};
  // One notification per occupied slot, plus an end-of-input notification.
  std::counting_semaphore<2> ready{0};

  std::size_t mailbox_acquires{}, mailbox_yields{};

  struct retention_sample {
    std::size_t id;
    stamp before;
    std::size_t bytes;
    stamp after;
  };

  std::vector<retention_sample> retention_samples;
  if (retention_witness)
    retention_samples.reserve(input.offers.size());

  input.origin = clock::now() + 10ms;

  stamp initial_before{}, initial_after{};

  std::size_t initial_bytes{};

  if (retention_witness) {
    initial_before = input.now();
    initial_bytes = memory.retained();
    initial_after = input.now();
  }

  std::jthread producer([&] {
    produce(input, [&](std::size_t id, offer &item) {
      auto available = empty;
      if (!slot.compare_exchange_strong(available, id,
                                        std::memory_order_release)) {
        item.error = EBUSY;
        item.reject = input.now();
      } else if (wait_for_offer) {
        ready.release();
      }
    });
    producer_done.store(true, std::memory_order_release);

    if (wait_for_offer)
      ready.release();
  });
  for (;;) {
    if (wait_for_offer) {
      require(ready.try_acquire_until(input.limit()),
              "FILE mailbox notification exceeded its drain bound");

      ++mailbox_acquires;
    }

    const bool done = producer_done.load(std::memory_order_acquire);

    const auto id = slot.load(std::memory_order_acquire);
    if (id == empty) {
      if (done)
        break;

      require(clock::now() < input.limit(),
              "FILE mailbox exceeded its drain bound");

      ++mailbox_yields;

      std::this_thread::yield();

      continue;
    }

    require(clock::now() < input.limit(),
            "FILE replay exceeded its drain bound");
    auto &item = input.offers[id];
    auto &data = details[id];
    descriptor from(::fcntl(source.get(), F_DUPFD_CLOEXEC, 0));
    descriptor to(::fcntl(sink.get(), F_DUPFD_CLOEXEC, 0));
    auto source_file = sf::runtime_file::inspect(from.get());

    auto output_file = sf::runtime_file::inspect(to.get());

    auto read = memory.read.try_reserve(memory.read_generation);
    auto write = memory.write.try_reserve(memory.write_generation);
    require(source_file && output_file && read && write,
            "could not prepare FILE offer");
    {
      const auto offset = id * block_bytes;
      operation work(runtime.transform_file({*source_file,
                                             *output_file,
                                             read->materialize(),
                                             write->materialize(),
                                             offset,
                                             offset,
                                             {2.0F, 1.0F},
                                             input.origin + ns{item.deadline}}),
                     data, input);

      if (retention_witness) {
        const auto before = input.now();

        const auto bytes = memory.retained();

        const auto after = input.now();
        retention_samples.push_back({id, before, bytes, after});
        peak_retained = std::max(peak_retained, bytes);
      } else {
        peak_retained = std::max(peak_retained, memory.retained());
      }

      runtime_ids.push_back(id);

      data.start = input.now();

      ex::start(work.state);
      if (work.result &&
          std::holds_alternative<sf::runtime_error>(*work.result)) {
        item.reject = data.callback;
        item.error =
            static_cast<int>(std::get<sf::runtime_error>(*work.result));
        require(::fcntl(from.get(), F_GETFD) >= 0 &&
                    ::fcntl(to.get(), F_GETFD) >= 0,
                "rejected FILE operation took descriptor ownership");
      } else {
        const auto read_fd = from.release();

        const auto write_fd = to.release();

        while (!work.result) {
          require(clock::now() < input.limit(),
                  "FILE operation did not retire");

          for (auto lane : lanes)
            static_cast<void>(runtime.drive(lane, 1));

          collect(runtime, records);
        }
        require(::fcntl(read_fd, F_GETFD) == -1 && errno == EBADF &&
                    ::fcntl(write_fd, F_GETFD) == -1 && errno == EBADF,
                "FILE descriptors survived terminal completion");
        data.descriptor_check = input.now();

        if (auto *result =
                std::get_if<sf::file_transform_result>(&*work.result)) {
          require(result->read.bytes == block_bytes &&
                      result->written.bytes == block_bytes &&
                      memory.write.owns(result->output) &&
                      result->output.bytes().size() == block_bytes,
                  "FILE confirmed transfer or lease did not match");
          std::ranges::copy(result->output.bytes(),
                            std::as_writable_bytes(std::span{values}).begin());
          check_block(values, input, id, true);

          data.read_bytes = result->read.bytes;
          item.confirmed = result->written.bytes;
          item.delivery = data.callback;

          result->output.reset();

          data.output_return = input.now();
        } else {
          auto const &failure =
              std::get<sf::file_transform_error>(*work.result);

          data.failure_stage = failure.stage;
          data.read_bytes = failure.read.bytes;
          item.confirmed = failure.written.bytes;

          const auto *error = std::get_if<sf::io::io_error>(&failure.cause);

          const auto *stop = std::get_if<sf::io::stop_reason>(&failure.cause);
          if ((error && error->stop == sf::io::stop_reason::deadline) ||
              (stop && *stop == sf::io::stop_reason::deadline))
            item.expire = data.callback;
          else
            item.failed = data.callback;
          if (error) {
            item.error = error->code.value();
            if (failure.stage == sf::file_transform_stage::read)
              data.read_bytes = error->confirmed_bytes;

            if (failure.stage == sf::file_transform_stage::write) {
              item.confirmed = error->confirmed_bytes;
              data.sink_known = error->effects == sf::io::effect_state::none;
            }
          }
        }
      }
    }
    require(memory.retained() == 0,
            "FILE arena charge survived operation and lease release");

    collect(runtime, records);

    slot.store(empty, std::memory_order_release);
  }
  producer.join();

  stamp final_before{}, final_after{};

  std::size_t final_bytes{};

  if (retention_witness) {
    final_before = input.now();
    final_bytes = memory.retained();
    final_after = input.now();
  }

  const auto shutdown = input.now();

  runtime.request_shutdown(sf::shutdown_mode::drain);

  std::array<bool, lanes.size()> retired{};
  while (!std::ranges::all_of(retired, std::identity{})) {
    require(clock::now() < input.limit(), "FILE runtime did not retire");

    for (std::size_t i = 0; i != lanes.size(); ++i)
      if (!retired[i])
        retired[i] =
            runtime.drive(lanes[i], 4) == sf::runtime_progress::retired;
  }

  require(runtime.join() == sf::runtime_join::joined,
          "FILE runtime did not join");

  const auto joined = input.now();

  collect(runtime, records);

  const auto metrics = runtime.metrics();

  require(memory.read.detach_returns() && memory.write.detach_returns() &&
              memory.domain.reclaim() == 2 &&
              memory.domain.finish().has_value(),
          "FILE arena reclamation did not retire");

  const auto reclaimed = input.now();

  const auto losses = metrics.trace_losses[0] + metrics.trace_losses[1] +
                      metrics.trace_losses[2];

  for (auto const &[lane, event] : records) {
    require(event.offer > 0 && event.offer <= runtime_ids.size(),
            "FILE trace has a missing offer mapping");
    if (event.transition == sf::runtime_transition::accepted) {
      auto &item = input.offers[runtime_ids[event.offer - 1]];

      require(item.accept == absent, "duplicate FILE acceptance");
      item.accept = input.at(event.time);
    }
  }

  require(losses == 0 && metrics.submission_producer_losses == 0,
          "FILE runtime trace loss; capture is inconclusive");

  std::size_t successes{}, accepted{};

  for (std::size_t id = 0; id != input.offers.size(); ++id) {
    auto const &item = input.offers[id];
    auto &data = details[id];

    accepted += item.accept != absent;
    successes += item.delivery != absent;

    if (!data.sink_known)
      continue; // An effectful failure must not be interpreted as unwritten.
    require(::pread(sink.get(), values.data(), block_bytes,
                    static_cast<off_t>(id * block_bytes)) == block_bytes,
            "FILE sink readback failed");
    check_block(values, input, id, item.confirmed == block_bytes);

    data.readback = input.now();
    data.verified = true;
  }

  require(metrics.offers.offered == runtime_ids.size() &&
              metrics.offers.accepted == accepted &&
              metrics.offers.rejected == runtime_ids.size() - accepted &&
              metrics.offers.delivered == accepted,
          "FILE runtime counts did not reconcile with the independent ledger");

  if (retention_witness) {
    std::cout
        << ",\"retention_witness\":{\"format\":\"file-retention-ceiling-v1\""
        << ",\"initial_before_ns\":" << initial_before
        << ",\"initial_after_ns\":" << initial_after
        << ",\"initial_bytes\":" << initial_bytes
        << ",\"final_before_ns\":" << final_before
        << ",\"final_after_ns\":" << final_after
        << ",\"final_bytes\":" << final_bytes << ",\"samples\":[";

    for (std::size_t i = 0; i != retention_samples.size(); ++i) {
      auto const &sample = retention_samples[i];
      std::cout << (i ? ",{\"id\":" : "{\"id\":") << sample.id
                << ",\"before_ns\":" << sample.before
                << ",\"after_ns\":" << sample.after
                << ",\"bytes\":" << sample.bytes << '}';
    }

    std::cout << "]}";
  }

  if (scratch)
    std::cout << ",\"storage_device\":\"" << scratch->device() << '"';

  std::cout << ",\"backend\":\""
            << (scratch ? "managed-hardware-buffered-file-avx2"
                        : "managed-buffered-file-avx2")
            << '"' << ",\"policy\":{\"setting\":\""
            << (wait_for_offer ? "wait-for-offer" : "yield-poll")
            << "\",\"acquires\":" << mailbox_acquires
            << ",\"yields\":" << mailbox_yields << '}'
            << ",\"mailbox_slots\":1,\"runtime_threads\":" << layout->threads
            << ",\"runtime_backing_bytes\":" << layout->bytes
            << ",\"scratch_file_bytes\":" << extent * 2
            << ",\"max_fixture_descriptors\":4,\"max_active_flows\":1"
            << ",\"arena_capacity_bytes\":" << 2 * block_bytes
            << ",\"peak_retained_bytes\":" << peak_retained
            << ",\"verified_writes\":" << successes
            << ",\"trace_losses\":" << losses
            << ",\"runtime_counts\":{\"offered\":" << metrics.offers.offered
            << ",\"accepted\":" << metrics.offers.accepted
            << ",\"rejected\":" << metrics.offers.rejected
            << ",\"delivered\":" << metrics.offers.delivered
            << "},\"file_stages\":[";

  for (std::size_t id = 0; id != details.size(); ++id) {
    auto const &data = details[id];
    std::cout << (id ? ",{" : "{") << "\"id\":" << id
              << ",\"readback_verified\":" << (data.verified ? "true" : "false")
              << ",\"confirmed_read_bytes\":" << data.read_bytes;
    field("start_ns", data.start);
    field("callback_ns", data.callback);
    field("descriptor_closed_observed_ns", data.descriptor_check);
    field("output_return_ns", data.output_return);
    field("readback_ns", data.readback);

    if (data.failure_stage)
      std::cout << ",\"failure_stage\":\""
                << stage_names[static_cast<std::size_t>(*data.failure_stage)]
                << '"';

    std::cout << '}';
  }

  std::cout << "],\"shutdown_ns\":" << shutdown << ",\"joined_ns\":" << joined
            << ",\"reclaimed_ns\":" << reclaimed;

  emit_trace(records, input, runtime_ids, metrics.owner_generation);
}
} // namespace replay

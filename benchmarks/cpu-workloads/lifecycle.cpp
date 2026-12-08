#include <sched-flow/execution.hpp>
#include <sched-flow/hosted.hpp>
#include <sched-flow/runtime.hpp>
#include <sched-flow/sync_wait.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <sched.h>
#include <span>
#include <stdexcept>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {
namespace sf = sched_flow;
namespace ex = sched_flow::execution;
using clock_type = std::chrono::steady_clock;
using ns = std::chrono::nanoseconds;
constexpr std::uint32_t affine_max_elements = 1U << 24;

auto number(std::string_view text) -> std::uint32_t {
  std::uint32_t value{};

  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size())
    throw std::invalid_argument("expected an unsigned integer");

  return value;
}

auto kernel(std::uint64_t value, std::uint32_t steps) noexcept
    -> std::uint64_t {
  for (std::uint32_t i = 0; i != steps; ++i) {
    value ^= value >> 12;
    value ^= value << 25;
    value ^= value >> 27;
    value *= 2685821657736338717ULL;
  }

  return value;
}

template <typename Execute>
auto batch(std::uint32_t count, Execute execute) -> std::uint64_t {
  std::uint64_t result = 0;
  for (std::uint32_t i = 0; i != count; ++i)
    result += execute(static_cast<std::uint64_t>(i) + 1);

  return result;
}

auto cpu_time() -> ns {
  rusage usage{};
  if (::getrusage(RUSAGE_SELF, &usage) != 0)
    throw std::runtime_error("getrusage failed");
  const auto nanos = [](timeval time) {
    return std::chrono::seconds{time.tv_sec} +
           std::chrono::microseconds{time.tv_usec};
  };

  return nanos(usage.ru_utime) + nanos(usage.ru_stime);
}

struct receiver {
  using receiver_concept = ex::receiver_t;

  std::uint64_t *result;
  bool *complete;

  auto get_env() const noexcept -> ex::empty_env { return {}; }

  void set_value(std::uint64_t value) && noexcept {
    *result = value;
    *complete = true;
  }
  void set_stopped() && noexcept { std::terminate(); }
};

struct stop_receiver {
  using receiver_concept = ex::receiver_t;

  struct environment {
    sched_flow::inplace_stop_token token;
    auto query(sched_flow::get_stop_token_t) const noexcept { return token; }
  };

  environment env;
  bool *stopped;

  auto get_env() const noexcept -> environment { return env; }
  void set_value() && noexcept { std::terminate(); }
  void set_stopped() && noexcept { *stopped = true; }
};

template <typename Sender, typename Drive>
auto complete_value(Sender &&source, Drive drive) -> std::uint64_t {
  std::uint64_t result{};

  bool complete = false;
  auto operation =
      ex::connect(std::forward<Sender>(source), receiver{&result, &complete});
  ex::start(operation);
  drive();
  if (!complete)
    throw std::runtime_error("sender did not complete");

  return result;
}

struct sample {
  ns wall;
  ns cpu;
  std::uint64_t checksum;
  std::uint64_t busy_retries{};
};

struct unsupported : std::runtime_error {
  using std::runtime_error::runtime_error;
};

template <typename Execute>
auto measure(std::uint32_t count, Execute execute) -> sample {
  const auto cpu_begin = cpu_time();

  const auto wall_begin = clock_type::now();
  const auto checksum = batch(count, execute);
  const auto wall_end = clock_type::now();

  return {std::chrono::duration_cast<ns>(wall_end - wall_begin),
          cpu_time() - cpu_begin, checksum};
}

template <typename Execute>
auto measure_scheduler(auto scheduler, std::uint32_t count, Execute execute)
    -> sample {
  std::uint64_t retries{};
  auto result = measure(count, [&](std::uint64_t seed) {
    clock_type::time_point deadline{};

    for (;;) {
      try {
        auto source = ex::then(ex::schedule(scheduler),
                               [=]() noexcept { return execute(seed); });

        return std::get<0>(
            sf::this_thread::sync_wait(std::move(source)).value());
      } catch (ex::fixed_pool_error error) {
        const auto now = clock_type::now();
        if (deadline == clock_type::time_point{})
          deadline = now + std::chrono::seconds{1};
        if (error != ex::fixed_pool_error::busy || now >= deadline)
          throw std::runtime_error(
              "managed lifecycle sender did not accept work");

        ++retries;

        std::this_thread::yield();
      }
    }
  });
  result.busy_retries = retries;

  return result;
}

struct reclamation_session {
  sf::memory::reclamation_domain domain;

  reclamation_session() {
    if (!domain.start({0, 1}))
      throw std::runtime_error("managed lifecycle reclamation setup failed");
  }

  ~reclamation_session() {
    if (!domain.finish())
      std::terminate();
  }
};

template <typename Execute> auto with_runtime(Execute execute) -> sample {
  const auto cpu = ::sched_getcpu();
  if (cpu < 0)
    throw unsupported("no effective CPU for managed scheduler");

  sf::memory::root_account account;
  if (!account.configure(4096, 1, 1))
    throw std::runtime_error("managed lifecycle storage setup failed");

  reclamation_session reclamation;

  sf::runtime_control control;
  sf::runtime_config config{
      .agent_mode = sf::runtime_agent_mode::runtime_owned,
      .cpu = cpu,
      .authorized_threads = 3,
      .development_probe = true,
      .storage = {.account = &account, .reclamation = &reclamation.domain},
      .control = &control};

  const auto layout = sf::runtime_requirements(config);
  if (!layout)
    throw unsupported("managed lifecycle runtime layout unavailable");

  void *allocation{};
  if (::posix_memalign(&allocation, layout->alignment, layout->bytes) != 0)
    throw std::runtime_error("managed lifecycle backing allocation failed");

  const std::unique_ptr<void, decltype(&std::free)> backing(allocation,
                                                            &std::free);
  config.backing = {static_cast<std::byte *>(backing.get()), layout->bytes};

  auto owner = sf::make_runtime(config);
  if (!owner) {
    const auto error = owner.error();
    if (error.cause == sf::initialization_failure::unsupported ||
        (error.cause == sf::initialization_failure::native_failure &&
         (error.native_status == EPERM || error.native_status == EACCES ||
          error.native_status == ENOSYS)))
      throw unsupported("managed lifecycle runtime provider unavailable");
    throw std::runtime_error("managed lifecycle runtime startup failed");
  }
  auto &runtime = **owner;

  sample result;
  try {
    result = execute(runtime);
  } catch (...) {
    runtime.request_shutdown(sf::shutdown_mode::cancel);

    if (runtime.join() != sf::runtime_join::joined)
      std::terminate();

    throw;
  }

  runtime.request_shutdown(sf::shutdown_mode::drain);

  if (runtime.join() != sf::runtime_join::joined)
    std::terminate();

  return result;
}

auto measure_affine(std::string_view path, std::uint32_t count,
                    std::uint32_t elements, std::uint32_t seed = 0) -> sample {
  if (!elements || elements > affine_max_elements)
    throw std::invalid_argument(
        "affine geometry exceeds the bounded element count");

  std::array buffers{std::vector<float>(elements),
                     std::vector<float>(elements)};
  for (std::uint32_t i = 0; i != elements; ++i)
    buffers[0][i] = static_cast<float>((i + seed) % 1024);

  const auto transform = [&](std::uint64_t turn) noexcept {
    const auto source = (turn - 1) % 2;
    std::ranges::transform(buffers[source], buffers[1 - source].begin(),
                           [](float value) { return value + 1.0F; });

    return turn;
  };
  const auto execute = [&](sf::runtime &runtime) {
    if (path == "affine-ts")
      return measure_scheduler(runtime.task_scheduler(), count, transform);

    auto scheduler = runtime.vector_scheduler();

    const auto handle = sf::cpu::register_kernel(scheduler, {});
    if (!handle)
      throw unsupported("registered affine kernel unavailable");

    namespace memory = sf::memory;

    memory::root_account root;

    const auto length = elements * sizeof(float);
    if (!root.configure(2 * length, 1, 2))
      throw std::runtime_error("cannot configure affine buffers");

    memory::unit_slot first(root), second(root);
    const std::array requests{
        memory::reserve_request{&first,
                                std::as_writable_bytes(std::span{buffers[0]}),
                                length, alignof(float)},
        memory::reserve_request{&second,
                                std::as_writable_bytes(std::span{buffers[1]}),
                                length, alignof(float)}};

    std::array<memory::reservation, 2> reservations;
    if (!root.try_reserve(requests, reservations))
      throw std::runtime_error("cannot reserve affine buffers");

    const std::array leases{reservations[0].materialize(),
                            reservations[1].materialize()};
    const std::array bindings{
        sf::cpu::kernel_bindings{
            memory::const_buffer_lease::slice(leases[0], 0, length).value(),
            leases[1]},
        sf::cpu::kernel_bindings{
            memory::const_buffer_lease::slice(leases[1], 0, length).value(),
            leases[0]}};

    std::uint64_t retries{};
    auto result = measure(count, [&](std::uint64_t turn) {
      clock_type::time_point deadline{};

      for (;;) {
        try {
          auto source =
              sf::cpu::dispatch(scheduler, *handle, bindings[(turn - 1) % 2],
                                {.scale = 1.0F, .bias = 1.0F});
          sf::this_thread::sync_wait(std::move(source)).value();

          return turn;
        } catch (sf::cpu::dispatch_error error) {
          const auto now = clock_type::now();
          if (deadline == clock_type::time_point{})
            deadline = now + std::chrono::seconds{1};
          if (error != sf::cpu::dispatch_error::busy || now >= deadline)
            throw std::runtime_error(
                "registered affine dispatch did not accept work");

          ++retries;

          std::this_thread::yield();
        }
      }
    });
    result.busy_retries = retries;

    return result;
  };
  auto result = path == "affine-direct" ? measure(count, transform)
                                        : with_runtime(execute);
  // Both outputs reflect consecutive iterations. Validate the entire buffers
  // outside timing, including the AVX2 tail.
  std::uint64_t checksum{};

  for (std::uint32_t i = 0; i != elements; ++i) {
    const auto value = (i + seed) % 1024 + count;
    if (buffers[count % 2][i] != static_cast<float>(value) ||
        (count > 1 &&
         buffers[1 - count % 2][i] != static_cast<float>(value - 1)))
      throw std::runtime_error("affine result differs from the reference");

    checksum += value;
  }

  result.checksum = checksum;

  return result;
}

auto measure_path(std::string_view path, std::uint32_t count,
                  std::uint32_t steps, std::uint32_t seed_offset = 0)
    -> sample {
  const auto direct = [steps, seed_offset](std::uint64_t seed) noexcept {
    return kernel(seed + seed_offset, steps);
  };

  const auto no_drive = []() noexcept {};

  const auto first = steps / 2;
  const auto second = steps - first;

  if (path == "direct")
    return measure(count, direct);
  if (path == "managed-ts" || path == "managed-ves")
    return with_runtime([&](sf::runtime &runtime) {
      return path == "managed-ves"
                 ? measure_scheduler(runtime.vector_scheduler(), count, direct)
                 : measure_scheduler(runtime.task_scheduler(), count, direct);
    });
  if (path == "inline") {
    return measure(count, [&](std::uint64_t seed) {
      return complete_value(ex::then(ex::just(seed), direct), no_drive);
    });
  }
  if (path == "dependency-chain") {
    return measure(count, [&](std::uint64_t seed) {
      auto source = ex::just(seed + seed_offset) |
                    ex::then([=](std::uint64_t value) noexcept {
                      return kernel(value, first);
                    }) |
                    ex::then([=](std::uint64_t value) noexcept {
                      return kernel(value, second);
                    });

      return complete_value(std::move(source), no_drive);
    });
  }
  if (path == "fan-in") {
    return measure(count, [&](std::uint64_t seed) {
      auto left = ex::then(
          ex::just(seed + seed_offset),
          [=](std::uint64_t value) noexcept { return kernel(value, first); });
      auto source =
          ex::when_all(std::move(left), ex::just(second)) |
          ex::then([](std::uint64_t value, std::uint32_t remaining) noexcept {
            return kernel(value, remaining);
          });

      return complete_value(std::move(source), no_drive);
    });
  }
  if (path == "bulk") {
    return measure(count, [&](std::uint64_t seed) {
      auto source = ex::just(seed + seed_offset) |
                    ex::bulk(2, [=](int index, std::uint64_t &value) noexcept {
                      value = kernel(value, index == 0 ? first : second);
                    });

      return complete_value(std::move(source), no_drive);
    });
  }
  if (path == "caller") {
    ex::manual_execution_context context;

    return measure(count, [&](std::uint64_t seed) {
      auto source = ex::then(ex::schedule(context.get_scheduler()),
                             [=]() noexcept { return direct(seed); });

      return complete_value(std::move(source), [&] {
        if (!context.run_one())
          throw std::runtime_error("caller-driven queue did not dispatch");
      });
    });
  }
  if (path == "cancel-queued") {
    if (steps != 0)
      throw std::invalid_argument(
          "queued cancellation requires zero useful work");

    ex::manual_execution_context context;

    return measure(count, [&](std::uint64_t seed) {
      sched_flow::inplace_stop_source source;

      bool stopped = false;
      auto operation =
          ex::connect(ex::schedule(context.get_scheduler()),
                      stop_receiver{{source.get_token()}, &stopped});
      ex::start(operation);

      if (!source.request_stop() || !context.run_one() || !stopped)
        throw std::runtime_error("queued cancellation did not deliver stop");

      return seed + seed_offset;
    });
  }
  if (path == "cross-thread") {
    ex::run_loop context;
    std::jthread worker([&] { context.run(); });
    try {
      const auto result = measure(count, [&](std::uint64_t seed) {
        auto source = ex::then(ex::schedule(context.get_static_scheduler()),
                               [=]() noexcept { return direct(seed); });

        return std::get<0>(
            sched_flow::this_thread::sync_wait(std::move(source)).value());
      });
      context.finish();

      return result;
    } catch (...) {
      context.finish();
      throw;
    }
  }

  throw std::invalid_argument("unknown execution path");
}

void calibrate(std::uint32_t target_ns, bool affine) {
  const auto logical_cpu = ::sched_getcpu();

  const std::uint32_t maximum_steps = affine ? affine_max_elements : 1U << 24;
  if (target_ns > 1'000'000 || (affine && target_ns == 0))
    throw std::invalid_argument("calibration target outside workload range");

  const auto count =
      target_ns == 0 ? 8192U
                     : std::max(32U, std::min(8192U, 8'000'000U / target_ns));
  std::uint32_t steps = target_ns == 0 ? 0 : 1;

  const auto evaluate = [&](std::uint32_t work) {
    return affine ? measure_affine("affine-direct", count, work)
                  : measure_path("direct", count, work);
  };
  auto result = evaluate(steps);

  std::uint32_t lower{};
  while (target_ns != 0 &&
         result.cpu.count() < std::int64_t{target_ns} * count &&
         steps < maximum_steps) {
    lower = steps;
    steps *= 2;
    result = evaluate(steps);
  }
  if (target_ns != 0 && result.cpu.count() > 0) {
    const auto desired = std::int64_t{target_ns} * count;
    auto distance = std::abs(result.cpu.count() - desired);

    auto upper = steps;
    for (unsigned attempt = 0;
         attempt != 10 && distance * 10 > desired && upper - lower > 1;
         ++attempt) {
      const auto trial_steps = lower + (upper - lower) / 2;

      const auto trial = evaluate(trial_steps);
      if (trial.cpu.count() < desired)
        lower = trial_steps;
      else
        upper = trial_steps;

      const auto error = std::abs(trial.cpu.count() - desired);
      if (error < distance) {
        steps = trial_steps;
        result = trial;
        distance = error;
      }
    }
  }

  std::cout << "{\"schema_version\":1,\"mode\":\"calibration\",\"target_ns\":"
            << target_ns << ",\"iterations\":" << steps << ",\"workload\":\""
            << (affine ? "affine-f32" : "scalar-recurrence") << '"'
            << ",\"sample_count\":" << count
            << ",\"logical_cpu\":" << logical_cpu
            << ",\"final_logical_cpu\":" << ::sched_getcpu()
            << ",\"cpu_ns\":" << result.cpu.count()
            << ",\"checksum\":" << result.checksum << "}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    const auto logical_cpu = ::sched_getcpu();

    if (argc == 3) {
      const auto mode = std::string_view(argv[1]);
      if (mode == "calibrate" || mode == "calibrate-affine") {
        calibrate(number(argv[2]), mode == "calibrate-affine");
        return 0;
      }
    }
    if (argc != 4 && !(argc == 6 && std::string_view(argv[4]) == "--seed"))
      throw std::invalid_argument("usage: lifecycle calibrate TARGET_NS or "
                                  "lifecycle PATH COUNT ITERATIONS [--seed N]");

    const auto path = std::string_view(argv[1]);
    const auto count = number(argv[2]);
    const auto steps = number(argv[3]);
    const auto seed = argc == 6 ? number(argv[5]) : 0U;

    if (count == 0 || count > 10'000'000 || steps > (1U << 24) ||
        std::uint64_t{count} * steps > (1ULL << 32))
      throw std::invalid_argument("workload exceeds execution bounds");

    const bool affine =
        path == "affine-direct" || path == "affine-ts" || path == "affine-ves";

    const auto result = affine ? measure_affine(path, count, steps, seed)
                               : measure_path(path, count, steps, seed);
    if (!affine) {
      const auto expected = batch(count, [=](std::uint64_t index) {
        return kernel(index + seed, steps);
      });
      if (result.checksum != expected)
        throw std::runtime_error("work checksum differs from reference");
    }

    std::cout << "{\"schema_version\":1,\"mode\":\"measurement\",\"path\":\""
              << path << "\",\"completed_operations\":"
              << (path == "cancel-queued" ? 0 : count)
              << ",\"stopped_operations\":"
              << (path == "cancel-queued" ? count : 0)
              << ",\"iterations\":" << steps << ",\"workload\":\""
              << (affine ? "affine-f32" : "scalar-recurrence") << '"'
              << ",\"seed\":" << seed << ",\"wall_ns\":" << result.wall.count()
              << ",\"process_cpu_ns\":" << result.cpu.count()
              << ",\"logical_cpu\":" << logical_cpu
              << ",\"final_logical_cpu\":" << ::sched_getcpu()
              << ",\"busy_retries\":" << result.busy_retries
              << ",\"checksum\":" << result.checksum << "}\n";
  } catch (unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

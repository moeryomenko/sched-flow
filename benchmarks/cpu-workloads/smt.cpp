#include "fixture.hpp"
#include "state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <memory>
#include <numeric>
#include <string_view>
#include <thread>

namespace sf = sched_flow;
namespace dev = sf::runtime_detail;
namespace kernels = sf::cpu::kernels;
namespace workers = sf::cpu::workers;
using trial_clock = cpu_fixture::clock;
using cpu_fixture::require;
using cpu_fixture::tick;

namespace {
constexpr unsigned offer_count = 8;
constexpr unsigned root_bytes = 4096;

auto now() noexcept -> tick {
  return cpu_fixture::since(trial_clock::time_point{});
}

auto number(char const *argument) -> int {
  const std::string_view input{argument};

  int result{};
  const auto [end, error] =
      std::from_chars(input.data(), input.data() + input.size(), result);
  require(error == std::errc{} && end == input.data() + input.size(),
          "expected integer configuration");

  return result;
}

void wait_for(auto predicate) {
  const auto deadline = trial_clock::now() + std::chrono::seconds(3);
  while (!predicate()) {
    require(trial_clock::now() < deadline, "integrated SMT trial stalled");

    std::this_thread::yield();
  }
}

struct barrier {
  std::atomic<bool> open{};

  sf::runtime *runtime{};

  ~barrier() {
    release();

    if (runtime) {
      runtime->request_shutdown(sf::shutdown_mode::drain);
      if (runtime->join() != sf::runtime_join::joined)
        std::terminate();
    }
  }

  void release() noexcept {
    open.store(true);
    open.notify_all();
  }
};

struct offer {
  barrier *gate{};
  std::array<float, kernels::affine_elements> input{}, output{};
  tick submit{}, decision{}, ended{}, finished{};
  std::atomic<tick> entered{};
  int cpu{-1};
  bool completed{};

  void publish(sf::runtime_control &control) {
    const workers::work item{
        {sf::cpu::admission::service_class::normal,
         kernels::maximum_charge,
         {}},
        workers::placement::vector,
        this,
        +[](void *context) noexcept {
          auto &self = *static_cast<offer *>(context);

          self.cpu = ::sched_getcpu();
          self.entered.store(now(), std::memory_order_release);
          self.gate->open.wait(false);
          const auto source = std::as_bytes(std::span{self.input});
          const auto destination =
              std::as_writable_bytes(std::span{self.output});
          kernels::affine_avx2(source, destination, {2.0F, 127.0F},
                               sf::cpu::store_mode::temporal);

          self.ended = now();
        },
        +[](void *context, workers::outcome outcome) noexcept {
          auto &self = *static_cast<offer *>(context);

          self.completed = outcome == workers::outcome::value;
          self.finished = now();
        }};

    submit = now();

    wait_for([&] {
      const auto status = dev::state::publish_pool(&control, item);
      require(status == workers::publication::accepted ||
                  status == workers::publication::busy,
              "integrated SMT offer was rejected");

      return status == workers::publication::accepted;
    });

    decision = now();
  }
};

struct replay_config {
  int primary;
  int peer;
  int coordinator;
  int permits;
};

void replay(replay_config config_values) {
  const auto [primary, peer, coordinator, permits] = config_values;
  require(permits == 1 || permits == 2, "expected one or two sibling permits");

  require(coordinator != primary && coordinator != peer,
          "coordinator must use a separate CPU");

  sf::memory::root_account root;

  sf::memory::reclamation_domain reclamation;

  sf::runtime_control control;

  require(root.configure(root_bytes, 64, 1).has_value(), "cannot create root");
  require(reclamation.start({root_bytes, 1}).has_value(),
          "cannot start reclaim");

  const auto finish_reclamation = [](sf::memory::reclamation_domain *domain) {
    if (!domain->finish())
      std::terminate();
  };

  const std::unique_ptr<sf::memory::reclamation_domain,
                        decltype(finish_reclamation)>
      reclaim{&reclamation};

  sf::runtime_config config{.agent_mode = sf::runtime_agent_mode::runtime_owned,
                            .cpu = primary,
                            .authorized_threads = 4,
                            .development_probe = true};

  const dev::development_smt_config trial{peer, static_cast<unsigned>(permits)};

  const auto layout = dev::development_smt_requirements(config, trial);
  if (!layout)
    throw cpu_fixture::unsupported("cannot certify requested runtime siblings");

  void *bytes{};
  require(::posix_memalign(&bytes, layout->alignment, layout->bytes) == 0,
          "cannot allocate runtime backing");
  const std::unique_ptr<void, decltype([](void *p) { std::free(p); })> memory{
      bytes};
  config.backing = {static_cast<std::byte *>(bytes), layout->bytes};
  config.storage = {&root, &reclamation};
  config.control = &control;

  std::array<offer, offer_count> offers;

  auto owner = dev::make_development_smt_runtime(config, trial);
  if (!owner) {
    const auto error = owner.error();
    if (error.cause == sf::initialization_failure::unsupported ||
        (error.field == sf::runtime_field::native_io &&
         (error.native_status == EPERM || error.native_status == EACCES ||
          error.native_status == ENOSYS || error.native_status == EOPNOTSUPP)))
      throw cpu_fixture::unsupported(
          "development runtime provider unavailable");
    throw std::runtime_error("cannot initialize the SMT development runtime");
  }
  barrier gate{.runtime = owner->operator->()};

  cpu_fixture::observations placement;
  require(placement.pin(coordinator), "cannot pin the trial coordinator");

  for (std::size_t id = 0; id != offers.size(); ++id) {
    auto &item = offers[id];

    item.gate = &gate;

    for (std::size_t index = 0; index != item.input.size(); ++index)
      item.input[index] = static_cast<float>((id + index) % 97);
  }
  for (auto &item : offers)
    item.publish(control);

  wait_for([&] {
    return std::ranges::count_if(offers, [](auto &item) {
             return item.entered.load(std::memory_order_acquire) != 0;
           }) == permits;
  });

  std::optional<dev::development_smt_usage> usage;

  wait_for([&] {
    return (usage = dev::observe_development_smt(*owner)).has_value();
  });
  if (!usage)
    throw std::runtime_error("saturation sample unavailable");

  const auto observed = *usage;

  const auto sampled = now();

  require(observed.active_permits == trial.permits &&
              observed.permit_limit == trial.permits,
          "saturated sibling permits were not observed");

  const auto released = now();

  gate.release();

  (*owner)->request_shutdown(sf::shutdown_mode::drain);
  require((*owner)->join() == sf::runtime_join::joined,
          "cannot drain SMT work");

  const auto joined = now();

  gate.runtime = nullptr;

  const auto drained = dev::observe_development_smt(*owner);
  if (!drained || drained->active_permits != 0)
    throw std::runtime_error("SMT permit failed to retire");

  owner = std::unexpected(sf::initialization_error{});

  require(control.idle(), "cannot retire fixture");

  placement.sample();
  placement.verify(coordinator);
  require(placement.verified, "coordinator lost its selected CPU");

  for (auto const &item : offers) {
    require(item.completed && (item.cpu == primary || item.cpu == peer),
            "vector work lost its selected CPU or completion");

    for (std::size_t index = 0; index != item.output.size(); ++index)
      require(item.output[index] == item.input[index] * 2.0F + 127.0F,
              "affine output check failed");
  }

  std::cout << "{\"primary_cpu\":" << observed.primary_cpu
            << ",\"sibling_cpu\":" << observed.sibling_cpu
            << ",\"permit_limit\":" << observed.permit_limit
            << ",\"active_permits\":" << observed.active_permits
            << ",\"drained_permits\":" << drained->active_permits
            << ",\"runtime_threads\":" << config.authorized_threads
            << ",\"runtime_backing_bytes\":" << layout->bytes
            << ",\"runtime_control_bytes\":" << layout->control_bytes
            << ",\"root_bytes\":" << root_bytes
            << ",\"elements\":" << kernels::affine_elements
            << ",\"sample_ns\":" << sampled << ",\"release_ns\":" << released
            << ",\"join_ns\":" << joined << ",\"coordinator\":";
  std::cout << std::boolalpha;

  cpu_fixture::print(placement);

  std::cout << ",\"events\":[";

  for (std::size_t id = 0; id != offers.size(); ++id) {
    const auto &item = offers[id];
    std::cout << (id ? "," : "") << "{\"id\":" << id << ",\"cpu\":" << item.cpu
              << ",\"submit_ns\":" << item.submit
              << ",\"decision_ns\":" << item.decision
              << ",\"enter_ns\":" << item.entered.load()
              << ",\"end_ns\":" << item.ended
              << ",\"finish_ns\":" << item.finished << ",\"sum\":"
              << static_cast<unsigned>(std::accumulate(item.output.begin(),
                                                       item.output.end(), 0.0F))
              << '}';
  }

  std::cout << "]}\n";
}
} // namespace

int main(int argc, char **argv) {
  try {
    require(argc == 5, "usage: smt-replay PRIMARY SIBLING COORDINATOR PERMITS");

    replay({.primary = number(argv[1]),
            .peer = number(argv[2]),
            .coordinator = number(argv[3]),
            .permits = number(argv[4])});
  } catch (cpu_fixture::unsupported const &error) {
    std::cerr << error.what() << '\n';
    return 77;
  } catch (std::exception const &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

#include "fixture.hpp"
#include "runtime-fixture.hpp"

#include <dlfcn.h>
#include <latch>
#include <thread>
#include <utility>

namespace {
using provider_test::check;
using provider_test::check_error;
using provider_test::completion;
using provider_test::plan;
namespace sf = sched_flow;
namespace fl = sf::flow;

struct module_owner {
  explicit module_owner(char const *path)
      : handle(::dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
    if (!handle) {
      std::fprintf(stderr, "dlopen: %s\n", ::dlerror());
      std::abort();
    }
    const auto query = reinterpret_cast<sched_flow_task_provider_query_v1_fn>(
        ::dlsym(handle, SCHED_FLOW_TASK_PROVIDER_QUERY_V1_SYMBOL));
    check(control.register_task(query).has_value());
  }

  auto try_unload() noexcept -> sf::provider_close {
    const auto result = control.try_close();
    if (result == sf::provider_close::closed)
      check(::dlclose(std::exchange(handle, nullptr)) == 0);
    return result;
  }

  void *handle;
  sf::provider_control control;
};

void module(sf::runtime &runtime, char const *path) {
  struct latches {
    std::latch entered{1};
    std::latch resume{1};
  } gate;
  fixture_context context{&gate, +[](void *pointer) noexcept {
                            auto &latches =
                                *static_cast<struct latches *>(pointer);
                            latches.entered.count_down();
                            latches.resume.wait();
                          }};
  module_owner owner(path);
  completion done{owner.control};

  {
    auto task = owner.control.acquire(&context);
    check(task.has_value());
    check(owner.try_unload() == sf::provider_close::busy);
    check(runtime.try_submit_provider_task(plan, *task, done.receiver())
              .has_value());
  }
  check(owner.try_unload() == sf::provider_close::busy);
  check(runtime.drive(sf::runtime_lane::io, 1) ==
        sf::runtime_progress::progress);
  std::thread coordinator([&] {
    gate.entered.wait();
    check(owner.try_unload() == sf::provider_close::busy);
    check(context.finalized == 0);
    gate.resume.count_down();
  });
  check(runtime.drive(sf::runtime_lane::cpu, 4) ==
        sf::runtime_progress::progress);
  coordinator.join();

  check(context.ran_after_wait == 1 && context.finalized == 0);
  check(owner.try_unload() == sf::provider_close::busy);
  done.drive(runtime);
  check(done.outcome == fl::outcome::success);
  check(context.finalized == 0);
  check(owner.try_unload() == sf::provider_close::closed);
  check_error(owner.control.acquire(), sf::provider_error::closed);
  check(owner.try_unload() == sf::provider_close::already_closed);
  check(context.finalized == 1);
}
} // namespace

int main(int argc, char **argv) {
  check(argc == 2);
  provider_test::with_runtime(
      [&](sf::runtime &runtime) { module(runtime, argv[1]); });
}

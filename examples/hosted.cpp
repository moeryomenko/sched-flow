#include <sched-flow/hosted.hpp>

#include <chrono>

namespace ex = sched_flow::execution;
using namespace std::chrono_literals;

struct count_completion {
  using receiver_concept = ex::receiver_t;

  int &completions;

  void set_value() && noexcept { ++completions; }
  void set_stopped() && noexcept {}
  void set_error(ex::manual_timer_error) && noexcept {}
};

int main() {
  int completions = 0;
  auto inline_work = ex::connect(ex::schedule(ex::inline_scheduler{}),
                                 count_completion{completions});
  ex::start(inline_work);

  ex::manual_execution_context manual;
  auto timer = ex::connect(manual.get_scheduler().schedule_after(5ms),
                           count_completion{completions});
  ex::start(timer);

  if (manual.run_one() || completions != 1 || !manual.advance_by(5ms) ||
      manual.run_some(1) != 1) {
    return 1;
  }

  ex::run_loop loop;
  // This form has no exception completion channel and works in STATIC.
  auto loop_work = ex::connect(ex::schedule(loop.get_static_scheduler()),
                               count_completion{completions});
  ex::start(loop_work);

  loop.finish();
  loop.run();

  return completions == 3 ? 0 : 1;
}

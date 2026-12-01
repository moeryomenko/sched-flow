#include <sched-flow/stop_token.hpp>

static_assert(sched_flow::stoppable_token<sched_flow::inplace_stop_token>);
static_assert(sched_flow::unstoppable_token<sched_flow::never_stop_token>);

int main() {
  sched_flow::inplace_stop_source source;
  const auto token = source.get_token();
  int calls = 0;
  auto notify = [&calls]() noexcept { ++calls; };
  sched_flow::stop_callback_for_t<decltype(source.get_token()),
                                  decltype(notify)>
      callback(token, notify);
  return source.request_stop() && token.stop_requested() && calls == 1 ? 0 : 1;
}

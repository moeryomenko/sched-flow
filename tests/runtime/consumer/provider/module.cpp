#include "fixture.hpp"

#include <sched-flow/provider.h>

namespace {
struct fixture_lifetime {
  fixture_context *context{};
  ~fixture_lifetime() {
    if (context)
      ++context->finalized;
  }
};

fixture_lifetime lifetime;
} // namespace

extern "C" {
static uint32_t run(void *context, uint32_t node_id) noexcept {
  auto &fixture = *static_cast<fixture_context *>(context);

  lifetime.context = &fixture;

  fixture.wait(fixture.gate);
  ++fixture.ran_after_wait;
  return node_id == 0 ? SCHED_FLOW_TASK_PROVIDER_SUCCESS
                      : SCHED_FLOW_TASK_PROVIDER_FAILED;
}
}

void const *sched_flow_task_provider_query_v1() noexcept {
  static constexpr sched_flow_task_provider_manifest_v1 manifest{
      SCHED_FLOW_TASK_PROVIDER_ABI_V1, sizeof(manifest), run};
  return &manifest;
}

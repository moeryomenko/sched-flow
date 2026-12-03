#include <sched-flow/provider.h>

static uint32_t run(void *context, uint32_t node_id) {
  uint32_t *state = context;
  ++state[0];
  return node_id == 0 ? state[1] : SCHED_FLOW_TASK_PROVIDER_FAILED;
}

void const *sched_flow_task_provider_query_v1(void) {
  static const sched_flow_task_provider_manifest_v1 manifest = {
      SCHED_FLOW_TASK_PROVIDER_ABI_V1, sizeof(manifest), run};
  return &manifest;
}

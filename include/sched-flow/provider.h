#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define SCHED_FLOW_PROVIDER_NOEXCEPT noexcept
#else
#define SCHED_FLOW_PROVIDER_NOEXCEPT
#endif

#define SCHED_FLOW_TASK_PROVIDER_QUERY_V1_SYMBOL                               \
  "sched_flow_task_provider_query_v1"
#define SCHED_FLOW_TASK_PROVIDER_ABI_V1 UINT32_C(1)
#define SCHED_FLOW_TASK_PROVIDER_SUCCESS UINT32_C(0)
#define SCHED_FLOW_TASK_PROVIDER_FAILED UINT32_C(1)
#define SCHED_FLOW_TASK_PROVIDER_STOPPED UINT32_C(2)

// Runs one bounded CPU task. The context is borrowed for this call.
typedef uint32_t (*sched_flow_task_provider_run_v1)(
    void *application_context, uint32_t node_id) SCHED_FLOW_PROVIDER_NOEXCEPT;

typedef struct sched_flow_task_provider_manifest_v1 {
  uint32_t abi_version;
  uint32_t struct_size; // Size in bytes; initialize with sizeof the manifest.
  sched_flow_task_provider_run_v1 run;
} sched_flow_task_provider_manifest_v1;

// Returns an immutable manifest or null. A non-null result must provide
// at least the two fixed header fields, even when reporting a short size.
typedef void const *(*sched_flow_task_provider_query_v1_fn)(void)
    SCHED_FLOW_PROVIDER_NOEXCEPT;
void const *
sched_flow_task_provider_query_v1(void) SCHED_FLOW_PROVIDER_NOEXCEPT;

#undef SCHED_FLOW_PROVIDER_NOEXCEPT
#ifdef __cplusplus
}
#endif

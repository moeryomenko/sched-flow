# Changelog

## Unreleased

- Add the relocatable `sched-flow` CMake package with the C++23
  `sched_flow::core` target, version header, and package manifests.
- Add `sched_flow::memory` for bounded, caller-backed root storage reservations
  and reuse-unit leases, including conservative one-hop imports across roots.
- Add the stop-token vocabulary and allocation-free in-place stop state
  in `<sched-flow/stop_token.hpp>`.
- Add the member-based sender/receiver leaf protocol in
  `<sched-flow/execution.hpp>`, including stable construction of immovable
  operation states, completion tags, and scheduler and signature checks.

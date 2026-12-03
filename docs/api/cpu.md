# Registered vector dispatch

Include `<sched-flow/cpu.hpp>` and link `sched_flow::cpu`
(`find_package(sched-flow CONFIG REQUIRED COMPONENTS cpu)`). The target
uses the same hosted task/vector worker fabric as `sched_flow::hosted`,
which also remains usable for this API. `schedule(vector_scheduler)`
still schedules arbitrary work.

## Worker placement and registration

Construct a `fixed_thread_pool` with
`execution::fixed_pool_placement::pinned_vector` to enable registration.
This placement is built on Linux x86-64 with the GCC or Clang GNU
frontend. Setup uses the constructing thread's effective affinity mask and
Linux `thread_siblings_list` topology. It selects one allowed logical CPU
per distinct physical core and pins **all** pool workers, including the
task view. Setup throws `std::runtime_error` if it cannot establish that
placement, including when the kernel affinity mask does not fit
`CPU_SETSIZE`. The portable pool continues to support both scheduler views
but cannot register an ISA-specific kernel.

Setup probes CPUID and XCR0 on each pinned worker and intersects their
capabilities. AVX2 requires AVX and OS-managed XMM/YMM state; the FMA
variant additionally requires FMA. The wide variant requires AVX2, FMA
(enabled by the Clang target), AVX-512F, and OS-managed opmask and ZMM state.
Keep the certified workers'
affinity, cpusets, online CPUs, topology, and execution capabilities
stable until join. Quiesce and rebuild the pool before changing those
settings. Affinity neither reserves cores nor excludes external SMT
sibling activity. The pool does not enable any intra-pool SMT pairing.

`register_kernel(vector_scheduler, kernel_manifest)` validates the
built-in version 1 combinations below. It returns an immutable,
copyable `kernel_handle`, or `kernel_error::invalid_manifest` (invalid
combination) or `kernel_error::unsupported` (uncertified ISA). Registration
does not allocate or block. It may run concurrently on a live pool.
Handles borrow the registering pool and may be used concurrently.
There is no automatic scalar fallback; a caller may separately submit
its own alternative through the task view.

| `kernel_kind` | `vector_isa` | `numerical_mode` | Extra settings |
|---|---|---|---|
| `affine_f32` | `avx2`, `avx512f` | `split` | `temporal` or `streaming`; no probe settings |
| `affine_f32` | `avx2_fma` | `fused` | Same as above |
| `probe_u32` | `avx2` | `split` (integer kernel) | `temporal`; 1–64 hops, 1–8 rounds per segment, at most the hop count; optional `prefetch_next` |

Affine writes `input * scale + bias` using `dispatch_options` (default
identity parameters). Split rounds the multiply and the add separately;
fused uses one FMA rounding. Each variant fixes round-to-nearest-even,
masks floating-point exceptions, preserves subnormals, and restores the
worker's previous MXCSR before yielding or retiring. There is no
reassociation, approximation, or reduction. Reproducibility is scoped to
one selected variant, supported platform and compiler build; NaN payload
identity across builds or variants is not promised.

Probe treats the input as a table of native `uint32_t` next indices, and
`starts` as one initial index for each output. It follows at most the
requested number of hops and writes the resulting index. A starting or
loaded index outside the table produces `UINT32_MAX` for that chain.
An operation interleaves up to eight chains and preserves their next
indices and leases across yields. It never waits for a prefetched address
to become cache-resident. `prefetch_next` requests L1-oriented read
prefetch (`T0`) for the next legal element of each live chain, at most once
per chain per round and never after the final hop.

## Bindings and completion

`dispatch(vector_scheduler, kernel_handle, kernel_bindings, dispatch_options)`
returns a lazy sender. It owns its lease values; `connect` copies them
into the immovable operation state and requires nonthrowing receiver
capture. Keep the pool alive through all uses of its schedulers, handles,
senders and operations. Keep memory identity records and backing alive
under the lease contract. Input must already be published by its producer
when the operation starts, including when it comes from a completed
receive slice. The leases protect lifetime and exact extent. Callers must
separately exclude concurrent writes to inputs and concurrent accesses to
outputs, including accesses through distinct mappings of the same memory.

- Use nonempty, 4-byte-aligned ranges whose sizes are multiples of 4.
  Supply native binary32 storage for affine and live native `uint32_t`
  elements for the probe table. No operation reads bytes outside the
  supplied ranges, even when a lease retains a larger parent allocation.
- Affine requires equal input/output byte lengths and an empty `starts`
  lease. Streaming also requires a 64-byte-aligned output and a
  whole number of 64-byte output cache lines. Choose it explicitly for
  write-only results when avoiding output-cache allocation is useful on
  the deployment; temporal is the default.
- Probe requires `starts` and output of equal length and a table of no
  more than `INT32_MAX` elements. The output must be writable and may not
  overlap either input (for affine, it may not overlap the input).

`start` validates the bindings and makes one bounded, non-waiting
publication attempt. Failure completes inline with `dispatch_error`;
`busy` may be retried by connecting a new operation. Already-requested stop
or closure found during publication completes inline with stopped. Value
completion is delivered on the vector view's worker. With an
`inplace_stop_token`, the worker checks the token at commit. For other
stoppable token types, the worker polls outside scheduler locks after
claiming a ready segment and revalidates admission before committing.
The worker also checks stop after commit before running and before
freezing the terminal outcome. A stop seen before admission consumes no
segment charge. A committed charge is retained even if the body is
skipped. Polling does not wake the pool or interrupt a tile. Once the
outcome is frozen, delivery
does not poll again. A stopped operation may have written a prefix of its
output; callers must only consume the entire result on value.
Operation leases and the queue entry are retired before invoking the
receiver. Receivers may run concurrently on different workers and may
destroy the completed operation.

Affine segments process at most 4,096 elements; tails write only the
remaining bytes. Each issuer of streaming stores executes a store fence
and compiler ordering before its segment settles, including between
tiles and before stop delivery. The fabric's mutex then publishes the
result; the receiver must synchronize separately with any other consumer.
The fence is not a storage-durability guarantee.

Both kernels use reserved queue backing and fixed operation-state
scratch. The internal admission ledger charges modeled read/write lines,
irregular accesses and prefetch requests for each segment in observe
mode. A continuation settles its permit before yielding and reacquires
admission in the same bounded queue slot. There are no general heap
allocations or capacity waits in the library's `connect`, `start` or
tile body. Hosted pool setup allocates backing and starts threads; this
is not an installed STATIC managed provider. The feature manifest lists
built ISA variants independently of a pool's certified capabilities.

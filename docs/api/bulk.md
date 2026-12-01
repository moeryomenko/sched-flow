# Policy-bearing bulk

Include `<sched-flow/ext/bulk.hpp>` and link `sched_flow::extensions` from
`find_package(sched-flow CONFIG REQUIRED COMPONENTS bulk)`. The optional
BULK module is enabled by default; configure the producer with
`-DSCHED_FLOW_ENABLE_BULK=OFF` to omit the component and its installed
header. The installed feature manifest lists the available forms and their
default execution and storage limits. The `extensions` component still
provides queues and cleanup when BULK is disabled.

The following objects and tag types are in `sched_flow::ext`. Each object
accepts `(predecessor, policy, shape, callable)`, or
`(policy, shape, callable)` to make a pipeable sender adaptor closure.

| Adaptor and tag | Callable arguments |
|---|---|
| `bulk`, `bulk_t` | `(index, values&...)` for each index |
| `bulk_chunked`, `bulk_chunked_t` | `(first, last, values&...)` for each half-open subrange |
| `bulk_unchunked`, `bulk_unchunked_t` | `(index, values&...)` as a separate unit of work for each index |

```cpp
namespace ex = sched_flow::execution;
namespace ext = sched_flow::ext;

auto work = ex::just(0U) |
            ext::bulk_chunked(std::execution::seq, 1000U,
                [](unsigned first, unsigned last, unsigned& count) noexcept {
                  count += last - first;
                });
```

The policy must be `std::execution::seq`, `unseq`, `par`, or `par_unseq`.
The policy permits invocation relationships; all four use the same serial,
increasing-index fallback on the predecessor's value completion agent.
No new agents or vector backend are selected. Do not rely on the fallback's
serial ordering when using an execution domain that customizes the adaptor.
In particular, a VES customization must arrange a registered kernel and
valid access and charge metadata. `par_unseq` alone does not register one.

Shape is an integral value. Successful execution covers `[0, shape)`
exactly once. Indices and boundaries are passed as values of the original
shape type, and checked boundaries never exceed the shape. A zero shape
calls the chunked callable once with `[0, 0)` in the fallback and makes no
indexed calls. A negative signed shape completes with
`bulk_shape_error::negative` after a successful predecessor and before any
invocation. [Core R10 bulk](fan.md) takes no policy and treats a negative
signed shape as an empty range. Both adaptors can appear in the same sender
pipeline.

## Capture, completion and stop

The adaptor owns decayed captures of the predecessor and the copy-constructible
callable, and stores the integral shape and policy by value. Passing lvalues
copies their captures; rvalues may move. Construction and connection can
throw if the operations they perform can throw, including capture and domain
customization. The immovable operation owns the callable and the connected
predecessor. `start` and completion are nonthrowing. Starting the operation
starts its predecessor.

For the receiver's effective environment, the fallback preserves all
predecessor completion signatures. The callable is invoked as an lvalue,
receives the original predecessor values as lvalues, and its result is
discarded. The adaptor makes no copies of the predecessor's completion
values. Successful completion forwards those values with their original
categories; observe the predecessor's lifetime rules for borrowed values.
Predecessor error and stopped completions propagate on their original
agents without running bulk.

Each possible predecessor value completion can also produce:

- `set_error(bulk_shape_error)` for a signed shape.
- `set_error(std::exception_ptr)` if invoking the callable for that
  completion can throw. The exception is the one thrown by that invocation.
- `set_stopped()` if the downstream environment supplies a token whose
  type is not statically unstoppable.

These added completions occur on the predecessor's value completion
agent. The sender forwards the predecessor's value completion-scheduler
attribute when available and omits error and stopped scheduler attributes.
The usual sender domain transformations apply. The library expression
decomposes into tag, `(policy, shape, callable)` tuple, and predecessor.

After checking the shape, the fallback polls stop before the first
invocation and after each chunk. If stop is observed, it sends stopped
only after the current chunk finishes and starts no further chunks. A
callable exception unwinds the failed invocation before error completion
and takes precedence over a concurrent stop. Effects of invocations that
started are not rolled back; the next chunk is never submitted after
stop is observed or after failure. The operation must remain alive through
terminal delivery; normal predecessor retirement rules still apply. The
fallback serializes accesses to its own state; callers must synchronize
shared state used by different operations or concurrent customizations.
It forwards child retirement to enclosing [scopes](scope.md) and
[resource cleanup](cleanup.md). On stop, a scoped `with_resource` waits
for the active chunk and its retained predecessor to retire before
releasing the resource; scope join waits for release.

## Resource and checked connection limits

The fallback uses at most one live chunk at a time and at most 256
elements per indexed or range chunk. The unchunked form uses one element
per work unit. Footprint is independent of the shape, with only the
connected predecessor, captures, receiver and local loop bounds; there is
no per-element allocation, scheduler admission, stop registration,
internal wait, or hidden allocator. Starting an inline predecessor may
run all work before `start` returns. Callable and predecessor resource use
is their own.

With exceptions disabled, all three adaptors require nonthrowing captures,
transforms, child connection and callable invocation for the actual types
and categories used. The existing
[checked core connection](static.md#checked-core-connection) can bind any
of these restricted forms into caller-supplied bytes. Its requirements
include the predecessor's supported checked storage; validation failures
consume no inputs and start no work. The BULK adaptor makes no allocator
query and acquires no fallback storage if the binding is rejected. This
documents a supported BULK combination outside the baseline STATIC
inventory.

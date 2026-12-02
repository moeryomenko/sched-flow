# Platform and lab inventory

Inventory date: 2026-12-01 UTC. This is a snapshot of the authorized
local Arch Linux x86-64 host and a validation plan for other profiles.
The contract is `specs/sched_flow.spec.md` §§1, 18, 23, 28, 32, 34,
SHA-256 `54ce8208cb7962ccc5edaa41596fb5bd7d3df36cf0053091bd9ec9449ba56669`.
No configuration below is certified. **Observed** means inventory or a small
standalone probe ran. **Unverified** means the required behavior was not
exercised. **Unavailable** means a required resource or toolchain was outside
the authorized lab for this run.

## Local host

| Item | Observed value |
|---|---|
| OS and kernel | Arch Linux rolling; `Linux 7.3.6-arch1-2 #1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000 x86_64`; Arch kernel package `linux 7.3.6.arch1-2`. |
| CPU | AMD Ryzen 7 7800X3D; family 25, model 97, stepping 2, microcode `0xa60120c`; one socket, eight physical cores, 16 logical CPUs. |
| Effective topology | CPUs `0-15` online, all allowed in the probe process's affinity; SMT `active=1`, `control=on`. Sibling pairs: `(0,8)`, `(1,9)`, `(2,10)`, `(3,11)`, `(4,12)`, `(5,13)`, `(6,14)`, `(7,15)`. L1d/L1i and L2 are per core and shared within a pair; the 96 MiB L3 spans `0-15`. |
| CPU capabilities and policy | Linux reports XSAVE, AVX, AVX2, FMA, AVX-512F/DQ/BW/VL. The probe process ran with `SCHED_OTHER`, priority 0. No per-worker ISA/OS-state or migration-domain validation, or sibling pairing, latency, throughput or thermal measurements. |
| Physical NIC | `enp8s0`, PCI `08:00.0`, Realtek RTL8125 2.5GbE `[10ec:8125]` rev `05`, ASRock subsystem `[1849:8125]`; in-tree `r8169`, module vermagic `7.3.6-arch1-2 SMP preempt mod_unload`, srcversion `7088064C41D799A845C256E`. `ethtool` was absent from `PATH`; firmware version and offload behavior are unverified. |
| liburing | pkg-config `2.15`, Arch package `2.15-1`, shared object `liburing.so.2.15`. `kernel.io_uring_disabled=0`, `kernel.io_uring_group=-1`. |
| Build tools | CMake and CTest `4.5.1` (CMake package `4.5.1-1`); Ninja `1.13.2`; pkg-config `3.0.11`. This supplies a host toolchain above the project's CMake 4.4 minimum. The pinned 4.4 patch release was not exercised. |
| GCC and Clang | GCC/G++ `16.2.1 20260810` (Arch `16.2.1+r23+gd564253eb6c8-1`); Clang/Clang++ `23.1.5` (Arch `23.1.5-1`). Both target `x86_64-pc-linux-gnu`. Both default to libstdc++ release 16 (`__GLIBCXX__=20260810`); the Clang `-stdlib=libc++` probe could not find `<version>`. |
| TLS candidates | OpenSSL CLI and linked library `4.1.0` (23 Oct 2026); the `default` provider was active in `openssl list -providers`. GnuTLS `3.8.14` is also present. These are installed candidates, with no Sched-Flow binding, trust-store validation, or handshake tested. |
| Resolver candidates | glibc `2.44` (Arch `2.44+r83+g625054f30f0e-1`), `hosts: mymachines files myhostname dns`, regular `/etc/resolv.conf` with one non-loopback nameserver entry. c-ares `1.34.9` is installed. No DNS query was sent and no resolver binding or behavior was validated. |

Inventory uses `uname -srmv`, `lscpu`, `lscpu -e=CPU,SOCKET,CORE,NODE,ONLINE`,
`taskset -pc $$`, `chrt -p $$`, CPU topology and cache sysfs, `lspci -nnk -s
08:00.0`, `modinfo`, `pacman -Q`, `pkg-config --modversion`, `getconf
GNU_LIBC_VERSION`, tool version commands, and local NSS/resolver and OpenSSL
metadata. Affinity and scheduling commands only read state.

On this host a standalone liburing program created a private ring with
`SINGLE_ISSUER | DEFER_TASKRUN | R_DISABLED` (`0x13040`), reported features
`0x3ffff` including `NODROP`, queried the registered opcode probe, enabled
the ring, and tore it down. The kernel advertised `READ`, `WRITE`, `CLOSE`,
`FSYNC`, `SEND`, `RECV`, `CONNECT`, `ACCEPT`, `POLL_ADD`, and `ASYNC_CANCEL`.
The inventory probe submitted no I/O SQEs. It preceded the A3 named tests;
it did not validate operations, deferred `GETEVENTS`, cancellation, or
ownership and retirement.

## Build and provider profile matrix

| Spec profile | Lab disposition and next validation |
|---|---|
| `R10-NC23`, `HOSTED`, `SCOPE`, `CLEANUP`, `TIME`, `MEMORY` | Required. Linux GCC and Clang are available. Standalone toolchain smoke only; run the protocol, corrections, hosted and memory suites when the implementation exists. R10-NC23 excludes coroutine interop and arbitrary aggregate decomposition beyond its documented opt-ins. |
| `CPU` | Required for integrated Linux. This host is a candidate for TS/VES experiments. Check per-worker ISA/OS state, portable dispatch and stable affinity or the capability intersection across the migration domain. Compare one pressure-sensitive VES segment per physical core with compatible TS sibling work, a parked sibling and an explicit throughput profile; measure before tuning. Count workers, I/O owners and retirement/management threads separately from active-work permits. Affinity does not reserve the core. |
| `IO`, `NET`, `LINUX-URING-7.3` | Required for integrated Linux. The [exact A3 x86-64 tuple](#polling-profile-qualification) is the named qualification fixture for the basic ring and installed FILE/NET paths. [Provider startup](../api/files.md#starting-and-driving-the-provider) requires live capabilities and checks the running identity when the caller supplies a pin. The integrated hardware fixtures and performance gates below still apply. |
| `BULK`, `QUEUE`, `ERASED`, `TRY-SCHEDULE` | Optional and unverified. Validate the selected policy-bearing bulk, bounded queue and erasure contracts independently; `TRY-SCHEDULE` additionally requires provider evidence for the entire signal-safe initiation contract. |
| `STATIC` | Optional restricted profile. The installed audit covers [the selected facilities and constraints](../api/static.md), including both managed runtime agent modes on the A3 tuple. |
| Compiler assistance | Optional and unverified. Clang and LLVM `23.1.5` are present; no pinned plugin build or semantic-manifest, cost-hint or flow-generation verification. |
| `TRANSPORT` | Optional and unverified. Installed TLS and resolver libraries are candidate inputs only. A controlled DNS/TLS lab with trust material, eligible/ineligible endpoints and stop/deadline cases is unavailable. Test authenticated default, hard requirement filtering, first eligible fully handshaken success, loser drain, typed unsupported errors, framing bounds and no silent downgrade or replay. |

### Optional io_uring profiles (§28)

Optional profiles stay disabled by default and require their own evidence:
build/interface prerequisites, runtime probe, exact tested versions and
supported combinations, accounting, event decoding, safe fallback and
conformance cases. Select fallback before native commitment or after a
documented no-effects failure and complete retirement.

| Feature | Evidence or remaining gate |
|---|---|
| Fixed files | Named A3 `sched-flow.uring-fixed-named` exercises real ring-local indices, replacement and tagged close. `consumer.linux-fixed-named` checks explicit startup and the relocated interface; deterministic retirement tests cover cancellation and failed updates. |
| Fixed buffers | Named A3 `sched-flow.uring-fixed-named` exercises `READ_FIXED` and `WRITE_FIXED` on bounded application leases, update and tagged release. The relocated consumer checks bounded reads and teardown; deterministic tests delay retirement CQEs and inject update failures. |
| Multishot receive | Persistent ownership, bounded delivery and final-event decode. |
| Incremental receive | Publication cursor, independent fragment budget and selected flag exclusions. |
| Receive bundles | Publication order rather than numeric IDs, wrap and partial last buffer. |
| Send bundles | Exact-version continuation/final-event and ownership proof for a finite frozen socket-exclusive batch. |
| Zero-copy send | Transfer order versus memory reuse, `F_MORE` even on error, notification decode/capacity and full cancellation drain. |
| Direct multishot accept | Bounded installation/cleanup generations, finite batches and stable peer metadata only after adoption. |
| Buffer-table cloning | Selected 6.12 whole-table clone into an empty destination, shared registration obligations and separate application ownership. |
| Minimum-wait batching | Functional probe on A3 only; no qualified latency/throughput comparison. |
| SQPOLL | Explicit FILE opt-in, requested idle 1 ms and one-CQE wait on A3. See the matrix below. |
| IOPOLL | A4 functional qualification on the specified guest NVMe fixture, via the named development probe. See the matrix below. |
| Hardware zero-copy receive | Compatible NIC, kernel, driver/firmware and configured queues with an authorized traffic fixture unavailable as a validated combination. The RTL8125 identity alone does not establish support. |
| Discard/device commands | The [A4 DEVICE guest test](../../tests/io/iopoll-vm/README.md#device-a4) grants 4,096 bytes at offset 4,194,304 on its exclusively opened, disposable 128 MiB regular-file-backed QEMU NVMe namespace. The private provider supports only typed `BLOCK_URING_CMD_DISCARD`; it enforces the caller's target generation and grant as well as the actual device's capacity, alignment and discard limit. The initial VM run read back zeros in that block and unchanged adjacent sentinels. This is VM functional evidence; no physical-device qualification or public API is claimed. |

### Polling profile qualification

The tested A3 tuple is x86-64 `7.3.6-arch1-2`,
`#1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000`, liburing `2.15`.
The [named FILE probes](../../src/io/uring/README.md#optional-profile-probes)
use process-owned regular files. Normal and SQPOLL rows run natively on
the XFS workspace; the IOPOLL rows run in the guest described below.
SQPOLL plus IOPOLL is rejected. These configurations cover FILE without
FIXED, DIRECT accept, or NET.

| FILE configuration | Fixture and disposition |
|---|---|
| Normal, one CQE | Baseline; flags `0x13040`, features `0x3ffff`. Tests transfer, durability, cancel and close. |
| SQPOLL, one CQE | Explicit opt-in; requested idle 1 ms, flags `0x10042`, features `0x3ffff`. Tests remote wake after idle, transfer, cancel, durability and close. Kernel fdinfo reported the submission thread and CPU counters separately from application CPU. |
| io-wq on normal or SQPOLL | Independent opt-in for requested `{2, 1}` (bounded, unbounded); ceilings read back from the kernel. This does not certify performance or a worker count under non-file loads. |
| Minimum wait `{4, 100 µs}` on normal or SQPOLL, with or without io-wq settings | Named functional tests exercise idle batching, near-deadline bypass and native progress. The normal-ring comparison retained 4/5, 5/5, and 3/5 usable pairs at 6k, 24k, and 96k offers/s. Producer lag invalidated three pairs; no performance claim. Probe only. |
| Separate FILE issuer (A5) | Named normal-ring opt-in; additional normal data ring and helper thread. The staged test exercises four real FILE CQEs and caller-side adoption during a native batch. The distinct retirement test holds the helper across stop, deadline, and close, then verifies dispatch before any repeat batch. These checks do not qualify release performance. |
| IOPOLL with normal companion, with/without batching and io-wq settings | All four named A4 guest rows passed polled read/write and payload verification, companion fence and close, committed stop/target drain without replay, and the configured `{2, 1}` io-wq ceiling readback where requested. Control flags `0x13040`, storage `0x11041`; both features `0x3ffff`. The earlier host XFS IOPOLL reads returned `EOPNOTSUPP`. Named development probe. |

The [A4 guest](../../tests/io/iopoll-vm/README.md) runs the exact A3 kernel
and liburing above, on QEMU 11.1.4 x86-64 q35/KVM with host CPU passthrough,
two vCPUs and 512 MiB RAM. Its emulated QEMU NVMe controller exposes up
to eight I/O queue pairs and uses the Linux `nvme` driver with
`poll_queues=1`. The only disk is a disposable 128 MiB raw image mounted
as ext4 on `/scratch`. This qualifies FILE functionality
on that guest fixture. This inventory records those results separately
from the capabilities checked by `start_polling` at runtime.

For another IOPOLL fixture, use an authorized, preallocated regular scratch
file (`O_DIRECT`, `STATX_DIOALIGN`) on a filesystem and storage path with
polled direct I/O support for **both reads and writes**. Record the mount,
block driver, device/firmware and poll-queue configuration. Test read/write,
cancellation drain, close and durability while the storage ring has requests
outstanding. A setup flag or
opcode probe alone proves none of the storage behavior. Test effective io-wq
ceilings separately for bounded and unbounded work on the provisioned issuer
and account for kernel threads as CPU interference.

A separate bounded native XFS capture applied 1 ns timer slack to the
producer thread alone. It retained 5/5, 5/5, and 4/5 usable pairs at the same
three rates. At 96k offers/s, batch seed 701 reached 347.949 µs producer-lag
p99 against the 250 µs limit; no replacement was run. At 24k offers/s, the
median across the five measured foreground offer-to-delivery p99 values
was 182.102 µs for one-CQE wait and 218.152 µs for batching. This capture
uses warmed one-byte reads and measures the application process. It leaves
the release workload matrix and kernel-worker interference unmeasured.

For batching, compare the kernel minimum-wait policy with the one-CQE wait
on the same ring family using the
[frozen benchmark procedure](../../benchmarks/README.md#measurement-and-decisions).
Predeclare sizes, nominal/near-knee/overload loads, stop and shutdown cases,
and absolute arrival schedules; use separate calibration and held-out traces
and at least five alternating fresh-process pairs per case and load. Capture
independently timestamped offers and authoritative native/control/retirement
events, including wake-to-delivery delay, pending work, loss and kernel-thread
CPU time. Apply the existing sample floors, producer-lag/trace-loss gates,
paired uncertainty and per-class progress/latency/cost criteria. Development
smoke runs do not establish a batching latency pass.

## Portable consumer configurations (§34)

The specification calls for `find_package(sched-flow CONFIG REQUIRED)` and
imported `sched_flow::` targets. A portable core consumer links
`sched_flow::core` and builds ordinary C++23 headers without Linux/x86-only
headers or liburing. Test `extensions`, `memory` and `io` with only their
documented public dependencies; keep `cpu`, `linux_uring`, `runtime` and
`transport` behind their declared build/profile boundaries. The integrated
Linux/x86-64 configuration keeps the default target portable across the
declared execution domain, with ISA-specific kernels in separate objects.

There was no project build or installed `sched-flow` package in this checkout.
The two observed rows below are standalone CMake configure/build/CTest smoke
runs with `cxx_std_23` and extensions disabled; both checked `std::expected`
including `transform`, exceptions and RTTI. Neither exercised `find_package`
or a Sched-Flow imported target.

| Configuration | Status |
|---|---|
| Linux x86-64, GCC 16.2.1 + libstdc++ 16, Ninja single-config Debug | Observed: configure and build succeeded, CTest 1/1. Portable GCC package test unverified. |
| Linux x86-64, Clang 23.1.5 + libstdc++ 16, Ninja Multi-Config Release | Observed: configure and build succeeded, CTest 1/1. Portable Clang package test unverified. |
| Linux Clang + libc++ | Unavailable: libc++ headers were not available to the local driver. |
| Windows x64, MSVC and Windows SDK, Visual Studio multi-config | Unavailable: native Windows/MSVC environment; the local `clang-cl` executable alone does not supply that configuration. |
| Linux AArch64 GCC or Clang with a target sysroot and runtime | Unavailable: authorized non-x86 runner and validated cross toolchain/sysroot. |
| Other non-Linux targets, e.g. macOS/AppleClang with SDK | Unavailable: authorized native runner/SDK. |

For each package row, stage the future install to a temporary prefix in the
authorized lab, move that prefix, and configure a fresh external consumer
using only the moved prefix. Build, link and run a minimal consumer; inspect
the imported targets for C++23, correct public includes/dependencies, and
absence of build-tree paths or first-party warning flags. For portable core,
exercise a build without Linux/x86 provider dependencies. Capture compiler,
standard library, ABI, exception/RTTI mode, optimization and enabled profiles
from the build manifest; for an integrated build include the exact tested
kernel/liburing, ISA/OS-state requirements, topology and numeric policy.
Record runtime topology, storage, admission, flow, I/O, stream, retirement,
observation and integrity settings with any validation result. The hosted
exception build and optional restricted static build have separate contracts;
template types carry no cross-compiler binary compatibility promise.

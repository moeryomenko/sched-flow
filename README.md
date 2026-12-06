# Sched-Flow

Sched-Flow is a C++23 scheduling library in development. The core package
provides the version header, build manifests, [stop-token support], the
[sender/receiver leaf protocol], and [caller-driven execution resources].
The full R10-NC23, HOSTED, and STATIC profiles are not implemented yet.

## Build, test, and install

Use CMake 4.4 or newer (the verified 4.4 patch release is 4.4.5), Ninja, and
a GCC or Clang toolchain with C++23 `std::expected`, exceptions, and RTTI.

```sh
cmake --preset gcc
cmake --build --preset gcc
ctest --preset gcc
cmake --install build/gcc --prefix "$PWD/build/prefix"
```

Use `clang` in place of `gcc` to select the Clang presets. To run configure,
build, tests and TGZ packaging together, use `cmake --workflow --preset gcc`
or `cmake --workflow --preset clang`. Select alternate toolchains and
generators through a local `CMakeUserPresets.json` or a separate build
directory.

The [optional Clang recipe analyzer](docs/compiler.md) generates checked
flow and built-in kernel descriptions from annotated C++23.

## Format C and C++ sources

Use Python 3 and [clang-wsl](https://github.com/moeryomenko/clang-wsl).
The formatting baseline uses `clang-wsl-format` 1.0.0 with LLVM 23.1.5.
The script looks for the formatter on `PATH` and then in `~/.local/bin`.
It reads the repository's `.clang-format` and `.clang-wsl` files.

```sh
cmake --preset clang -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
python3 tools/format-source.py write --build-dir build/clang examples/hosted.cpp
python3 tools/format-source.py check --build-dir build/clang examples/hosted.cpp
```

Pass paths relative to the repository root, or omit them to scan all tracked
`.c`, `.cpp`, `.h`, and `.hpp` files. Check mode reports formatting drift
and exits nonzero without editing sources. The formatter can fall back to
vertical whitespace only when LibFormat encounters a protected region.

For a full-tree run, configure with io_uring, transport, try-schedule,
and the Clang recipe analyzer enabled so the compilation database covers
those targets. Use the installed liburing version and the Clang CMake
package directory described in [the analyzer guide](docs/compiler.md).

```sh
cmake --preset clang -B build/format -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15 \
  -DSCHED_FLOW_ENABLE_TRANSPORT=ON -DSCHED_FLOW_ENABLE_TRY_SCHEDULE=ON \
  -DSCHED_FLOW_ENABLE_COMPILER=ON -DClang_DIR=/path/to/clang/cmake
cmake --build build/format --target sched-flow-compiler
tool=build/format/tools/compiler/sched-flow-compiler
manifest=build/format/package/features-selected.json
plans=build/format/format-recipes
mkdir -p "$plans/recipe" "$plans/ranges"
"$tool" generate tests/compiler/consumer/recipe.cpp "$manifest" "$plans/recipe"
"$tool" generate tests/compiler/consumer/ranges.cpp "$manifest" "$plans/ranges"
python3 tools/format-source.py check --build-dir build/format --recipe-include "$plans"
```

Use `write` with the same arguments to apply the formatting. Source files
from standalone builds can also use their own compilation database via an
additional `--build-dir`. CMake header templates (`.hpp.in`) contain
substitution tokens and are outside the formatter's input set.

## Consume the installed package

```cmake
cmake_minimum_required(VERSION 4.4)
project(example LANGUAGES CXX)

find_package(sched-flow CONFIG REQUIRED)
add_executable(example main.cpp)
target_link_libraries(example PRIVATE sched_flow::core)
```

Point `CMAKE_PREFIX_PATH` at the installation prefix when configuring the
consumer. The whole prefix may be moved; configure a fresh consumer with
the new path. If your chosen `CMAKE_INSTALL_LIBDIR` is outside CMake's
standard package search paths, set `sched-flow_DIR` to the installed
directory containing `sched-flow-config.cmake`.
`sched_flow::core` propagates C++23, the public include path, and the CMake
Threads target. It has no compiled objects.

For caller-backed root storage, request the `memory` component and link
`sched_flow::memory`. For [bounded managed flow frontiers], request the `flow`
component and link `sched_flow::flow`. For [portable I/O values], request the
`io` component and link `sched_flow::io`.
For native [Linux file transfers](docs/api/files.md), build with
`-DSCHED_FLOW_BUILD_URING=ON` and an exact `SCHED_FLOW_LIBURING_VERSION`,
then request the `linux_uring` component and link `sched_flow::linux_uring`.
Startup checks the running system's capabilities. An application can
optionally pin its running kernel's release and build.
The [local IOPOLL VM harness](tests/io/iopoll-vm/README.md) checks polled
direct reads and writes on an emulated NVMe disk.
On Linux x86-64, the same provider build includes the
[managed runtime](docs/api/runtime.md). Request the `runtime` component
and link `sched_flow::runtime` for application-declared FLOW plans,
the FILE → vector → FILE pipeline, and coordinated shutdown.
For [authenticated transport services](docs/api/transport.md), build with
`-DSCHED_FLOW_ENABLE_TRANSPORT=ON` and installed OpenSSL and c-ares. Request
the `transport` component and link `sched_flow::transport`.
For the [hosted fixed thread pool], request the `hosted` component and link
`sched_flow::hosted`.
For [registered vector dispatch](docs/api/cpu.md), request the `cpu`
component and link `sched_flow::cpu`, which uses the same hosted backend.
For [bounded queues], [environment and cleanup adaptors], and
[timers, races, and repetition], request the
`extensions` component and link `sched_flow::extensions`.
For [policy-bearing bulk], request the `bulk` component and link the same
target. Configure with `-DSCHED_FLOW_ENABLE_BULK=OFF` to omit the optional
BULK component.

`<sched-flow/version.hpp>` defines `SCHED_FLOW_VERSION` as a string and
`SCHED_FLOW_VERSION_MAJOR`, `SCHED_FLOW_VERSION_MINOR`, and
`SCHED_FLOW_VERSION_PATCH` as integer macros. Reading these constants has
no lifetime, threading, or error constraints.

After `find_package`, `sched-flow_FEATURE_MANIFEST` and
`sched-flow_TOOLCHAIN_MANIFEST` give the absolute paths of the installed
JSON manifests. The feature manifest lists installed targets and headers,
and identifies the scheduling profiles and modules actually enabled.
The toolchain manifest describes the producer. Its
C++23, exceptions, and RTTI checks cover the selected build type, including
an empty build type, or every configuration of a multi-config generator.
Consumers use their own toolchain and optimization settings.
No stable cross-compiler C++ ABI is promised.

Tests install the package, move the prefix, and then configure, build and run
an external consumer. This runtime test requires a native toolchain.
First-party tests use `-Wall -Wextra -Wpedantic` with GNU-style drivers and
`/W4` with MSVC-style drivers, with warnings treated as errors.

[stop-token support]: docs/api/stop_token.md
[sender/receiver leaf protocol]: docs/api/execution.md
[environment and cleanup adaptors]: docs/api/cleanup.md
[bounded managed flow frontiers]: docs/api/flow.md
[caller-driven execution resources]: docs/api/hosted.md
[portable I/O values]: docs/api/io.md
[hosted fixed thread pool]: docs/api/hosted.md#fixed-thread-pool
[bounded queues]: docs/api/queue.md
[timers, races, and repetition]: docs/api/time.md
[policy-bearing bulk]: docs/api/bulk.md

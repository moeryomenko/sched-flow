# Optional Clang recipe analyzer

`sched-flow-compiler` is a build-time Clang LibTooling executable for the
finite caller-backed [FLOW](api/flow.md) DAG and [built-in vector kernel
manifests](api/cpu.md). It is off by default. The portable package and its
explicit C++ descriptions need no Clang or LLVM dependencies.

## Build and run

Use native Linux x86-64, Clang C/C++ and installed Clang/LLVM development
packages at **23.1.5**. Select the Clang package explicitly (`Clang_DIR`
contains `ClangConfig.cmake`). This option uses the installed CMake packages
and does not download tools. See
[LibTooling](https://clang.llvm.org/docs/LibTooling.html) for the standalone
frontend interface. No loadable plugin is required.
LLVM/Clang is distributed under the
[Apache License 2.0 with LLVM exceptions](https://llvm.org/LICENSE.txt).

```sh
cmake --preset clang -DSCHED_FLOW_ENABLE_COMPILER=ON \
  -DCMAKE_C_COMPILER=clang -DClang_DIR=/path/to/lib/cmake/clang
cmake --build --preset clang
ctest --preset clang -L compiler

cmake -E make_directory build/recipe
build/clang/tools/compiler/sched-flow-compiler generate \
  tests/compiler/consumer/recipe.cpp build/clang/package/features.json build/recipe
build/clang/tools/compiler/sched-flow-compiler check \
  tests/compiler/consumer/recipe.cpp build/clang/package/features.json build/recipe
```

In a consumer, pass the feature manifest from the selected installation
(`sched-flow_FEATURE_MANIFEST`). The tool checks the package, flow, kernel and
cost-model schemas. `generate` writes `plan.hpp` and `manifest.json` to an
existing directory; use one output directory per recipe, with a single
writer. `check` reanalyzes the recipe and compares both files exactly. A
changed source, incompatible schema, mismatched manifest/header or edited
evidence fails the check. Make this check a prerequisite of building any
consumer that will use that recipe; do not activate a stale artifact. The
[installed-consumer fixture](../tests/compiler/consumer/CMakeLists.txt)
shows both the generation rule and the check.

`plan.hpp` uses only ordinary package headers. Its
`sched_flow_generated::recipe_NAME` namespace uses the declared flow name,
which must be unique among recipes used in the program. Call `describe(bindings,
future)` to get a `flow::description` and pass it to `root_gate::try_accept`
with ordinary caller backing. Generated `node_<name>` constants are indices
into the description. At a stage boundary, pass the byte ranges returned by
`stage::bytes`/`stage::writable_bytes` to the corresponding declared
parameters in order, and finish the stage after the last borrow. The gate
still validates allocation owner, generation, authorized byte extents,
conflicting accesses, and routes. A generated `kernel_<name>` is an ordinary
`cpu::kernel_manifest`; `register_kernel` still validates actual pool/ISA
eligibility before `dispatch`. The analyzer neither certifies a worker nor
registers a new kernel implementation.

## Annotation schema 1

Provide a standalone C++23 translation unit with no includes, macro
definitions, preprocessing directives or backslashes (which can splice
source lines). The analyzer accepts only file-scope
functions, with explicit task definitions and optional auxiliary declarations.
Use Clang `[[clang::annotate("…")]]` attributes, with these semicolon-separated
fields:

| Declaration | Annotation text |
|---|---|
| Exactly one parameterless `void` flow descriptor declaration | `sched-flow:flow;NAME` |
| `noexcept` leaf function definition | `sched-flow:task;NAME;DOMAIN;CLASS;TARGET;STAGE;1` |
| Task definition, repeatable | `sched-flow:after;PREDECESSOR;POLICY` |
| Task pointer parameter | `sched-flow:read;RESOURCE;OFFSET;LENGTH;borrow` or `sched-flow:write;RESOURCE;OFFSET;LENGTH;borrow` |
| Known blocking function declaration | `sched-flow:blocking` |
| Parameterless `void` declaration (descriptor only) | `sched-flow:kernel;NAME;KIND;ISA;NUMERICAL;STORES;HOPS;ROUNDS;PREFETCH` |

- Names begin with an ASCII letter; remaining characters may be ASCII
  letters, digits or underscores. Task names and kernel names are unique in
  their respective sets. Task IDs follow declaration order.
- `DOMAIN` is `cpu`, `io` or `control`; `CLASS` and `TARGET` are decimal
  route IDs; `STAGE` is `useful` or `cleanup`. The expansion bound is exactly
  one stage per task definition, with at most 128 nodes. `POLICY` is
  `require_success` or `after_terminal`.
- `RESOURCE` is a decimal index into live bindings followed by future
  reservations. `OFFSET` and nonzero `LENGTH` are decimal byte counts and
  their sum must fit in an unsigned 32-bit value. These are fixed range
  declarations; dynamic extents and ownership transfer are outside schema 1.
  The pointer is to the first byte of that range, so subscripts are relative
  to the range, not to the underlying allocation.
- Protected task bodies consist of simple assignments to declared
  read/write byte parameters and returns. RHS values are integer literals
  or permitted byte loads. The only parameter types are `unsigned char
  const *` for `read` and `unsigned char *` for `write`. Subscripting must
  use a nonnegative integer literal within the annotated length. Functions
  return `void` or `unsigned char` by value. Calls, pointer escape, undeclared
  memory, and loops are rejected. The compiler does not rewrite calls,
  launch tasks, or move effects between stages.
- Distinct symbols may alias. If an unordered pair of tasks has a potential
  write conflict, add a semantic edge or use an explicit C++ description
  with runtime-validated bindings. Same-symbol nonoverlapping ranges and
  read/read uses are allowed. Potentially conflicting parameter pairs
  within a single task are rejected. Dependencies must be acyclic.
- Kernel descriptors name an existing [kernel/ISA/numerical
  combination](api/cpu.md#bindings-and-completion) built into the selected
  package. `PREFETCH` is `true` or `false`. A descriptor does not define or
  compile the built-in kernel.

## Evidence boundary

The recipe manifest records the analyzer and frontend versions, source
SHA-256, C++ dialect, target CPU, frontend features and ABI, optimization flags,
declarations, and compatibility versions. The frontend invocation is fixed:
C++23, `--target=x86_64-unknown-linux-gnu -march=x86-64 -nostdinc -O2
-ffp-contract=off -pedantic-errors -Werror -Wdate-time`. Compile the task
bodies from the checked source with the same dialect, target and code
generation flags. The check covers source bytes and generated metadata,
not linked object code or separate caller code.

Evidence is `compiler_local` and `empirical_cost` is always null. This tool
does not run LLVM IR analysis, produce cost hints, measure hardware, verify
external calls, or prove race freedom for the consumer. Measurements, if
collected separately, remain empirical and belong with their measured
code, compiler configuration and hardware identities. The installed
feature manifest reports whether the producer built the analyzer; the
executable is a separate build tool and is not installed with the runtime.

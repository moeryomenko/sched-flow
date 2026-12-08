# Compiler experiments

The compiler build driver uses the checked-in Clang preset and creates
its own runtime build, install prefix, and benchmark build. Each
manifest identifies the actual toolchain, source digest, flags,
archive and binary digests, and compilation database.

```sh
python3 -B benchmarks/cpu-workloads/compiler_build.py \
  --variant baseline --out /tmp/flow-compiler-baseline
python3 -B benchmarks/cpu-workloads/compiler_build.py \
  --variant thinlto --out /tmp/flow-compiler-thinlto
```

Other variants are `full-lto`, `pgo-instrument`, and `pgo-use`.
The ISA-specific objects retain their target-local isolation flags.
Use the same Clang and LLD for both arms. The existing default
runtime and package builds are separate from these experimental prefixes.

Train the instrumented build with a separate cohort and retain the
merged profile digest.

```sh
python3 -B benchmarks/paired-score/compiler_experiment.py train \
  /tmp/flow-compiler-instrument/build-manifest.json \
  --manifest-sha256 "$instrument_manifest_sha256" --out /tmp/flow-pgo-training
python3 -B benchmarks/cpu-workloads/compiler_build.py \
  --variant pgo-use --profile /tmp/flow-pgo-training/training.profdata \
  --profile-sha256 "$profile_sha256" --out /tmp/flow-compiler-pgo
```

The evaluation runner verifies both build manifests have the same
source and toolchain. New source pins include shared adapter CMake
inputs. The archived experiments used an earlier pin that omitted
those two inputs. The build did not enable the optional release
binding that uses the generated adapter source. The runner checks
each pair's useful-work checksum,
alternates the ordering, and measures throughput and CPU cost.
For a PGO candidate supply the exact training receipt and digest to
verify profile provenance and independent seeds.

```sh
python3 -B benchmarks/paired-score/compiler_experiment.py measure \
  --baseline /tmp/flow-compiler-baseline/build-manifest.json \
  --baseline-sha256 "$baseline_manifest_sha256" \
  --candidate /tmp/flow-compiler-thinlto/build-manifest.json \
  --candidate-sha256 "$candidate_manifest_sha256" \
  --path managed-ts --count 2048 --steps 32 --repetitions 8 \
  --out /tmp/flow-compiler-measure
```

All build, training and measurement commands use the same host lock.
Training records are diagnostic only.

Use the diagnostics driver to archive the lifecycle binary's section
sizes, selected symbol sizes and disassembly, plus an LLVM MCA model
of the AVX2 affine multiply-add-store body.

```sh
python3 -B benchmarks/paired-score/compiler_diagnostics.py \
  /tmp/flow-compiler-baseline/build-manifest.json \
  --manifest-sha256 "$baseline_manifest_sha256" --out /tmp/flow-compiler-code
```

The modeled block excludes the loop and store-policy branch, MXCSR
setup, tails, cache misses and scheduler costs. Its estimate describes
instruction throughput in the model. The report records whether
LLVM BOLT is available on the host.

Use `compiler_integrated_pair.py` with the same baseline, candidate and
optional PGO training manifests to evaluate the open-loop TS-to-VES
DAG. It freezes the arrival ledger before each pair, checks outputs
through the native fixture, and evaluates on-time completion goodput
and deadline-miss fraction. This held-out workload and its seeds are
separate from lifecycle PGO training.

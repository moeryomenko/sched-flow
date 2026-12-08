#!/usr/bin/env python3
"""Check or format tracked C/C++ inputs using the pinned clang-wsl runtime."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import signal
import stat
import subprocess
import sys
import tempfile

from format_context import (
    DATABASE_NAME,
    Snapshot,
    VIRTUAL_ROOT,
    contained,
    load_database,
)
from format_toolchain import command, project_runtime, verify_version


ROOT = Path(__file__).resolve().parents[1]
SUFFIXES = {".c", ".cpp", ".h", ".hpp"}
BUILD = Path("build/format")
RECIPE = BUILD / "format-recipes"
EXECUTION_HEADERS = {
    "dependent-operations",
    "execution-transitions",
    "fan-in",
    "inline-senders",
    "normalization",
    "split",
    "static-operation-storage",
}
PRIVATE_INCLUDES = (
    "src/control",
    "src/cpu/admission",
    "src/cpu/kernels",
    "src/cpu/workers",
    "src/io",
    "src/io/files",
    "src/io/uring",
    "src/net",
    "src/runtime",
)


@contextmanager
def worktree_lock(root):
    git_dir = subprocess.check_output(
        ["git", "rev-parse", "--absolute-git-dir"], cwd=root, text=True
    ).strip()
    lock = Path(git_dir) / "sched-flow-format.lock"
    with lock.open("a") as stream:
        fcntl.flock(stream, fcntl.LOCK_EX)
        yield lock.with_suffix(".recovery.json")


def tracked_inputs(root):
    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=root)
    return sorted({Path(os.fsdecode(path)) for path in tracked.split(b"\0") if path})


def context_for(path, known, recipe):
    file = str(VIRTUAL_ROOT / path)
    if file in known:
        return [], None
    if path == Path("include/sched-flow/execution.hpp") or (
        path.parent == Path("include/sched-flow/detail")
        and path.stem in EXECUTION_HEADERS
    ):
        tu = "/src/tests/execution/execution.cpp"
        if tu not in known:
            raise ValueError(f"{path}: canonical translation unit missing: {tu}")
        return ["--tu", tu], None

    if path.suffix in {".c", ".h"}:
        language = "c-header" if path.suffix == ".h" else "c"
        return [], ["-x", language, "-std=gnu17", "-I/src/include"]

    # Public and private headers use an explicit standalone context unless
    # their contract requires one of the checked-in translation units.
    language = "c++-header" if path.suffix == ".hpp" else "c++"
    flags = ["-x", language, "-std=c++23", "-I/src/include", f"-I/src/{BUILD}/include"]
    if "consumer" not in path.parts:
        flags.extend(f"-I/src/{include}" for include in PRIVATE_INCLUDES)
    flags.append(f"-I/src/{BUILD}/tests/uring-fixture")
    if path in {
        Path("include/sched-flow/ext/scope.hpp"),
        Path("include/sched-flow/detail/scope-spawn.hpp"),
    }:
        return ["--tu", "/src/tests/consumer/scope.cpp"], flags[2:]
    if path in {
        Path("benchmarks/perf-obs-02/affine.cpp"),
        Path("benchmarks/perf-obs-02/batch.hpp"),
        Path("benchmarks/perf-obs-02/observer_test.cpp"),
    }:
        flags.append("-DPERF_OBS_02_RUNTIME_COUNTERS")
    if path.as_posix().startswith("tests/static/") or path in {
        Path("tests/consumer/static-child-operations.cpp"),
        Path("tests/consumer/static-queue.cpp"),
        Path("tests/flow/consumer/main.cpp"),
    }:
        flags.append("-fno-exceptions")
    if path == Path("tests/compiler/consumer/main.cpp"):
        if recipe is None:
            raise ValueError(f"{path}: generated recipe plans missing")
        flags.append(f"-I{recipe}")
    return [], flags


def run_formatter(base, path, context, data, args):
    options, flags = context
    invocation = [
        *base,
        "--mode=full",
        "--verify-parse",
        "--style=file:/src/.clang-format",
        "--wsl-config=/src/.clang-wsl",
        f"--assume-filename=/src/{path}",
        *options,
    ]
    if args.allow_wsl_only:
        invocation.append("--fallback-wsl-only")
    invocation.extend(["-p", "/database"] if flags is None else ["--", *flags])
    try:
        process = subprocess.run(
            invocation, input=data, capture_output=True, timeout=args.timeout
        )
    except subprocess.TimeoutExpired as error:
        return None, (error.stderr or b"") + b"formatter timed out\n"
    if process.returncode:
        return None, process.stderr + f"formatter exit {process.returncode}\n".encode()
    fallback = b": using WSL-only: " in process.stderr
    if fallback and not args.allow_wsl_only:
        return None, process.stderr + b"unexpected fallback in strict mode\n"
    return process.stdout, process.stderr


def format_pass(pool, base, paths, contexts, contents, args):
    def run(path):
        return run_formatter(base, path, contexts[path], contents[path], args)

    results = {}
    failed = []
    for path, (data, diagnostics) in zip(paths, pool.map(run, paths), strict=True):
        if diagnostics:
            sys.stderr.buffer.write(f"{path}:\n".encode() + diagnostics)
        if data is None:
            failed.append(str(path))
        else:
            results[path] = data
    if failed:
        raise ValueError("formatter failed for " + ", ".join(failed))
    return results


def stage_file(path, data, mode):
    fd, filename = tempfile.mkstemp(prefix=".sched-flow-format-", dir=path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            os.fchmod(stream.fileno(), stat.S_IMODE(mode))
            stream.flush()
            os.fsync(stream.fileno())
    except BaseException:
        Path(filename).unlink()
        raise
    return Path(filename)


def publish(snapshot, originals, results, journal):
    staged = {}
    backups = {}
    published = []
    preserve = set()
    journal_written = False
    try:
        for path, data in results.items():
            if data == originals[path]:
                continue
            target = snapshot.root / path
            _, mode, _ = snapshot.inputs[target]
            staged[target] = stage_file(target, data, mode)
            backups[target] = stage_file(target, originals[path], mode)
        # Stage files in their destination directories for same-filesystem rename.
        # Directory membership verification allows only this run's staged names.
        for folder, (resolved, entries) in snapshot.directories.items():
            added = [
                temp.name
                for temp in (*staged.values(), *backups.values())
                if temp.parent == folder
            ]
            if added:
                snapshot.directories[folder] = (
                    resolved,
                    tuple(sorted((*entries, *added))),
                )
        snapshot.verify()
        if staged:
            record = json.dumps(
                [
                    {
                        "source": str(target),
                        "staged": str(staged[target]),
                        "original": str(backups[target]),
                    }
                    for target in staged
                ],
                indent=2,
            ).encode()
            marker = stage_file(journal, record, 0o600)
            try:
                os.replace(marker, journal)
                journal_written = True
            finally:
                marker.unlink(missing_ok=True)
        try:
            for target, temp in staged.items():
                path = target.relative_to(snapshot.root)
                if (
                    target.is_symlink()
                    or target.read_bytes() != originals[path]
                    or target.stat().st_mode != snapshot.inputs[target][1]
                ):
                    raise ValueError(f"source changed before publication: {path}")
                mask = signal.pthread_sigmask(
                    signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM}
                )
                try:
                    os.replace(temp, target)
                    published.append(target)
                finally:
                    signal.pthread_sigmask(signal.SIG_SETMASK, mask)
        except (OSError, ValueError, KeyboardInterrupt):
            for target in reversed(published):
                path = target.relative_to(snapshot.root)
                try:
                    if target.is_symlink() or target.read_bytes() != results[path]:
                        raise ValueError("published source changed")
                    os.replace(backups[target], target)
                except (OSError, ValueError) as error:
                    preserve.add(backups[target])
                    print(
                        f"{target}: rollback failed ({error}), original in {backups[target]}",
                        file=sys.stderr,
                    )
            raise
    finally:
        for temp in (*staged.values(), *backups.values()):
            if temp not in preserve:
                temp.unlink(missing_ok=True)
        if journal_written and not preserve:
            journal.unlink()


def format_tree(args, root, journal=None):
    with tempfile.TemporaryDirectory(prefix="sched-flow-format-") as directory:
        temp = Path(directory)
        snapshot = Snapshot(root, temp / "sources")
        runtime = temp / "runtime"
        manifest = project_runtime(args.formatter, runtime)
        tracked = tracked_inputs(root)
        paths = sorted(
            set(args.paths or [path for path in tracked if path.suffix in SUFFIXES])
        )
        for path in paths:
            if path not in tracked or path.suffix not in SUFFIXES:
                raise ValueError(f"not a tracked C/C++ file: {path}")
            if (root / path).resolve(strict=True) != root / path:
                raise ValueError(f"symlinked formatting target: {path}")
        for path in tracked:
            if path.suffix in SUFFIXES or path.name in {".clang-format", ".clang-wsl"}:
                snapshot.copy(root / path)
        recipe = None
        recipe_dir = args.recipe_include or (
            RECIPE if (root / RECIPE).is_dir() else None
        )
        if recipe_dir:
            resolved = contained(root / recipe_dir, root, "recipe directory")
            recipe = snapshot.virtual(resolved)
            snapshot.tree(resolved)

        entries = load_database(
            args.build_dir or [BUILD],
            snapshot,
            [Path(path) for path in manifest["external_roots"]],
            manifest["compilers"],
        )
        database = temp / "database"
        database.mkdir()
        (database / DATABASE_NAME).write_text(json.dumps(entries), encoding="utf-8")
        base = command(runtime, snapshot.destination)
        base[1:1] = ["--ro-bind", str(database), "/database"]
        verify_version(base, manifest)
        known = {entry["file"] for entry in entries}
        contexts = {path: context_for(path, known, recipe) for path in paths}
        originals = {path: (snapshot.destination / path).read_bytes() for path in paths}
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            results = format_pass(pool, base, paths, contexts, originals, args)
            for path, data in results.items():
                target = snapshot.destination / path
                target.write_bytes(data)
                os.utime(target, ns=(0, 0))
            second = format_pass(pool, base, paths, contexts, results, args)
        if second != results:
            unstable = ", ".join(
                str(path) for path in paths if second[path] != results[path]
            )
            raise ValueError("non-idempotent formatter output: " + unstable)
        snapshot.verify()
        if args.mode == "check":
            dirty = [path for path in paths if originals[path] != results[path]]
            for path in dirty:
                print(f"{path}: formatting changes required", file=sys.stderr)
            if dirty:
                return 1
        else:
            publish(snapshot, originals, results, journal)
        mode = "local fallback enabled" if args.allow_wsl_only else "strict"
        print(f"{args.mode} ({mode}): {len(paths)} C/C++ files")
        return 0


def prepare(root, jobs, clang_dir):
    clang_dir = clang_dir.resolve(strict=True)
    if not (clang_dir / "ClangConfig.cmake").is_file():
        raise ValueError(f"ClangConfig.cmake missing from {clang_dir}")
    subprocess.run(
        ["cmake", "--preset", "format", f"-DClang_DIR={clang_dir}"],
        cwd=root,
        check=True,
    )
    subprocess.run(
        [
            "cmake",
            "--build",
            str(BUILD),
            "--target",
            "sched-flow-compiler",
            "--parallel",
            str(jobs),
        ],
        cwd=root,
        check=True,
    )
    tool = root / BUILD / "tools/compiler/sched-flow-compiler"
    manifest = BUILD / "package/features-selected.json"
    for plan in ("recipe", "ranges"):
        output = root / RECIPE / plan
        output.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [tool, "generate", f"tests/compiler/consumer/{plan}.cpp", manifest, output],
            cwd=root,
            check=True,
        )


def interrupt(signum, _frame):
    raise KeyboardInterrupt(f"signal {signum}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("write", "check", "prepare"))
    parser.add_argument("paths", nargs="*", type=Path)
    parser.add_argument("--formatter", type=Path)
    parser.add_argument(
        "--clang-dir", type=Path, help="installed Clang CMake package for prepare"
    )
    parser.add_argument("--build-dir", action="append", type=Path)
    parser.add_argument("--recipe-include", type=Path)
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument(
        "--timeout", type=int, default=120, help="seconds per formatter invocation"
    )
    parser.add_argument(
        "--allow-wsl-only", action="store_true", help="local-only fallback policy"
    )
    args = parser.parse_intermixed_args()
    if args.jobs < 1 or args.timeout < 1:
        parser.error("--jobs and --timeout must be positive")
    if args.mode != "prepare" and args.formatter is None:
        parser.error("--formatter is required")
    if args.mode == "prepare" and (
        args.paths
        or args.build_dir
        or args.recipe_include
        or args.allow_wsl_only
        or args.formatter
    ):
        parser.error("prepare uses only the canonical formatting preset")
    if args.mode == "prepare" and args.clang_dir is None:
        parser.error("prepare requires --clang-dir")
    if args.mode != "prepare" and args.clang_dir is not None:
        parser.error("--clang-dir is only valid for prepare")
    signal.signal(signal.SIGTERM, interrupt)
    try:
        with worktree_lock(ROOT) as journal:
            if journal.exists():
                raise ValueError(
                    f"interrupted publication requires recovery: {journal}"
                )
            if args.mode == "prepare":
                prepare(ROOT, args.jobs, args.clang_dir)
                return 0
            return format_tree(args, ROOT, journal)
    except (
        OSError,
        ValueError,
        KeyError,
        TypeError,
        subprocess.SubprocessError,
        KeyboardInterrupt,
    ) as error:
        print(f"format: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Format or check tracked Sched-Flow C and C++ files with clang-wsl."""

import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
SUFFIXES = {".c", ".cpp", ".h", ".hpp"}
EXECUTION_HEADERS = {
    "dependent-operations", "execution-transitions", "fan-in", "inline-senders",
    "normalization", "split", "static-operation-storage",
}
PRIVATE_INCLUDES = (
    "src/control", "src/cpu/admission", "src/cpu/kernels", "src/cpu/workers",
    "src/io", "src/io/files", "src/io/uring", "src/net", "src/runtime",
)


def compilation_context(path, databases, recipe_include):
    for directory, entries in databases:
        count = entries[ROOT / path]
        if count:
            selection = ["--compile-command=0"] if count > 1 else []
            return ["-p", str(directory), *selection], []

    directory = databases[0][0]
    if path == Path("include/sched-flow/execution.hpp") or (
        path.parent == Path("include/sched-flow/detail") and path.stem in EXECUTION_HEADERS
    ):
        return ["-p", str(directory), "--tu", "tests/execution/execution.cpp"], []
    if path in {Path("include/sched-flow/ext/scope.hpp"),
                Path("include/sched-flow/detail/scope-spawn.hpp")}:
        return ["--tu", "tests/consumer/scope.cpp"], [
            "-std=c++23", "-Iinclude", f"-I{directory / 'include'}",
        ]

    if path.suffix in {".c", ".h"}:
        language = "c-header" if path.suffix == ".h" else "c"
        return [], ["-x", language, "-std=gnu17", "-Iinclude"]

    language = "c++-header" if path.suffix == ".hpp" else "c++"
    flags = ["-x", language, "-std=c++23", "-Iinclude", f"-I{directory / 'include'}"]
    if "consumer" not in path.parts:
        flags.extend(f"-I{include}" for include in PRIVATE_INCLUDES)
    flags.append(f"-I{directory / 'tests/uring-fixture'}")
    if path.as_posix().startswith("tests/static/") or path in {
        Path("tests/consumer/static-child-operations.cpp"),
        Path("tests/consumer/static-queue.cpp"),
        Path("tests/flow/consumer/main.cpp"),
    }:
        flags.append("-fno-exceptions")
    if path == Path("tests/compiler/consumer/main.cpp") and recipe_include:
        flags.append(f"-I{recipe_include}")
    return [], flags


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("write", "check"))
    parser.add_argument("paths", nargs="*", type=Path, help="tracked files relative to the repository root")
    parser.add_argument("--build-dir", action="append", type=Path, required=True,
                        help="CMake build directory with compile_commands.json (repeat for standalone builds)")
    parser.add_argument("--recipe-include", type=Path, help="directory with generated recipe and ranges plans")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_intermixed_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")

    formatter = shutil.which("clang-wsl-format")
    if not formatter:
        local_formatter = Path.home() / ".local/bin/clang-wsl-format"
        if not local_formatter.is_file():
            parser.error("install clang-wsl-format and make it available on PATH")
        formatter = str(local_formatter)

    databases = []
    for directory in args.build_dir:
        directory = directory.resolve()
        database = directory / "compile_commands.json"
        try:
            commands = json.loads(database.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            parser.error(str(error))
        entries = Counter((Path(command["directory"]) / command["file"]).resolve()
                          for command in commands)
        databases.append((directory, entries))

    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT)
    files = sorted({Path(name) for name in tracked.decode("utf-8").split("\0")
                    if Path(name).suffix in SUFFIXES})
    if args.paths:
        for path in args.paths:
            if path not in files:
                parser.error(f"{path} is not a tracked C or C++ file")
        files = list(dict.fromkeys(args.paths))

    recipe_include = args.recipe_include.resolve() if args.recipe_include else None
    options = ["--verify-parse", "--fallback-wsl-only"]
    options += ["--dry-run", "--Werror"] if args.mode == "check" else ["-i"]

    def format_file(path):
        context, flags = compilation_context(path, databases, recipe_include)
        command = [formatter, *options, *context, str(path)]
        if flags:
            command += ["--", *flags]
        return subprocess.run(command, cwd=ROOT, capture_output=True)

    status = 0
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for result in pool.map(format_file, files):
            sys.stdout.buffer.write(result.stdout)
            sys.stderr.buffer.write(result.stderr)
            if result.returncode < 0:
                print(f"Formatter terminated by signal {-result.returncode}", file=sys.stderr)
                status = max(status, 2)
            else:
                status = max(status, result.returncode)
    if status == 0:
        print(f"{args.mode}: {len(files)} C/C++ files")
    return status


if __name__ == "__main__":
    sys.exit(main())

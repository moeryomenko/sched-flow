#!/usr/bin/env python3
"""Check staged C, C++, and Python formatting."""

from importlib.util import find_spec
import os
from pathlib import Path
import subprocess
import sys


SOURCE_SUFFIXES = {".c", ".cpp", ".h", ".hpp"}
STYLE_NAMES = {".clang-format", ".clang-wsl", "_clang-format"}
BLACK_VERSION = "25.1.0"


def changed_paths(*options):
    output = subprocess.check_output(
        ["git", "diff", "--no-ext-diff", "--name-only", "-z", *options, "--"]
    )
    return [Path(os.fsdecode(path)) for path in output.split(b"\0") if path]


def check_python(paths):
    if not paths:
        return 0
    if find_spec("black") is None:
        print(
            f"format pre-commit: install black=={BLACK_VERSION} for {sys.executable}",
            file=sys.stderr,
        )
        return 2

    for path in paths:
        contents = subprocess.check_output(["git", "cat-file", "blob", f":{path}"])
        result = subprocess.run(
            [
                sys.executable,
                "-B",
                "-m",
                "black",
                "--quiet",
                "--required-version",
                BLACK_VERSION,
                "--check",
                "--stdin-filename",
                path,
                "-",
            ],
            input=contents,
        )
        if result.returncode:
            print(
                f"format pre-commit: Black check failed for staged {path}",
                file=sys.stderr,
            )
            return result.returncode
    return 0


def check_c_cpp(staged):
    if not staged:
        return 0
    unstaged = sorted(
        path
        for path in changed_paths()
        if path.suffix in SOURCE_SUFFIXES or path.name in STYLE_NAMES
    )
    if unstaged:
        for path in unstaged:
            print(
                f"format pre-commit: stage or set aside unstaged changes in {path}",
                file=sys.stderr,
            )
        return 1

    formatter = os.environ.get("SCHED_FLOW_FORMATTER")
    if not formatter:
        configured = subprocess.run(
            ["git", "config", "--path", "--get", "schedflow.formatter"],
            capture_output=True,
            text=True,
        )
        formatter = configured.stdout.rstrip("\n")
    if not formatter:
        print(
            "format pre-commit: set schedflow.formatter to the pinned formatter path",
            file=sys.stderr,
        )
        return 2

    driver = Path(__file__).with_name("format-source.py")
    return subprocess.call(
        [
            sys.executable,
            "-B",
            str(driver),
            "check",
            "--formatter",
            formatter,
            *(f"./{path}" for path in staged),
        ]
    )


def main():
    staged = sorted(changed_paths("--cached", "--diff-filter=ACMRT"))
    c_cpp = [path for path in staged if path.suffix in SOURCE_SUFFIXES]
    python = [path for path in staged if path.suffix == ".py"]
    return check_c_cpp(c_cpp) or check_python(python)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, subprocess.SubprocessError) as error:
        print(f"format pre-commit: {error}", file=sys.stderr)
        sys.exit(2)

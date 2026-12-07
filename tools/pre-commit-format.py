#!/usr/bin/env python3
"""Check staged C and C++ changes with the strict formatting driver."""

import os
from pathlib import Path
import subprocess
import sys


SOURCE_SUFFIXES = {".c", ".cpp", ".h", ".hpp"}
STYLE_NAMES = {".clang-format", ".clang-wsl", "_clang-format"}


def changed_paths(*options):
    output = subprocess.check_output(["git", "diff", "--no-ext-diff", "--name-only",
                                      "-z", *options, "--"])
    return [Path(os.fsdecode(path)) for path in output.split(b"\0") if path]


def main():
    staged = sorted(path for path in changed_paths("--cached", "--diff-filter=ACMRT")
                    if path.suffix in SOURCE_SUFFIXES)
    if not staged:
        return 0

    unstaged = sorted(path for path in changed_paths()
                      if path.suffix in SOURCE_SUFFIXES or path.name in STYLE_NAMES)
    if unstaged:
        for path in unstaged:
            print(f"format pre-commit: stage or set aside unstaged changes in {path}",
                  file=sys.stderr)
        return 1

    formatter = os.environ.get("SCHED_FLOW_FORMATTER")
    if not formatter:
        configured = subprocess.run(["git", "config", "--path", "--get", "schedflow.formatter"],
                                    capture_output=True, text=True)
        formatter = configured.stdout.rstrip("\n")
    if not formatter:
        print("format pre-commit: set schedflow.formatter to the pinned formatter path",
              file=sys.stderr)
        return 2

    driver = Path(__file__).with_name("format-source.py")
    return subprocess.call([sys.executable, "-B", str(driver), "check",
                            "--formatter", formatter, *(f"./{path}" for path in staged)])


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, subprocess.SubprocessError) as error:
        print(f"format pre-commit: {error}", file=sys.stderr)
        sys.exit(2)

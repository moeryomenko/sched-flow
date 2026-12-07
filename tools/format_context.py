"""Validate and capture the inputs consumed by the formatting frontend."""

import hashlib
import json
import os
from pathlib import Path
import shlex
import stat


VIRTUAL_ROOT = Path("/src")
DATABASE_NAME = "compile_commands.json"
SELECTED_OUTPUTS = {
    "/src/tests/consumer/erased-allocation.cpp": "/tests/CMakeFiles/sched-flow-erased-test.dir/consumer/erased-allocation.cpp.o",
}
PATH_FLAGS = frozenset(
    {
        "-I",
        "-isystem",
        "-iquote",
        "-idirafter",
        "-include",
        "-imacros",
        "-isysroot",
        "--sysroot",
        "-resource-dir",
        "-o",
        "-MF",
        "-MJ",
    }
)
DIRECTORY_FLAGS = frozenset(
    {
        "-I",
        "-isystem",
        "-iquote",
        "-idirafter",
        "-isysroot",
        "--sysroot",
        "-resource-dir",
    }
)
VALUE_FLAGS = frozenset({"-D", "-U", "-x", "-target", "--target", "-std", "-MT", "-MQ"})
SIMPLE_FLAGS = frozenset(
    {
        "-c",
        "-g",
        "-g0",
        "-g1",
        "-g2",
        "-g3",
        "-pipe",
        "-pthread",
        "-MMD",
        "-MD",
        "-MP",
        "-nostdinc",
        "-nostdinc++",
        "-pedantic",
        "-pedantic-errors",
        "-ansi",
        "-O0",
        "-O1",
        "-O2",
        "-O3",
        "-Os",
        "-Oz",
        "-Og",
        "-fexceptions",
        "-fno-exceptions",
        "-frtti",
        "-fno-rtti",
        "-fPIC",
        "-fpic",
        "-fPIE",
        "-fpie",
        "-fvisibility=hidden",
        "-fvisibility-inlines-hidden",
        "-ffp-contract=off",
        "-fno-fast-math",
        "-fno-lto",
        "-frounding-math",
    }
)
COMPILERS = frozenset({"clang", "clang++", "cc", "c++", "gcc", "g++"})


def contained(path, root, kind, *, exists=True):
    resolved = path.resolve(strict=exists)
    if not resolved.is_relative_to(root):
        raise ValueError(f"foreign {kind}: {path}")
    if resolved != Path(os.path.abspath(path)):
        raise ValueError(f"symlinked {kind}: {path}")
    return resolved


class Snapshot:
    def __init__(self, root, destination):
        self.root = root
        self.destination = destination
        self.inputs = {}
        self.directories = {}

    def copy(self, path):
        resolved = contained(path, self.root, "input")
        if not resolved.is_file():
            raise ValueError(f"expected regular file: {path}")
        target = self.destination / path.relative_to(self.root)
        if path not in self.inputs:
            mode = resolved.stat().st_mode
            if not stat.S_ISREG(mode):
                raise ValueError(f"expected regular file: {path}")
            data = resolved.read_bytes()
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            os.utime(target, ns=(0, 0))
            self.inputs[path] = (resolved, mode, hashlib.sha256(data).digest())
        return target

    def mkdir(self, path):
        if not contained(path, self.root, "directory").is_dir():
            raise ValueError(f"expected directory: {path}")
        (self.destination / path.relative_to(self.root)).mkdir(
            parents=True, exist_ok=True
        )

    def tree(self, path, ancestors=()):
        resolved = contained(path, self.root, "include directory")
        if resolved in ancestors:
            raise ValueError(f"cyclic include directory: {path}")
        if path in self.directories:
            return
        self.mkdir(path)
        entries = tuple(sorted(item.name for item in path.iterdir()))
        self.directories[path] = (resolved, entries)
        for name in entries:
            child = path / name
            if child.is_dir():
                self.tree(child, (*ancestors, resolved))
            else:
                self.copy(child)

    def verify(self):
        for path, (resolved, entries) in sorted(self.directories.items()):
            if (
                path.resolve(strict=True) != resolved
                or tuple(sorted(item.name for item in path.iterdir())) != entries
            ):
                raise ValueError(f"include directory changed: {path}")
        for path, (resolved, mode, digest) in sorted(self.inputs.items()):
            if (
                path.resolve(strict=True) != resolved
                or path.stat().st_mode != mode
                or hashlib.sha256(path.read_bytes()).digest() != digest
            ):
                raise ValueError(f"formatting input changed: {path}")

    def virtual(self, path):
        return str(VIRTUAL_ROOT / path.relative_to(self.root))


def split_option(arg):
    option, separator, value = arg.partition("=")
    if separator and option in PATH_FLAGS | VALUE_FLAGS:
        return option, value
    for prefix in ("-isystem", "-iquote", "-idirafter", "-I", "-D", "-U"):
        if arg.startswith(prefix) and arg != prefix:
            return prefix, arg[len(prefix) :]
    return arg, None


def normalize_entry(entry, snapshot, external_roots, compilers):
    root = snapshot.root
    directory = Path(entry["directory"])
    if not directory.is_absolute():
        raise ValueError("relative compilation directory")
    directory = contained(directory, root, "command directory")
    snapshot.mkdir(directory)
    source = contained(directory / entry["file"], root, "source")
    snapshot.copy(source)
    raw = entry.get("arguments")
    if raw is None:
        raw = shlex.split(entry["command"])
    if (
        not isinstance(raw, list)
        or not raw
        or any(not isinstance(arg, str) or not arg or "\0" in arg for arg in raw)
    ):
        raise ValueError("invalid compilation arguments")
    if (
        "command" in entry
        and "arguments" in entry
        and shlex.split(entry["command"]) != raw
    ):
        raise ValueError("conflicting command and arguments fields")

    compiler = Path(raw[0])
    if compiler.name not in COMPILERS or (
        len(compiler.parts) != 1 and str(compiler.resolve(strict=True)) not in compilers
    ):
        raise ValueError(f"unapproved compiler: {compiler}")
    args = [compiler.name]
    found_source = False
    output_path = None
    remaining = iter(raw[1:])
    for arg in remaining:
        option, value = split_option(arg)
        if option in PATH_FLAGS | VALUE_FLAGS:
            if value is None:
                value = next(remaining, "")
            if not value:
                raise ValueError(f"missing value for {option}")
            if option in PATH_FLAGS:
                path = directory / value
                output = option in {"-o", "-MF", "-MJ"}
                resolved = path.resolve(strict=not output)
                if resolved.is_relative_to(root):
                    contained(path, root, option, exists=not output)
                    if option in DIRECTORY_FLAGS:
                        snapshot.tree(resolved)
                    elif not output:
                        snapshot.copy(resolved)
                    value = snapshot.virtual(resolved)
                    if option == "-o":
                        output_path = value
                elif not output and any(
                    resolved.is_relative_to(base) for base in external_roots
                ):
                    value = str(resolved)
                else:
                    raise ValueError(f"foreign {option} path: {path}")
            if option in {"-std", "--target", "--sysroot"}:
                args.append(f"{option}={value}")
            else:
                args.extend((option, value))
        elif arg.startswith("@"):
            raise ValueError(f"response files are unsupported: {arg}")
        elif arg in SIMPLE_FLAGS or (
            arg.startswith(("-W", "-m"))
            and all(c.isalnum() or c in "=+,-_." for c in arg)
            and not arg.startswith(("-Wl,", "-Wa,", "-Wp,"))
        ):
            args.append(arg)
        elif (
            not arg.startswith("-")
            and not found_source
            and (directory / arg).resolve() == source
        ):
            args.append(snapshot.virtual(source))
            found_source = True
        else:
            raise ValueError(
                f"unsupported compilation argument for {source.relative_to(root)}: {arg}"
            )
    if not found_source:
        raise ValueError(
            f"compile command has no source operand: {source.relative_to(root)}"
        )
    name = snapshot.virtual(source)
    return name, (snapshot.virtual(directory), tuple(args)), output_path


def load_database(build_dirs, snapshot, external_roots, compilers):
    commands = {}
    candidates = {}
    errors = set()
    for path in sorted(set(build_dirs)):
        try:
            path = contained(snapshot.root / path, snapshot.root, "database directory")
            data = json.loads(snapshot.copy(path / DATABASE_NAME).read_bytes())
            if not isinstance(data, list) or not data:
                raise ValueError(f"empty or invalid compilation database: {path}")
        except (OSError, ValueError, TypeError) as error:
            errors.add(str(error))
            continue
        for entry in data:
            try:
                name, command, output = normalize_entry(
                    entry, snapshot, external_roots, compilers
                )
                candidates.setdefault(name, set()).add(command)
                selected = SELECTED_OUTPUTS.get(name)
                if selected is None or (output and output.endswith(selected)):
                    commands.setdefault(name, set()).add(command)
            except (OSError, ValueError, KeyError, TypeError) as error:
                errors.add(str(error))
    for name in sorted(candidates.keys() - commands.keys()):
        if len(candidates[name]) == 1:
            commands[name] = candidates[name]
        else:
            errors.add(f"canonical compile command missing: {name}")
    errors.update(
        f"ambiguous compile command: {name}"
        for name, entries in commands.items()
        if len(entries) != 1
    )
    if errors:
        raise ValueError("\n".join(sorted(errors)))
    return [
        {"file": source, "directory": directory, "arguments": args}
        for source, entries in sorted(commands.items())
        for directory, args in entries
    ]

"""Construct a read-only formatter runtime from the repository's byte pins."""

import gzip
import hashlib
import json
from pathlib import Path
import stat
import subprocess


MANIFEST = Path(__file__).with_name("format-toolchain.json")
LOADER = "/usr/lib/ld-linux-x86-64.so.2"
FORMATTER = "/formatter"
BWRAP = "/usr/bin/bwrap"


def copy_verified(source, target, expected, *, executable=False):
    data = source.read_bytes()
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        raise ValueError(f"toolchain digest mismatch: {source}")
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_bytes(data)
    if executable:
        target.chmod(stat.S_IRUSR | stat.S_IXUSR)


def project_runtime(formatter, runtime):
    manifest = json.loads(MANIFEST.read_bytes())
    copy_verified(
        formatter,
        runtime / FORMATTER[1:],
        manifest["formatter_sha256"],
        executable=True,
    )
    for name, digest in manifest["system_files"].items():
        copy_verified(
            Path(name),
            runtime / name[1:],
            digest,
            executable=name in {LOADER, "/usr/bin/clang-23"},
        )
    (runtime / "usr/bin/clang").symlink_to("clang-23")
    (runtime / "usr/bin/clang++").symlink_to("clang-23")
    for package, group_digest in sorted(manifest["system_header_packages"].items()):
        paths = {}
        with gzip.open(
            Path("/var/lib/pacman/local") / package / "mtree", "rt"
        ) as listing:
            for line in listing:
                fields = line.rstrip().split()
                if not fields or not fields[0].startswith("./"):
                    continue
                path = Path("/" + fields[0][2:])
                if not any(
                    path.is_relative_to(base) for base in manifest["external_roots"]
                ):
                    continue
                for field in fields[1:]:
                    if field.startswith("sha256digest="):
                        paths[path] = field.partition("=")[2]
        listing = "".join(f"{path}\0{paths[path]}\n" for path in sorted(paths, key=str))
        if hashlib.sha256(listing.encode()).hexdigest() != group_digest:
            raise ValueError(f"toolchain header inventory mismatch: {package}")
        for path, digest in sorted(paths.items()):
            copy_verified(path, runtime / str(path)[1:], digest)

    return manifest


def command(runtime, sources, *, directory="/src"):
    return [
        BWRAP,
        "--die-with-parent",
        "--clearenv",
        "--setenv",
        "LC_ALL",
        "C",
        "--setenv",
        "SOURCE_DATE_EPOCH",
        "0",
        "--ro-bind",
        str(runtime / "usr"),
        "/usr",
        "--ro-bind",
        str(runtime / "formatter"),
        FORMATTER,
        "--ro-bind",
        str(sources),
        "/src",
        "--symlink",
        "usr/lib",
        "/lib",
        "--symlink",
        "usr/lib",
        "/lib64",
        "--chdir",
        directory,
        "--",
        LOADER,
        "--inhibit-cache",
        "--library-path",
        "/usr/lib",
        FORMATTER,
    ]


def verify_version(base, manifest):
    result = subprocess.run(
        [*base, "--version"], capture_output=True, timeout=30, check=True
    )
    expected = f'clang-wsl-format {manifest["clang_wsl"]} (LLVM {manifest["llvm"]},'
    if not result.stdout.decode().startswith(expected):
        raise ValueError("unexpected formatter version from pinned runtime")

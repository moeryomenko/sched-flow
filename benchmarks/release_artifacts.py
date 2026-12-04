"""Build from a clean Git snapshot and statically validate named Linux BENCH artifacts."""

import hashlib
import json
import os
import re
import subprocess
from pathlib import Path

from evaluate import read_json


ADAPTERS = {
    "sched-flow-scan": "scan",
    "sched-flow-cpu-workloads": "cpu-workloads",
    "sched-flow-smt-replay": "cpu-workloads",
    "sched-flow-io-workloads": "io-workloads",
    "sched-flow-pressure": "pressure-workloads",
}
LIBRARIES = {
    "liburing": "liburing.so.2",
    "libc.so.6": "libc.so.6",
    "libm.so.6": "libm.so.6",
    "libgcc_s.so.1": "libgcc_s.so.1",
    "libstdc++.so.6": "libstdc++.so.6",
    "ld-linux-x86-64.so.2": "ld-linux-x86-64.so.2",
}
INTERPRETER = "/lib64/ld-linux-x86-64.so.2"
PACKAGE = "lib/cmake/sched-flow"
BUILD_RECORD = "build-record.json"
BUILD_PROFILE = {
    "preset": "gcc",
    "configuration": "Release",
    "generator": "Ninja",
    "compiler": "/usr/bin/g++",
    "shared_libraries": False,
    "testing": False,
}
ARCHIVES = tuple(
    f"lib/libsched-flow-{component}.a"
    for component in ("flow", "hosted", "io", "linux-uring", "memory", "runtime")
)
PACKAGE_FILES = ARCHIVES + (f"{PACKAGE}/features.json", f"{PACKAGE}/toolchain.json")
TOOL_ENV = {"PATH": "/usr/bin:/bin", "LC_ALL": "C"}


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def encode(value):
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), allow_nan=False
    ).encode()


def digest(payload):
    return hashlib.sha256(payload).hexdigest()


def file_digest(path):
    with path.open("rb") as stream:
        hasher = hashlib.sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(block)
    return hasher.hexdigest()


def tool(name, *args, cwd=None):
    return subprocess.check_output(
        [f"/usr/bin/{name}", *args],
        env=TOOL_ENV,
        cwd=cwd,
        stderr=subprocess.PIPE,
        timeout=30,
    )


def git(checkout, *args):
    return tool("git", "-C", str(checkout), *args).decode().strip()


def source_identity(checkout):
    require(
        not git(checkout, "status", "--porcelain", "--untracked-files=normal"),
        "candidate source checkout is not clean",
    )
    revision = git(checkout, "rev-parse", "HEAD")
    archive = tool("git", "-C", str(checkout), "archive", "--format=tar", revision)
    return {
        "revision": revision,
        "tree": git(checkout, "rev-parse", f"{revision}^{{tree}}"),
        "archive_sha256": digest(archive),
    }, archive


def json_document(path, label):
    require(
        path.is_file() and path.stat().st_size <= 1024 * 1024,
        f"missing or oversized {label}",
    )
    try:
        document = read_json(path.read_bytes())
    except ValueError as error:
        raise ValueError(f"invalid JSON in {label}") from error
    require(isinstance(document, dict), f"{label} must contain a JSON object")
    return document


def package_hashes(prefix):
    for name in ARCHIVES:
        path = prefix / name
        require(path.is_file(), f"missing installed archive: {name}")
        with path.open("rb") as archive:
            require(
                archive.read(8) == b"!<arch>\n", f"invalid installed archive: {name}"
            )
    files = {}
    for path in sorted(prefix.rglob("*")):
        require(not path.is_symlink(), "unexpected symlink in installed package")
        if not path.is_dir():
            require(path.is_file(), "nonregular file in installed package")
            files[path.relative_to(prefix).as_posix()] = file_digest(path)
    require(
        set(PACKAGE_FILES) <= files.keys(), "missing required installed package files"
    )
    return files


def validate_package(prefix, profile):
    features = json_document(
        prefix / PACKAGE / "features.json", "installed features.json"
    )
    toolchain = json_document(
        prefix / PACKAGE / "toolchain.json", "installed toolchain.json"
    )
    require(
        features["schema_version"] == 1
        and re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", features["library_version"])
        and {"sched_flow::runtime", "sched_flow::linux_uring", "sched_flow::cpu"}
        <= set(features["targets"]),
        "installed features.json lacks named targets",
    )
    runtime = features["partial_modules"]["RT"]
    vector = features["partial_modules"]["VEC"]
    uring = features["linux_liburing"]
    require(
        {"managed_flow", "managed_file_affine", "fixed_cpu_admission"}
        <= set(runtime["facilities"])
        and {"caller-driven", "runtime-owned"} <= set(runtime["agent_modes"])
        and vector["native_linux_x86_64"] is True
        and "avx2" in vector["built_variants"]
        and {"affine_f32", "probe_u32"} <= set(vector["built_kernels"])
        and uring["installed_provider"] is True
        and {"FILE", "NET", "STREAM"} <= set(uring["facilities"])
        and uring["build_version_pin"] == profile["liburing"],
        "installed features.json disagrees with the required native profile",
    )
    probe = toolchain["producer_probe"]
    require(
        toolchain["schema_version"] == 1
        and toolchain["cmake_version"] == profile["cmake_version"]
        and toolchain["compiler"]
        == {
            "id": "GNU",
            "version": profile["compiler_version"],
            "frontend": "GNU",
        }
        and toolchain["standard_library"] == "libstdc++"
        and toolchain["target_abi"]
        == {
            "system": "Linux",
            "processor": "x86_64",
            "pointer_bytes": 8,
        }
        and probe["cxx_standard"] == 23
        and all(
            probe[name] is True
            for name in (
                "all_build_configurations",
                "std_expected",
                "exceptions",
                "rtti",
            )
        ),
        "installed toolchain.json disagrees with the required build and ABI",
    )


def elf(path, *, adapter=False):
    label = path.name
    require(
        path.is_file() and path.stat().st_size <= 32 * 1024**2,
        f"missing or oversized ELF artifact: {label}",
    )
    try:
        data = tool("readelf", "-W", "-h", "-l", "-d", "-n", str(path)).decode()
    except (subprocess.CalledProcessError, UnicodeError) as error:
        raise ValueError(f"invalid ELF artifact: {label}") from error
    headers = {
        key: re.findall(rf"^\s*{key}:\s*(.+)$", data, re.MULTILINE)
        for key in ("Class", "Data", "Type", "Machine")
    }
    require(
        headers["Class"] == ["ELF64"]
        and headers["Data"] == ["2's complement, little endian"]
        and headers["Machine"] == ["Advanced Micro Devices X86-64"]
        and len(headers["Type"]) == 1
        and headers["Type"][0].startswith("DYN "),
        f"ELF architecture or object type differs: {label}",
    )
    build_ids = re.findall(r"\bBuild ID: ([a-f0-9]+)\b", data)
    interpreters = re.findall(r"\[Requesting program interpreter: ([^]]+)\]", data)
    sonames = re.findall(r"\(SONAME\)\s+Library soname: \[([^]]+)\]", data)
    needed = re.findall(r"\(NEEDED\)\s+Shared library: \[([^]]+)\]", data)
    require(
        len(build_ids) == 1
        and len(build_ids[0]) >= 32
        and " LOAD " in data
        and " DYNAMIC " in data
        and len(needed) == len(set(needed)),
        f"incomplete ELF build or dependency metadata: {label}",
    )
    require(
        not re.search(r"\((?:RPATH|RUNPATH|FILTER|AUXILIARY|AUDIT|DEPAUDIT)\)", data)
        and not re.search(r"\(FLAGS_1\).*NODEFLIB", data),
        f"ELF overrides named loader search rules: {label}",
    )
    if adapter:
        require(
            sonames == []
            and interpreters == [INTERPRETER]
            and re.search(r"\(FLAGS_1\).*\bPIE\b", data),
            f"ELF adapter is not a PIE for the named interpreter: {label}",
        )
    else:
        require(
            len(sonames) == 1
            and (
                not interpreters
                or (
                    sonames == ["libc.so.6"]
                    and interpreters
                    in ([INTERPRETER], ["/usr/lib/ld-linux-x86-64.so.2"])
                )
            ),
            f"ELF library metadata differs: {label}",
        )
    return {
        "build_id": build_ids[0],
        "needed": needed,
        "interpreter": next(iter(interpreters), None),
        "soname": next(iter(sonames), None),
    }


def library_records(paths, liburing):
    require(
        not any(
            value
            for name, value in os.environ.items()
            if name.startswith("LD_") or name == "GLIBC_TUNABLES"
        ),
        "ambient loader overrides are present",
    )
    preload = Path("/etc/ld.so.preload")
    require(
        not preload.exists()
        or not any(
            line.partition("#")[0].strip() for line in preload.read_text().splitlines()
        ),
        "system loader preload is configured",
    )
    cache = tool("ldconfig", "-p").decode()
    records = {}
    for role, soname in LIBRARIES.items():
        path = paths[role]
        metadata = elf(path)
        require(metadata["soname"] == soname, f"ELF library role differs: {role}")
        canonical = Path("/usr/lib") / soname
        matches = re.findall(
            rf"^\s*{re.escape(soname)} \(libc6,x86-64\) => (/\S+)$", cache, re.MULTILINE
        )
        require(
            len(matches) == 1
            and Path(matches[0]).resolve() == canonical.resolve()
            and path.resolve() == canonical.resolve()
            and not list(Path("/usr/lib/glibc-hwcaps").glob(f"*/{soname}")),
            f"library pin does not match the named loader resolution: {role}",
        )
        records[role] = {"sha256": file_digest(path), **metadata}
    require(
        Path(INTERPRETER).resolve() == paths["ld-linux-x86-64.so.2"].resolve()
        and paths["liburing"].resolve().name == f"liburing.so.{liburing}",
        "loader or liburing build version pin differs",
    )
    return records


def adapter_record(path, role, binding):
    metadata = elf(path, adapter=True)
    note = tool("readelf", "-W", "--string-dump=.schedflow.bench", str(path)).decode()
    lines = re.findall(r"^\s*\[\s*[0-9a-f]+\]\s+(.+)$", note, re.MULTILINE)
    require(
        lines == [f"sched-flow-bench-v1:{role}:{binding}"],
        f"ELF adapter role or build binding differs: {role}",
    )
    require(
        "liburing.so.2" in metadata["needed"], f"ELF adapter missing liburing: {role}"
    )
    return {"sha256": file_digest(path), **metadata}


def validate_artifacts(paths, checkout, manifest_sha, liburing):
    # Inspect before using receipt claims as role or format evidence.
    for role in ADAPTERS:
        elf(paths[role], adapter=True)
    record_path = paths["build-record"]
    require(
        record_path.name == BUILD_RECORD, "expected the named structured build record"
    )
    record = json_document(record_path, "structured build record")
    prefix = record_path.parent / "prefix"
    source, _ = source_identity(checkout)
    profile = record["profile"]
    require(
        {key: profile[key] for key in BUILD_PROFILE} == BUILD_PROFILE
        and set(profile)
        == BUILD_PROFILE.keys() | {"liburing", "cmake_version", "compiler_version"}
        and profile["liburing"] == liburing,
        "unsupported build record profile",
    )
    validate_package(prefix, profile)
    package = package_hashes(prefix)
    for role in ("features.json", "toolchain.json"):
        require(
            paths[role].resolve() == (prefix / PACKAGE / role).resolve(),
            f"pinned {role} is not from this install",
        )
    libraries = library_records(paths, liburing)
    provenance = {
        "schema_version": 1,
        "source": source,
        "manifest_sha256": manifest_sha,
        "profile": profile,
        "package": package,
        "libraries": libraries,
    }
    expected_binding = digest(encode(provenance))
    for role, adapter_dir in ADAPTERS.items():
        require(
            paths[role].resolve() == record_path.parent.resolve() / adapter_dir / role,
            f"pinned adapter is not from this build: {role}",
        )
    adapters = {
        role: adapter_record(paths[role], role, expected_binding) for role in ADAPTERS
    }
    needed = {
        library
        for item in (*adapters.values(), *libraries.values())
        for library in item["needed"]
    }
    require(needed == set(LIBRARIES.values()), "unreconciled ELF dependency closure")
    require(
        encode(record)
        == encode(provenance | {"binding": expected_binding, "adapters": adapters}),
        "build record differs from actual clean source, installed package, or ELF artifacts",
    )


def build_fixture(checkout, output, manifest_sha, liburing, jobs):
    """Run only the trusted build recipe on the exact committed source tree."""
    require(1 <= jobs <= 4, "choose one to four build jobs")
    source, archive = source_identity(checkout)
    require(
        source["revision"] == git(checkout, "rev-parse", "HEAD"),
        "source changed before build",
    )
    output = output.resolve()
    output.mkdir()
    snapshot = output / "source"
    snapshot.mkdir()
    subprocess.run(
        ["/usr/bin/tar", "-xf", "-", "-C", str(snapshot)],
        input=archive,
        env=TOOL_ENV,
        check=True,
        timeout=30,
    )
    env = TOOL_ENV | {"HOME": str(output)}

    def cmake(*args):
        subprocess.run(
            ["/usr/bin/cmake", *map(str, args)],
            cwd=snapshot,
            env=env,
            check=True,
            timeout=900,
        )

    cmake_version = tool("cmake", "--version").decode().splitlines()[0].split()[-1]
    profile = BUILD_PROFILE | {
        "cmake_version": cmake_version,
        "compiler_version": tool("g++", "-dumpfullversion").decode().strip(),
        "liburing": liburing,
    }
    product = output / "product"
    prefix = output / "prefix"
    staging = output / "staging"
    cmake(
        "--preset",
        "gcc",
        "-B",
        product,
        "-DCMAKE_CXX_COMPILER=/usr/bin/g++",
        "-DBUILD_TESTING=OFF",
        "-DBUILD_SHARED_LIBS=OFF",
        "-DSCHED_FLOW_BUILD_URING=ON",
        f"-DSCHED_FLOW_LIBURING_VERSION={liburing}",
    )
    cmake("--build", product, "--parallel", jobs)
    cmake("--install", product, "--prefix", staging)
    staging.rename(prefix)
    validate_package(prefix, profile)
    libraries = library_records(
        {role: Path("/usr/lib") / name for role, name in LIBRARIES.items()}, liburing
    )
    provenance = {
        "schema_version": 1,
        "source": source,
        "manifest_sha256": manifest_sha,
        "profile": profile,
        "package": package_hashes(prefix),
        "libraries": libraries,
    }
    binding = digest(encode(provenance))
    adapters = {}
    for adapter_dir in dict.fromkeys(ADAPTERS.values()):
        build = output / adapter_dir
        cmake(
            "-S",
            snapshot / "benchmarks" / adapter_dir,
            "-B",
            build,
            "-G",
            "Ninja",
            "-DCMAKE_BUILD_TYPE=Release",
            "-DCMAKE_CXX_COMPILER=/usr/bin/g++",
            "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
            f"-Dsched-flow_DIR={prefix / PACKAGE}",
            f"-DSCHED_FLOW_BENCH_BINDING={binding}",
        )
        cmake("--build", build, "--parallel", jobs)
    for role, adapter_dir in ADAPTERS.items():
        adapters[role] = adapter_record(output / adapter_dir / role, role, binding)
    require(source_identity(checkout)[0] == source, "source changed during build")
    with (output / BUILD_RECORD).open("xb") as stream:
        stream.write(encode(provenance | {"binding": binding, "adapters": adapters}))

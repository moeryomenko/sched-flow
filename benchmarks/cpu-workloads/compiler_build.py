"""Build isolated Clang runtime and CPU benchmark compiler variants."""

import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys

BENCHMARKS = Path(__file__).resolve().parents[1]
ROOT = BENCHMARKS.parent
sys.path.insert(0, str(BENCHMARKS / "paired-score"))
from research import bind, file_digest, launch, measurement_lock, write_json

VARIANTS = ("baseline", "thinlto", "full-lto", "pgo-instrument", "pgo-use")
TARGETS = (
    "sched-flow-lifecycle",
    "sched-flow-cpu-workloads",
    "sched-flow-integrated-dag",
)


def command(*argv):
    return subprocess.check_output(argv, cwd=ROOT, timeout=15, text=True).strip()


def source_digest():
    paths = subprocess.check_output(
        [
            "git",
            "ls-files",
            "-z",
            "--cached",
            "--others",
            "--exclude-standard",
            "--",
            "CMakeLists.txt",
            "CMakePresets.json",
            "src",
            "include",
            "cmake",
            "examples",
            "benchmarks/cpu-workloads",
            "benchmarks/adapter-identity.cmake",
            "benchmarks/adapter-identity.cpp.in",
        ],
        cwd=ROOT,
        timeout=15,
    )
    manifest = hashlib.sha256()
    for entry in sorted(set(paths.split(b"\0")) - {b""}):
        if Path(entry.decode()).suffix in (".md", ".py"):
            continue
        location = ROOT / entry.decode()
        manifest.update(entry + b"\0")
        manifest.update(
            (file_digest(location) if location.is_file() else "missing").encode()
        )
    return manifest.hexdigest()


def flags(args):
    if args.variant in ("pgo-use",):
        if not args.profile or not args.profile_sha256:
            raise ValueError("PGO evaluation build requires a pinned merged profile")
        profile = bind(args.profile, args.profile_sha256)
        if any(c.isspace() or c in '\\";' for c in str(profile)):
            raise ValueError("profile path is unsupported in CMake cache flags")
        return [f"-fprofile-instr-use={profile}", "-Werror=profile-instr-out-of-date"]
    if args.profile or args.profile_sha256:
        raise ValueError("merged profiles apply only to PGO evaluation builds")
    return {
        "baseline": [],
        "thinlto": ["-flto=thin"],
        "full-lto": ["-flto=full"],
        "pgo-instrument": ["-fprofile-instr-generate"],
    }[args.variant]


def run_step(args, report, name, argv, timeout=420):
    stdout, stderr = (args.out / (name + suffix) for suffix in (".stdout", ".stderr"))
    row = {"name": name, "argv": argv, "stdout": stdout.name, "stderr": stderr.name}
    report["steps"].append(row)
    result = launch(argv, stdout, stderr, timeout)
    row["exit_code"] = result
    if result:
        raise ValueError(f"{name} exited {result}; inspect the build receipt")


def build(args, report):
    clang = shutil.which("clang++")
    linker = shutil.which("ld.lld")
    if not clang or not linker:
        report.update(status="UNSUPPORTED", reason="Clang or LLD unavailable")
        return
    pins = {
        name: {
            "path": tool,
            "sha256": file_digest(Path(tool)),
            "version": command(tool, "--version"),
        }
        for name, tool in (("clang", clang), ("lld", linker))
    }
    uring = command("pkg-config", "--modversion", "liburing")
    runtime, prefix, driver = (
        args.out / name for name in ("runtime", "prefix", "driver")
    )
    options = flags(args)
    if args.variant == "pgo-use":
        report["merged_profile"] = {
            "path": str(args.profile.resolve()),
            "sha256": args.profile_sha256,
        }
    source = source_digest()
    report.update(
        git_commit=command("git", "rev-parse", "HEAD"),
        source_sha256=source,
        toolchain=pins,
        cmake=command("cmake", "--version"),
        ninja=command("ninja", "--version"),
        liburing=uring,
        cxx_flags=options,
        linker_flags=["-fuse-ld=lld"],
    )
    global_options = options
    target_include = []
    if args.variant == "pgo-use":
        # Probe compiler capabilities without applying workload profile data to
        # CMake's synthetic try_compile sources.
        global_options = []
        hook = args.out / "profile-targets.cmake"
        targets = "sched-flow-runtime sched-flow-hosted sched-flow-lifecycle"
        options_cmake = "\n".join(f'        "{option}"' for option in options)
        hook.write_text(
            "function(apply_research_profile)\n"
            f"  foreach(target IN ITEMS {targets})\n"
            '    if(TARGET "${target}")\n'
            '      target_compile_options("${target}" PRIVATE\n'
            f"{options_cmake}\n"
            "      )\n"
            "    endif()\n"
            "  endforeach()\n"
            "endfunction()\n"
            "cmake_language(DEFER CALL apply_research_profile)\n"
        )
        target_include = [f"-DCMAKE_PROJECT_TOP_LEVEL_INCLUDES={hook}"]
        report["profile_target_hook_sha256"] = file_digest(hook)
    common = [
        f"-DCMAKE_CXX_COMPILER={clang}",
        f"-DCMAKE_CXX_FLAGS={' '.join(global_options)}",
        "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=lld",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
        *target_include,
    ]
    run_step(
        args,
        report,
        "configure-runtime",
        [
            "cmake",
            "--preset",
            "clang",
            "-S",
            str(ROOT),
            "-B",
            str(runtime),
            "-DBUILD_TESTING=OFF",
            "-DSCHED_FLOW_BUILD_URING=ON",
            f"-DSCHED_FLOW_LIBURING_VERSION={uring}",
            *common,
        ],
    )
    run_step(
        args,
        report,
        "build-runtime",
        ["cmake", "--build", str(runtime), "--parallel", str(args.jobs)],
    )
    run_step(
        args,
        report,
        "install-runtime",
        ["cmake", "--install", str(runtime), "--prefix", str(prefix)],
    )
    run_step(
        args,
        report,
        "configure-driver",
        [
            "cmake",
            "-S",
            str(BENCHMARKS / "cpu-workloads"),
            "-B",
            str(driver),
            "-G",
            "Ninja",
            f"-DCMAKE_PREFIX_PATH={prefix}",
            *common,
        ],
    )
    build_driver = [
        "cmake",
        "--build",
        str(driver),
        "--parallel",
        str(args.jobs),
        "--target",
        *TARGETS,
    ]
    run_step(args, report, "build-driver", build_driver)
    run_step(args, report, "check-no-change-driver", build_driver)
    if source_digest() != source:
        raise ValueError("source changed during compiler build")
    for tool in pins.values():
        bind(Path(tool["path"]), tool["sha256"])
    if args.variant == "pgo-use":
        bind(args.profile, args.profile_sha256)
    report["artifacts"] = {
        str(path.relative_to(args.out)): file_digest(path)
        for path in [
            *(driver / name for name in TARGETS),
            runtime / "compile_commands.json",
            driver / "compile_commands.json",
        ]
    }
    report["archives"] = {
        str(path.relative_to(args.out)): file_digest(path)
        for path in sorted(prefix.rglob("*.a"))
    }
    report["status"] = "PASS"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--variant", choices=VARIANTS, required=True)
    parser.add_argument("--jobs", type=int, default=2, choices=(1, 2, 3, 4))
    parser.add_argument(
        "--lock-wait-seconds", type=int, default=0, choices=range(301), metavar="0..300"
    )
    parser.add_argument("--profile", type=Path)
    parser.add_argument("--profile-sha256")
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "variant": args.variant,
        "execution_mode": "qualification",
        "steps": [],
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        with measurement_lock(
            Path("/tmp/sched-flow-performance.lock"), timeout=args.lock_wait_seconds
        ):
            build(args, report)
    except BlockingIOError:
        report.update(status="NOT_RUN", reason="host-lock-busy")
    except (
        OSError,
        KeyError,
        TypeError,
        ValueError,
        subprocess.SubprocessError,
    ) as error:
        report.update(status="INVALID", reason=str(error))
    finally:
        write_json(args.out / "build-manifest.json", report)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())

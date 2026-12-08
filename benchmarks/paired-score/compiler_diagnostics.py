"""Archive disassembly and an LLVM MCA model of the installed affine kernel."""

import argparse
from pathlib import Path
import re
import shutil
import subprocess

from compiler_experiment import artifact
from research import file_digest, launch, measurement_lock, write_json

SYMBOLS = {
    "affine-avx2": "kernels11affine_avx2E",
    "affine-avx512": "kernels13affine_avx512E",
    "hosted-submit": "fixed_thread_pool6submitE",
}
INSTRUCTION = re.compile(r"\s*[0-9a-f]+:\s+(\S.*)", re.I)


def capture(args, output, name, argv, report):
    stdout, stderr = (output / (name + suffix) for suffix in (".stdout", ".stderr"))
    row = {"argv": argv, "stdout": stdout.name, "stderr": stderr.name}
    report["commands"][name] = row
    code = launch(argv, stdout, stderr, 20)
    row.update(exit_code=code, stdout_sha256=file_digest(stdout))
    if code:
        raise ValueError(f"{name} exited {code}")
    return stdout.read_text()


def affine_temporal_body(disassembly):
    instructions = [
        match[1].split("#", 1)[0].strip()
        for line in disassembly.splitlines()
        if (match := INSTRUCTION.fullmatch(line))
    ]
    stores = [
        index
        for index, row in enumerate(instructions)
        if row.startswith("vmovups") and row.split()[1].startswith("%ymm")
    ]
    multiply_add = [
        index
        for index in range(len(instructions) - 1)
        if instructions[index].startswith("vmulps")
        and "(%r" in instructions[index]
        and instructions[index + 1].startswith("vaddps")
        and "%ymm" in instructions[index + 1]
    ]
    if not stores or not multiply_add:
        raise ValueError("could not isolate the affine temporal SIMD body")
    index = multiply_add[0]
    return instructions[index : index + 2] + [instructions[stores[0]]]


def diagnose(args, report):
    manifest, binary = artifact(args.manifest, args.manifest_sha256)
    tools = {
        name: shutil.which("llvm-" + name)
        for name in ("nm", "objdump", "mca", "size", "bolt")
    }
    if not all(tools[name] for name in ("nm", "objdump", "mca", "size")):
        report.update(status="UNSUPPORTED", reason="required-llvm-tools-unavailable")
        return
    report.update(
        variant=manifest["variant"],
        source_sha256=manifest["source_sha256"],
        binary_sha256=file_digest(binary),
        tools={
            name: {"path": tool, "sha256": file_digest(Path(tool))}
            for name, tool in tools.items()
            if tool
        },
        bolt={
            "status": "NOT_RUN" if tools["bolt"] else "UNSUPPORTED",
            "reason": (
                "no-bolt-experiment" if tools["bolt"] else "llvm-bolt-unavailable"
            ),
        },
    )
    capture(args, args.out, "llvm-mca-version", [tools["mca"], "--version"], report)
    capture(
        args,
        args.out,
        "section-sizes",
        [tools["size"], "--format=sysv", str(binary)],
        report,
    )
    nm = capture(
        args,
        args.out,
        "symbols",
        [tools["nm"], "--defined-only", "--print-size", str(binary)],
        report,
    )
    disassemblies = {}
    report["symbols"] = {}
    for name, needle in SYMBOLS.items():
        matches = [
            line.split()
            for line in nm.splitlines()
            if needle in line
            and len(line.split()) >= 4
            and line.split()[2] in ("T", "t")
            and line.split()[3].startswith("_ZN")
        ]
        if len(matches) != 1:
            report["symbols"][name] = {
                "status": "unavailable",
                "reason": "symbol-absent-or-ambiguous",
            }
            continue
        _, size, _, symbol = matches[0]
        disassembly = capture(
            args,
            args.out,
            name,
            [
                tools["objdump"],
                "--no-show-raw-insn",
                "--disassemble-symbols=" + symbol,
                str(binary),
            ],
            report,
        )
        disassemblies[name] = disassembly
        report["symbols"][name] = {
            "status": "available",
            "symbol": symbol,
            "bytes": int(size, 16),
        }
    if "affine-avx2" not in disassemblies:
        raise ValueError("installed affine kernel symbol unavailable")
    template = args.out / "affine-avx2-temporal-body.s"
    template.write_text(
        ".text\n" + "\n".join(affine_temporal_body(disassemblies["affine-avx2"])) + "\n"
    )
    output = capture(
        args,
        args.out,
        "affine-avx2-mca",
        [tools["mca"], "-mcpu=native", "-iterations=100", str(template)],
        report,
    )
    match = re.search(r"^Block RThroughput:\s+(\S+)", output, re.MULTILINE)
    if not match:
        raise ValueError("LLVM MCA did not report reciprocal throughput")
    report.update(
        status="PASS",
        mca={
            "scope": "affine-multiply-add-store-without-loop-control",
            "assembly_sha256": file_digest(template),
            "block_reciprocal_throughput_cycles": float(match[1]),
        },
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("--manifest-sha256", required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir()
    report = {
        "schema_version": 1,
        "execution_mode": "diagnostic",
        "commands": {},
        "manifest_sha256": args.manifest_sha256,
        "statistical_evaluation": {"status": "NOT_RUN"},
    }
    try:
        # Light disassembly can run alongside compilation. Do not start it during measurements.
        with measurement_lock(Path("/tmp/sched-flow-performance.lock"), timeout=180):
            diagnose(args, report)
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
        write_json(args.out / "evidence.json", report)
    return 0 if report["status"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())

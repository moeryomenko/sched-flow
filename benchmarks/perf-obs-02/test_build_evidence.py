import importlib.util
import io
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

SPEC = importlib.util.spec_from_file_location(
    "build_evidence", Path(__file__).with_name("build_evidence.py")
)
build_evidence = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(build_evidence)


class BuildEvidenceTest(unittest.TestCase):
    def test_library_resolution_rejects_missing_and_unknown_lines(self):
        fake = SimpleNamespace(stdout="libmissing.so => not found\n")
        with mock.patch.object(build_evidence.subprocess, "run", return_value=fake):
            with self.assertRaises(ValueError):
                build_evidence.dynamic_libraries("/binary")
        fake.stdout = "unexpected output\n"
        with mock.patch.object(build_evidence.subprocess, "run", return_value=fake):
            with self.assertRaises(ValueError):
                build_evidence.dynamic_libraries("/binary")

    def test_library_inspection_is_bounded(self):
        import subprocess

        with mock.patch.object(
            build_evidence.subprocess,
            "run",
            side_effect=subprocess.TimeoutExpired("ldd", 5),
        ) as run:
            with self.assertRaises(subprocess.TimeoutExpired):
                build_evidence.dynamic_libraries("/binary")
        self.assertEqual(run.call_args.kwargs["timeout"], 5)

    def test_library_resolution_records_real_file_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            library = Path(directory) / "library.so"
            library.write_bytes(b"library")
            fake = SimpleNamespace(
                stdout=f"linux-vdso.so.1 (0x1234)\nlibx.so => {library} (0x1234)\n"
            )
            with mock.patch.object(build_evidence.subprocess, "run", return_value=fake):
                result = build_evidence.dynamic_libraries("/binary")
            self.assertEqual(result[0]["status"], "KERNEL_PROVIDED")
            self.assertEqual(
                result[1]["sha256"], build_evidence.overhead.sha256(library)
            )

    def test_complete_commands_match_only_declared_differences(self):
        repo = "/source"
        roots = {
            name: "/build/" + name
            for name in ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
        }

        def commands(root, instrumented):
            macro = " -DSCHED_FLOW_PERF_OBS_02" if instrumented else ""

            def compile_for(source):
                obj = "src/memory/CMakeFiles/sched-flow-memory.dir/" + source + ".o"
                return (
                    f"/usr/bin/clang++{macro} -I{root}/product/include -O3 "
                    f"-MT {obj} -MF {obj}.d -o {obj} -c /source/src/memory/{source}"
                )

            extra = [compile_for("diagnostic/perf.cpp")] if instrumented else []
            obj = (
                " src/memory/CMakeFiles/sched-flow-memory.dir/diagnostic/perf.cpp.o"
                if instrumented
                else ""
            )
            return [
                compile_for("account.cpp"),
                f": && /usr/bin/llvm-ar qc lib.a account.o{obj} && :",
            ] + extra

        sets = {
            name: commands(root, name.startswith("instrumented"))
            for name, root in roots.items()
        }
        result = build_evidence.compare_commands(sets, roots, repo, "product")
        self.assertEqual(result["status"], "MATCHED")
        sets["instrumented-2"][0] += " -fno-exceptions"
        with self.assertRaises(ValueError):
            build_evidence.compare_commands(sets, roots, repo, "product")
        sets["instrumented-2"] = commands(roots["instrumented-2"], True)
        sets["instrumented-2"][0] = sets["instrumented-2"][0].replace(
            "-DSCHED_FLOW_PERF_OBS_02", "-DSCHED_FLOW_PERF_OBS_02_FAKE"
        )
        with self.assertRaises(ValueError):
            build_evidence.compare_commands(sets, roots, repo, "product")
        sets["instrumented-2"] = commands(roots["instrumented-2"], True)
        sets["instrumented-2"][2] += " -funsafe-math-optimizations"
        with self.assertRaises(ValueError):
            build_evidence.compare_commands(sets, roots, repo, "product")
        sets["instrumented-2"] = commands(roots["instrumented-2"], True)
        sets["instrumented-2"][0] = sets["instrumented-2"][0].replace(
            " -DSCHED_FLOW_PERF_OBS_02", ""
        )
        with self.assertRaises(ValueError):
            build_evidence.compare_commands(sets, roots, repo, "product")
        sets["instrumented-2"] = commands(roots["instrumented-2"], True)
        sets["instrumented-2"].append("/usr/bin/clang++ -c /source/extra.cpp")
        with self.assertRaises(ValueError):
            build_evidence.compare_commands(sets, roots, repo, "product")

    def test_dependency_capture_hashes_each_file_and_rejects_missing(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "header.hpp").write_bytes(b"header")
            fake = SimpleNamespace(
                stdout="obj: #deps 1, deps mtime 1 (VALID)\n    header.hpp\n"
            )
            with mock.patch.object(build_evidence.subprocess, "run", return_value=fake):
                evidence = build_evidence.capture_dependencies(root, root / "deps.txt")
            self.assertEqual(
                evidence["files"][0]["sha256"],
                build_evidence.overhead.sha256(root / "header.hpp"),
            )
            (root / "header.hpp").unlink()
            with mock.patch.object(
                build_evidence.subprocess, "run", return_value=fake
            ), self.assertRaises(OSError):
                build_evidence.capture_dependencies(root, root / "deps2.txt")

    def test_all_variants_resolve_the_same_libraries(self):
        variants = {
            name: {"dynamic_libraries": [{"name": "libc", "sha256": "a"}]}
            for name in ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
        }
        build_evidence.compare_libraries(variants)
        variants["instrumented-1"]["dynamic_libraries"][0]["sha256"] = "b"
        with self.assertRaises(ValueError):
            build_evidence.compare_libraries(variants)

    def test_driver_trace_hashes_actual_invoked_program(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tool = root / "linker"
            tool.write_bytes(b"linker")
            tool.chmod(0o755)
            fake = SimpleNamespace(
                returncode=0, stderr=f' "{tool}" "-o" "binary"\n', stdout=""
            )
            with mock.patch.object(build_evidence.subprocess, "run", return_value=fake):
                trace = build_evidence.driver_trace(
                    "/usr/bin/clang++ -o binary input.o", root, root / "trace.txt"
                )
            self.assertEqual(
                trace["programs"][0]["sha256"], build_evidence.overhead.sha256(tool)
            )
            fake.stderr = ' "linker" "-o" "binary"\n'
            with mock.patch.object(
                build_evidence.subprocess, "run", return_value=fake
            ), self.assertRaises(ValueError):
                build_evidence.driver_trace(
                    "/usr/bin/clang++ -o binary input.o", root, root / "trace2.txt"
                )

    def test_generated_inputs_must_match_between_clean_builds(self):
        names = ("ordinary-1", "ordinary-2", "instrumented-1", "instrumented-2")
        fixtures = {
            name: {
                "dependencies": {
                    "product": {
                        "files": [
                            {"path": f"/tmp/build/{name}/product/header", "sha256": "a"}
                        ]
                    }
                }
            }
            for name in names
        }
        roots = {name: f"/tmp/build/{name}" for name in names}
        build_evidence.compare_generated(fixtures, roots)
        fixtures["ordinary-2"]["dependencies"]["product"]["files"][0][
            "sha256"
        ] = "changed"
        with self.assertRaises(ValueError):
            build_evidence.compare_generated(fixtures, roots)

    def test_exec_trace_preserves_calls_and_unresolved_programs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tool = root / "tool"
            tool.write_bytes(b"executable")
            trace = root / "exec.trace"
            trace.write_text(
                f'execve("{tool}", ["tool"], 0x0) = 0\n'
                f'execveat(AT_FDCWD, "{tool}", ["tool"], 0x0, 0) = 0\n'
                'execve("/missing", ["missing"], 0x0) = -1 ENOENT\n'
                'execveat(3, "", ["fd"], 0x0, AT_EMPTY_PATH) = 0\n'
                'execve("./generated", ["generated"], 0x0) = 0\n'
                'execve("/unfinished",  <unfinished ...>\n'
                "<... execve resumed>) = 0\n"
            )
            result = build_evidence.executed_programs(trace)
            self.assertEqual(
                result[0]["sha256_after"], build_evidence.overhead.sha256(tool)
            )
            self.assertEqual(result[1]["sha256_after"], result[0]["sha256_after"])
            self.assertEqual(result[1]["syscall"], "execveat")
            self.assertEqual(result[2]["status"], "UNSUPPORTED")
            self.assertEqual(result[3]["path"], "./generated")
            self.assertEqual(result[4]["status"], "UNSUPPORTED")
            self.assertEqual(result[5]["status"], "UNSUPPORTED")

    def test_missing_trace_still_journals_finished(self):
        source = {"candidate": "a"}
        with tempfile.TemporaryDirectory() as directory:
            stage = Path(directory)
            fake = SimpleNamespace(returncode=0)
            with (stage / "journal.jsonl").open("w") as journal, mock.patch.object(
                build_evidence.overhead, "source_identity", return_value=source
            ), mock.patch.object(build_evidence.subprocess, "run", return_value=fake):
                build_evidence.run_command(
                    ["/usr/bin/true"], stage, source, stage, journal, trace_exec=True
                )
            records = [
                __import__("json").loads(x)
                for x in (stage / "journal.jsonl").read_text().splitlines()
            ]
            self.assertEqual(records[-1]["state"], "FINISHED")
            self.assertEqual(records[-1]["trace_status"], "UNSUPPORTED")

    def test_exec_trace_marks_malformed_results(self):
        with tempfile.TemporaryDirectory() as directory:
            trace = Path(directory) / "trace"
            trace.write_text(
                'execve("/truncated", ["x"], 0x0) = ?\n'
                'execve("/missing", ["x"], 0x0) = -1 ENOENT (No such file)\n'
            )
            result = build_evidence.executed_programs(trace)
            self.assertEqual(len(result), 1)
            self.assertEqual(result[0]["status"], "UNSUPPORTED")

    def test_launch_and_source_check_failures_are_journaled(self):
        source = {"candidate": "a"}
        for failure in ("launch", "source"):
            with self.subTest(
                failure=failure
            ), tempfile.TemporaryDirectory() as directory:
                stage = Path(directory)
                identities = (
                    [source, source]
                    if failure == "launch"
                    else [source, OSError("git failed")]
                )
                process = (
                    OSError("launch failed")
                    if failure == "launch"
                    else SimpleNamespace(returncode=0)
                )
                with (stage / "journal.jsonl").open("w") as journal, mock.patch.object(
                    build_evidence.overhead, "source_identity", side_effect=identities
                ), mock.patch.object(
                    build_evidence.subprocess,
                    "run",
                    side_effect=process if failure == "launch" else None,
                    return_value=process,
                ), self.assertRaises(
                    ValueError
                ):
                    build_evidence.run_command(
                        ["/usr/bin/true"], stage, source, stage, journal
                    )
                records = [
                    __import__("json").loads(x)
                    for x in (stage / "journal.jsonl").read_text().splitlines()
                ]
                self.assertEqual(records[-1]["state"], "FINISHED")
                self.assertTrue(records[-1].get("failure"))

    def test_empty_trace_is_unsupported(self):
        source = {"candidate": "a"}
        with tempfile.TemporaryDirectory() as directory:
            stage = Path(directory)

            def run(*_args, **_kwargs):
                (stage / "00-exec.trace.123").write_text("")
                return SimpleNamespace(returncode=0)

            with (stage / "journal.jsonl").open("w") as journal, mock.patch.object(
                build_evidence.overhead, "source_identity", return_value=source
            ), mock.patch.object(build_evidence.subprocess, "run", side_effect=run):
                build_evidence.run_command(
                    ["/usr/bin/true"], stage, source, stage, journal, trace_exec=True
                )
            records = [
                __import__("json").loads(x)
                for x in (stage / "journal.jsonl").read_text().splitlines()
            ]
            self.assertEqual(records[-1]["trace_status"], "UNSUPPORTED")

    def test_journal_verifier_rejects_tampered_logs_and_missing_finish(self):
        import json

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log = root / "step.log"
            log.write_text("build output\n")
            trace = root / "step.trace.123"
            trace.write_text('execve("/usr/bin/true", ["true"], 0x0) = 0\n')
            programs = [
                {**item, "trace_path": str(trace), "pid": "123"}
                for item in build_evidence.executed_programs(trace)
            ]
            start = {
                "state": "STARTED",
                "command": ["command"],
                "executed_command": ["tracer"],
                "cwd": "/candidate",
                "log": str(log),
            }
            finish = {
                **start,
                "state": "FINISHED",
                "returncode": 0,
                "source_after_matches": True,
                "log_sha256": build_evidence.overhead.sha256(log),
                "trace_status": "PARTIAL",
                "exec_traces": [
                    {
                        "path": str(trace),
                        "sha256": build_evidence.overhead.sha256(trace),
                    }
                ],
                "executed_programs": programs,
            }
            journal = root / "builds.jsonl"

            def write(records):
                journal.write_text("".join(json.dumps(item) + "\n" for item in records))
                return build_evidence.overhead.sha256(journal)

            digest = write([start, finish])
            result = build_evidence.verify_journal(
                journal, digest, root, expected_commands=1
            )
            self.assertEqual(result["commands"], 1)
            with self.assertRaises(ValueError):
                build_evidence.verify_journal(
                    journal,
                    digest,
                    root,
                    expected_commands=1,
                    expected_plan=[{**start, "command": ["wrong"]}],
                )
            log.write_text("tampered\n")
            with self.assertRaises(ValueError):
                build_evidence.verify_journal(
                    journal, digest, root, expected_commands=1
                )
            log.write_text("build output\n")
            digest = write([start])
            with self.assertRaises(ValueError):
                build_evidence.verify_journal(
                    journal, digest, root, expected_commands=1
                )
            digest = write([start, {**finish, "command": ["other"]}])
            with self.assertRaises(ValueError):
                build_evidence.verify_journal(
                    journal, digest, root, expected_commands=1
                )

    def test_fixed_build_plan_has_four_ordered_complete_variants(self):
        plan = build_evidence.build_plan(Path("/candidate"), Path("/evidence"))
        self.assertEqual(len(plan), 20)
        self.assertEqual(
            plan[0]["command"][:4], ["/usr/bin/cmake", "--preset", "clang", "-S"]
        )
        self.assertTrue(plan[0]["command"][-1].endswith("2.15"))
        self.assertIn("ordinary-1/product", plan[1]["command"][2])
        self.assertIn("-DSCHED_FLOW_PERF_OBS_02=ON", plan[10]["command"])
        self.assertIn("-DPERF_OBS_02_RUNTIME_COUNTERS=ON", plan[13]["command"])
        self.assertEqual(len({entry["log"] for entry in plan}), 20)

    def test_tool_hash_is_checked_before_version_execution(self):
        fake = {
            name: {"invoked": "/bad", "resolved": "/bad", "sha256": "wrong"}
            for name in build_evidence.TOOLS
        }
        with mock.patch.object(
            build_evidence.shutil, "which", return_value=None
        ), mock.patch.object(
            build_evidence.subprocess, "check_output"
        ) as invoke, self.assertRaises(
            ValueError
        ):
            build_evidence.verify_tool_files(fake)
        invoke.assert_not_called()

    def test_dependency_and_driver_reconstruction(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            header = root / "header"
            header.write_bytes(b"header")
            raw = "object: #deps 1, deps mtime 1 (VALID)\n    header\n"
            reconstructed = build_evidence.parse_dependencies(raw, root)
            self.assertEqual(reconstructed["files"][0]["path"], str(header))
            tool = root / "compiler"
            tool.write_bytes(b"compiler")
            tool.chmod(0o755)
            programs = build_evidence.parse_driver_programs(f' "{tool}" "-cc1"\n')
            self.assertEqual(programs[0]["argv"], [str(tool), "-cc1"])
            with self.assertRaises(ValueError):
                build_evidence.parse_driver_programs("no programs")

    def test_omitted_dependency_or_driver_program_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "header").write_bytes(b"header")
            raw = root / "deps.txt"
            raw.write_text("object: #deps 1, deps mtime 1 (VALID)\n    header\n")
            parsed = build_evidence.parse_dependencies(raw.read_text(), root)
            group = {
                "raw_path": str(raw),
                "raw_sha256": build_evidence.overhead.sha256(raw),
                **parsed,
            }
            build_evidence.verify_dependency_record(group, root, root)
            with self.assertRaises(ValueError):
                build_evidence.verify_dependency_record(
                    {**group, "files": []}, root, root
                )
            compiler = root / "compiler"
            compiler.write_bytes(b"compiler")
            compiler.chmod(0o755)
            trace = root / "driver.txt"
            trace.write_text(f' "{compiler}" "-cc1"\n')
            group = {
                "raw_path": str(trace),
                "raw_sha256": build_evidence.overhead.sha256(trace),
                "programs": build_evidence.parse_driver_programs(trace.read_text()),
            }
            build_evidence.verify_driver_record(group, root)
            with self.assertRaises(ValueError):
                build_evidence.verify_driver_record({**group, "programs": []}, root)

    def test_library_records_reject_empty_and_fake_kernel_entries(self):
        with tempfile.TemporaryDirectory() as directory:
            library = Path(directory) / "library.so"
            library.write_bytes(b"library")
            good = [
                {"name": "linux-vdso", "status": "KERNEL_PROVIDED"},
                {
                    "name": "libx.so",
                    "path": str(library),
                    "resolved": str(library),
                    "sha256": build_evidence.overhead.sha256(library),
                },
            ]
            build_evidence.verify_library_records(good)
            with self.assertRaises(ValueError):
                build_evidence.verify_library_records([])
            with self.assertRaises(ValueError):
                build_evidence.verify_library_records(
                    [{"name": "evil", "status": "KERNEL_PROVIDED"}]
                )

    def test_journal_rejects_trace_from_another_step(self):
        import json

        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            log = root / "00.log"
            log.write_text("output")
            trace = root / "01-exec.trace.123"
            trace.write_text('execve("/usr/bin/true", ["true"], 0x0) = 0\n')
            programs = [
                {**item, "trace_path": str(trace), "pid": "123"}
                for item in build_evidence.executed_programs(trace)
            ]
            start = {
                "state": "STARTED",
                "command": ["command"],
                "executed_command": ["tracer"],
                "cwd": "/candidate",
                "log": str(log),
            }
            finish = {
                **start,
                "state": "FINISHED",
                "returncode": 0,
                "source_after_matches": True,
                "log_sha256": build_evidence.overhead.sha256(log),
                "trace_status": "PARTIAL",
                "exec_traces": [
                    {
                        "path": str(trace),
                        "sha256": build_evidence.overhead.sha256(trace),
                    }
                ],
                "executed_programs": programs,
            }
            journal = root / "builds.jsonl"
            journal.write_text(json.dumps(start) + "\n" + json.dumps(finish) + "\n")
            with self.assertRaises(ValueError):
                build_evidence.verify_journal(
                    journal,
                    build_evidence.overhead.sha256(journal),
                    root,
                    expected_commands=1,
                    expected_plan=[start],
                )

    def test_driver_record_set_requires_compile_and_link(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            compiler = root / "compiler"
            compiler.write_bytes(b"compiler")
            compiler.chmod(0o755)
            traces = {}
            for name in ("compile", "link"):
                path = root / (name + "-trace.txt")
                path.write_text(f' "{compiler}" "-cc1"\n')
                traces[name] = {
                    "raw_path": str(path),
                    "raw_sha256": build_evidence.overhead.sha256(path),
                    "programs": build_evidence.parse_driver_programs(path.read_text()),
                }
            build_evidence.verify_driver_records(traces, root, root)
            with self.assertRaises(ValueError):
                build_evidence.verify_driver_records(
                    {"compile": traces["compile"]}, root, root
                )
            with self.assertRaises(ValueError):
                build_evidence.verify_driver_records(
                    {"compile": traces["link"], "link": traces["compile"]}, root, root
                )

    def test_artifact_verifier_rejects_wrong_pin_and_source(self):
        import json

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "build-evidence.json"
            record = {
                "schema": "perf-obs-02-build-evidence-v1",
                "release_eligible": False,
                "status": "REQUIRES_INDEPENDENT_REVIEW",
                "source": {"head": "b85c813c99dbea19683d7404c73eb74452b619c3"},
            }
            path.write_text(json.dumps(record))
            with self.assertRaises(ValueError):
                build_evidence.verify_build_record(path, "wrong", Path(directory))
            digest = build_evidence.overhead.sha256(path)
            with mock.patch.object(
                build_evidence.overhead,
                "source_identity",
                return_value={"head": "other"},
            ), self.assertRaises(ValueError):
                build_evidence.verify_build_record(path, digest, Path(directory))

    def test_build_failure_and_source_drift_are_journaled(self):
        source = {"candidate": "a"}
        with tempfile.TemporaryDirectory() as directory:
            stage = Path(directory)
            with (stage / "journal.jsonl").open("w") as journal:
                with mock.patch.object(
                    build_evidence.overhead,
                    "source_identity",
                    side_effect=[source, {"candidate": "b"}],
                ), self.assertRaises(ValueError):
                    build_evidence.run_command(
                        ["/usr/bin/true"], stage, source, stage, journal
                    )
            text = (stage / "journal.jsonl").read_text()
            self.assertIn('"state": "STARTED"', text)
            self.assertIn('"state": "FINISHED"', text)
            self.assertIn('"source_after_matches": false', text)
            self.assertTrue((stage / "00.log").exists())


if __name__ == "__main__":
    unittest.main()

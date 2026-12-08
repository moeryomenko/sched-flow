import tempfile
import unittest
from pathlib import Path

from hardware import discover_cpu_scope, parse_cpu_list, probe_io_uring


class CpuScopeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def write(self, name, data):
        file = self.root / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(data)

    def test_sparse_restricted_cpus_and_ancestor_quota(self):
        self.write("sys/devices/system/cpu/online", "0-3,8-11\n")
        self.write("proc/self/cgroup", "0::/slice/work/job\n")
        self.write(
            "proc/self/mountinfo",
            r"1 0 0:7 /slice /sys/fs/control\040group rw - cgroup2 none rw",
        )
        self.write("sys/fs/control group/work/job/cpuset.cpus.effective", "1,8,11\n")
        self.write("sys/fs/control group/work/job/cpu.max", "400000 100000\n")
        self.write("sys/fs/control group/work/cpu.max", "150000 100000\n")
        self.write("sys/fs/control group/cpu.max", "max 100000\n")
        scope = discover_cpu_scope(self.root, {1, 8, 9, 12})
        self.assertEqual(scope["effective_cpus"]["value"], [1, 8])
        self.assertEqual(scope["cgroup"]["value"]["visible_cpu_quota_cores"], 1.5)
        self.assertFalse(
            scope["cgroup"]["value"]["mount_starts_at_visible_hierarchy_root"]
        )

    def test_missing_cgroup_keeps_known_affinity_and_marks_gap(self):
        self.write("sys/devices/system/cpu/online", "2,7\n")
        scope = discover_cpu_scope(self.root, {2, 4, 7})
        self.assertEqual(scope["effective_cpus"]["value"], [2, 7])
        self.assertEqual(scope["cgroup"]["status"], "unavailable")

    def test_malformed_cpu_lists(self):
        for value in ("1-0", "x", "1,,2", "0-1000000000"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                parse_cpu_list(value)

    def test_native_capability_failures_are_explicit(self):
        unavailable = probe_io_uring(self.root / "missing")
        self.assertEqual(unavailable["reason"], "probe-not-present")
        self.write("probe", '#!/bin/sh\nprintf "%s\\n" "{invalid"\n')
        (self.root / "probe").chmod(0o700)
        self.assertEqual(
            probe_io_uring(self.root / "probe")["reason"], "invalid-native-probe"
        )

    def test_smt_and_cache_lists_keep_effective_subset(self):
        from hardware import discover_topology

        for cpu in (1, 9):
            directory = f"sys/devices/system/cpu/cpu{cpu}"
            self.write(f"{directory}/topology/physical_package_id", "0")
            self.write(f"{directory}/topology/core_id", "1")
            self.write(f"{directory}/topology/thread_siblings_list", "1,9")
            self.write(f"{directory}/cache/index3/level", "3")
            self.write(f"{directory}/cache/index3/type", "Unified")
            self.write(f"{directory}/cache/index3/size", "96M")
            self.write(f"{directory}/cache/index3/shared_cpu_list", "0-15")
        topology = discover_topology(self.root, [1, 9])
        self.assertEqual(topology[0]["siblings"]["value"], [1, 9])
        self.assertEqual(
            topology[1]["caches"]["value"][0]["bytes"]["value"], 96 * 1024**2
        )
        self.assertEqual(
            topology[1]["caches"]["value"][0]["effective_shared_cpus"]["value"],
            [1, 9],
        )

    def test_denied_directory_is_not_treated_as_an_empty_result(self):
        from unittest.mock import patch

        from hardware import discover_pmus, discover_topology, temperatures

        self.write("sys/bus/event_source/devices/cpu/type", "4")
        real_iterdir = Path.iterdir

        def denied(path):
            if path.name in ("cache", "events", "hwmon"):
                raise PermissionError
            return real_iterdir(path)

        with patch.object(Path, "iterdir", denied):
            self.assertEqual(
                discover_topology(self.root, [1])[0]["caches"]["reason"],
                "permission-denied",
            )
            self.assertEqual(
                discover_pmus(self.root)["value"][0]["advertised_aliases"]["reason"],
                "permission-denied",
            )
            self.assertEqual(temperatures(self.root)["reason"], "permission-denied")

    def test_denied_cgroup_leaf_is_distinct_from_absent_mount(self):
        from unittest.mock import patch

        self.write("proc/self/cgroup", "0::/child")
        self.write("proc/self/mountinfo", "1 0 0:7 / /control rw - cgroup2 none rw")
        real_stat = Path.stat

        def denied(path, *args, **kwargs):
            if path == self.root / "control/child":
                raise PermissionError
            return real_stat(path, *args, **kwargs)

        with patch.object(Path, "stat", denied):
            self.assertEqual(
                discover_cpu_scope(self.root, {4})["cgroup"]["reason"],
                "permission-denied",
            )

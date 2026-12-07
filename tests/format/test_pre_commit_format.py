import importlib.util
from pathlib import Path
import subprocess
import unittest
from unittest.mock import patch


HOOK = Path(__file__).resolve().parents[2] / "tools" / "pre-commit-format.py"
SPEC = importlib.util.spec_from_file_location("pre_commit_format", HOOK)
hook = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(hook)


class PreCommitFormatTests(unittest.TestCase):
    def test_python_check_reads_index_and_passes_bytes_to_black(self):
        path = Path("script with spaces.py")
        for returncode in (0, 1, 2):
            with (
                self.subTest(returncode=returncode),
                patch.object(hook, "find_spec", return_value=object()),
                patch.object(
                    hook.subprocess, "check_output", return_value=b"x = 1\n"
                ) as git,
                patch.object(
                    hook.subprocess,
                    "run",
                    return_value=subprocess.CompletedProcess([], returncode),
                ) as black,
                patch("sys.stderr"),
            ):
                self.assertEqual(hook.check_python([path]), returncode)
                git.assert_called_once_with(["git", "cat-file", "blob", f":{path}"])
                command = black.call_args.args[0]
                self.assertIn("--check", command)
                self.assertEqual(command[-2:], [path, "-"])
                self.assertEqual(black.call_args.kwargs["input"], b"x = 1\n")

    def test_black_is_only_required_for_python(self):
        with patch.object(hook, "find_spec", return_value=None) as find_black:
            self.assertEqual(hook.check_python([]), 0)
            find_black.assert_not_called()
            with patch("sys.stderr"):
                self.assertEqual(hook.check_python([Path("script.py")]), 2)

    def test_mixed_commit_routes_paths_to_each_formatter(self):
        with (
            patch.object(
                hook, "changed_paths", return_value=[Path("a.py"), Path("b.cpp")]
            ),
            patch.object(hook, "check_c_cpp", return_value=0) as c_cpp,
            patch.object(hook, "check_python", return_value=0) as python,
        ):
            self.assertEqual(hook.main(), 0)
            c_cpp.assert_called_once_with([Path("b.cpp")])
            python.assert_called_once_with([Path("a.py")])

import json
import os
from pathlib import Path
import sys
import tempfile
from tempdir_util import CleanTempDir, make_absent
import unittest
from unittest.mock import patch

import ci_host


class HostSuiteTest(unittest.TestCase):
    def setUp(self):
        self.temp = CleanTempDir()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.scripts = self.root / "scripts"
        self.scripts.mkdir()
        self.out = self.root / "output"
        self.out.mkdir()
        for name in ci_host.REQUIRED_SHELL:
            (self.scripts / name).write_text('test "$QEMU" = 0\n', encoding="utf-8")
        for name in ci_host.REQUIRED_PYTHON:
            (self.scripts / name).write_text(
                "import unittest\nclass Fixture(unittest.TestCase):\n"
                "    def test_pass(self):\n        self.assertTrue(True)\n", encoding="utf-8")

    def run_main(self):
        # BUILD_ROOT is the cwd the cases are spawned from (an ASCII spelling
        # of ROOT); the fixtures live in one place, so both point at it.
        with patch.object(ci_host, "ROOT", self.root), \
                patch.object(ci_host, "BUILD_ROOT", self.root), \
                patch.dict(os.environ, {"QEMU": "1"}):
            result = ci_host.main(["--output", str(self.out), "--timeout", "5"])
        return result, json.loads((self.out / "report.json").read_text())

    def test_success_and_optional_discovery(self):
        (self.scripts / ci_host.OPTIONAL_SHELL[0]).write_text("exit 0\n")
        code, data = self.run_main()
        self.assertEqual(code, 0)
        self.assertTrue(data["ok"])
        expected = len(ci_host.REQUIRED_SHELL) + 2
        self.assertEqual(len(data["results"]), expected)
        self.assertTrue(all((self.out / r["log"]).is_file() for r in data["results"]))

    def test_failure_does_not_skip_other_groups(self):
        (self.scripts / ci_host.REQUIRED_SHELL[0]).write_text("echo broken\nexit 7\n")
        code, data = self.run_main()
        self.assertEqual(code, 1)
        self.assertFalse(data["ok"])
        self.assertEqual(data["results"][0]["returncode"], 7)
        self.assertEqual(data["results"][-1]["status"], "pass")
        self.assertIn("broken", (self.out / data["results"][0]["log"]).read_text())

    def test_missing_required_test(self):
        self.assertTrue(make_absent(self.scripts / ci_host.REQUIRED_PYTHON[0]))
        code, data = self.run_main()
        self.assertEqual(code, 1)
        self.assertIn(ci_host.REQUIRED_PYTHON[0], data["error"])
        self.assertEqual(data["results"], [])

    def test_timeout(self):
        result = ci_host.run_case("slow", [sys.executable, "-c", "import time; time.sleep(10)"],
                                  self.root, self.out, 1)
        self.assertEqual(result["status"], "timeout")
        self.assertLess(result["duration_s"], 5)

    def test_missing_executable(self):
        result = ci_host.run_case("missing", [str(self.root / "absent")], self.root, self.out, 1)
        self.assertEqual(result["status"], "fail")
        self.assertIsNone(result["returncode"])
        self.assertTrue(result["reason"])


if __name__ == "__main__":
    unittest.main()

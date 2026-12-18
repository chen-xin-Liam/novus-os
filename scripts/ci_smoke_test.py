import contextlib
import io
import json
import sys
import tempfile
from tempdir_util import CleanTempDir
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

import ci_smoke

DESKTOP = (b"[BOOT] UEFI boot started\n"
           b"[BOOT] mounts applied\n"
           b"[ND] demo desktop painted\n")
READY = DESKTOP + b"[HALT] entering the scheduler (the A core stays parked)\n"


class SmokeTests(unittest.TestCase):
    def run_smoke(self, log, *, exit_code=None, timeout=10, settle=1, markers=()):
        with CleanTempDir() as tmp:
            root = Path(tmp)
            image = root / "image.iso"
            firmware = root / "firmware.fd"
            image.touch()
            firmware.write_bytes(b"firmware")
            output = root / "output"
            args = ["ci_smoke.py", "--image", str(image),
                    "--ovmf-code", str(firmware), "--ovmf-vars", str(firmware),
                    "--output", str(output), "--timeout", str(timeout),
                    "--settle", str(settle)]
            for marker in markers:
                args.extend(("--require-marker", marker))
            process = Mock(returncode=exit_code)
            process.poll.return_value = exit_code

            def launch(*args, **kwargs):
                (output / "serial.log").write_bytes(log)
                return process

            now = 0.0

            def clock():
                nonlocal now
                now += 0.05
                return now

            def sleep(seconds):
                nonlocal now
                now += seconds

            with patch.object(sys, "argv", args), \
                 patch.object(ci_smoke.shutil, "which", return_value=str(root / "qemu")), \
                 patch.object(ci_smoke.subprocess, "Popen", side_effect=launch), \
                 patch.object(ci_smoke, "stop_qemu", return_value=0) as stop, \
                 patch.object(ci_smoke.time, "monotonic", side_effect=clock), \
                 patch.object(ci_smoke.time, "sleep", side_effect=sleep), \
                 contextlib.redirect_stdout(io.StringIO()):
                rc = ci_smoke.main()
            stop.assert_called_once_with(process)
            return rc, json.loads((output / "result.json").read_text())

    def test_fatal_before_truncated_tail(self):
        rc, report = self.run_smoke(b"[FATAL] bad\n" + b"x\n" * 6000 + READY)
        self.assertEqual(rc, 1)
        self.assertEqual(report["fatal_hits"], ["[FATAL]"])

    def test_required_markers_before_truncated_tail(self):
        rc, report = self.run_smoke(READY + b"normal log\n" * 1000)
        self.assertEqual(rc, 0)
        self.assertEqual(report["status"], "PASS")
        self.assertIn("[HALT] entering the scheduler", report["markers_s"])

    def test_scheduler_required(self):
        rc, report = self.run_smoke(DESKTOP)
        self.assertEqual(rc, 1)
        self.assertIn("[HALT] entering the scheduler", report["reason"])

    def test_probe_marker_required(self):
        marker = "[iotest] PASS"
        rc, report = self.run_smoke(READY, markers=(marker,))
        self.assertEqual(rc, 1)
        self.assertIn(marker, report["reason"])
        rc, report = self.run_smoke(READY + b"[iotest] PASS" + bytes([10]), markers=(marker,))
        self.assertEqual(rc, 0)
        self.assertIn(marker, report["markers_s"])

    def test_bsod_fatal(self):
        rc, report = self.run_smoke(READY + b"[BSOD] *** STOP: 0x1 ***\n")
        self.assertEqual(rc, 1)
        self.assertEqual(report["fatal_hits"], ["[BSOD] *** STOP:"])

    def test_halt_fatal(self):
        rc, report = self.run_smoke(READY + b"[HALT] System halted.\n")
        self.assertEqual(rc, 1)
        self.assertEqual(report["fatal_hits"], ["[HALT] System halted."])

    def test_early_exit_despite_all_markers(self):
        rc, report = self.run_smoke(READY, exit_code=0)
        self.assertEqual(rc, 1)
        self.assertIn("exited early with code 0", report["reason"])

    def test_clean_boot(self):
        rc, report = self.run_smoke(READY)
        self.assertEqual(rc, 0)
        self.assertEqual(report["fatal_hits"], [])

    def test_large_backlog_not_passed_before_scan(self):
        log = READY + b"x\n" * 200000 + b"[FATAL] late failure\n"
        rc, report = self.run_smoke(log)
        self.assertEqual(rc, 1)
        self.assertEqual(report["fatal_hits"], ["[FATAL]"])

    def test_read_boundary_splits_fatal_and_escape(self):
        for split in range(1, len(b"[FA\x1b[31mTAL]")):
            with self.subTest(split=split):
                prefix = b"x" * (ci_smoke.SERIAL_CHUNK_SIZE - split)
                stream = io.BytesIO(prefix + b"[FA\x1b[31mTAL]")
                offset, tail, first, drained = ci_smoke.read_serial(stream, 0, b"")
                self.assertFalse(drained)
                self.assertLessEqual(len(tail), ci_smoke.SERIAL_OVERLAP)
                self.assertIsNone(ci_smoke.FATAL.search(first))
                offset, tail, second, drained = ci_smoke.read_serial(stream, offset, tail)
                self.assertTrue(drained)
                self.assertEqual(ci_smoke.FATAL.search(second).group(), "[FATAL]")
                self.assertEqual(offset, len(stream.getvalue()))

    def test_exact_chunk_and_empty_read(self):
        stream = io.BytesIO(b"x" * ci_smoke.SERIAL_CHUNK_SIZE)
        offset, tail, text, drained = ci_smoke.read_serial(stream, 0, b"")
        self.assertEqual(len(text), ci_smoke.SERIAL_CHUNK_SIZE)
        self.assertFalse(drained)
        next_offset, _, _, drained = ci_smoke.read_serial(stream, offset, tail)
        self.assertEqual(next_offset, offset)
        self.assertTrue(drained)


if __name__ == "__main__":
    unittest.main()

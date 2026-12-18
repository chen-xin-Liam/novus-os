#!/usr/bin/env python3
"""Verify previous-boot logs across three headless boots of one writable disk copy.

Use a fresh desktop image with CONFIG_NOVUS_KLOG_SELFTEST enabled and
CONFIG_NOVUS_LOG_DEBUG disabled. The guest verifies the previous boot's
contents, flushes its own log, and reboots; no host input is sent to it.
With --fault, boot a live ISO built with CONFIG_NOVUS_TRAP_PF_SELFTEST instead
and check the redacted output of a real kernel page fault.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

from ci_common import ROOT
from ci_smoke import (FATAL, MAX_TIMEOUT, OVMF_VARS_CHOICES, OVSMF_CODE_CHOICES,
                      clean, pick_firmware, read_serial)
from tempdir_util import CleanTempDir

SCHEDULER = "[HALT] entering the scheduler"
PREVIOUS = re.compile(r"\[KLOG-TEST\] (previous (?:empty|boot readable))\s*$", re.M)
GENERATION = re.compile(r"\[KLOG-TEST\] previous generation ([0-9]+)\s*$", re.M)
# UEFI device paths, numeric status codes and sizes also use hex. Match
# explicit address fields or canonical high-half pointers, not every hex token.
ADDRESS = re.compile(
    r"\b(?:RIP|RSP|RBP|CR2|CR3|kernel\s+base(?:\s+address)?|"
    r"(?:fault(?:ing)?|stack|return|physical|virtual)\s+addr(?:ess)?|"
    r"(?:phys|virt|ptr|addr(?:ess)?)(?=\s*[:=]))"
    r"\s*(?:(?:at|is|to)\s+|[:=]\s*)?(?:0x[0-9a-f]+|[0-9a-f]{8,})\b|"
    r"\b(?:0x)?ffff[89a-f][0-9a-f]{11}\b",
    re.I,
)
FAULT_TRAP = "[TRAP] kernel fault: #PF page fault vector=0x0000000E err=0x0000000000000002"
FAULT_STOP = "[BSOD] *** STOP: 0x00000050 PAGE_FAULT_IN_NONPAGED_AREA ***"
FAULT_NO_FRAMEBUFFER = "[alert] [BSOD] framebuffer unavailable; serial log only"
FAULT_SETTLE = 1.0
# Exclude firmware's UEFI device paths by requiring a Novus boot first.
FIRMWARE_END = "[BOOT] UEFI boot started"
PATH = re.compile(
    r"[a-z]:[\\/]|(?<![\w:/])(?:\.{1,2})?[\\/][\w.~-]+|"
    r"\b[\w.-]+[\\/][\w./\\-]+\.(?:c|h|rs|S)\b",
    re.I,
)
MAX_SERIAL = 8 * 1024 * 1024


def check_diagnostics(text: str, *, fault: bool = False) -> None:
    if "[KLOG-TEST] FAIL" in text:
        raise RuntimeError("guest reported [KLOG-TEST] FAIL")
    expected = {"[TRAP] kernel fault", "[BSOD] *** STOP:"} if fault else set()
    for match in FATAL.finditer(text):
        if match.group() not in expected:
            raise RuntimeError(f"fatal guest marker: {match.group()}")
    if "[debug]" in text.lower():
        raise RuntimeError("debug log in a release-mode boot")
    if ADDRESS.search(text):
        raise RuntimeError("explicit address in a release-mode boot; see serial log")


def fault_complete(text: str) -> bool:
    check_diagnostics(text, fault=True)
    _, boot, guest = text.partition(FIRMWARE_END)
    if not boot:
        return False
    if PATH.search(guest):
        raise RuntimeError("file path in fault-test output; see serial log")
    faults: list[str] = []
    for line in guest.splitlines(keepends=True):
        if not line.endswith("\n") or line.strip() == FAULT_NO_FRAMEBUFFER:
            continue
        for tag, safe in (("[TRAP] kernel fault", FAULT_TRAP), ("[BSOD]", FAULT_STOP)):
            if tag in line:
                if line.strip() != "[emerg] " + safe:
                    raise RuntimeError(f"unexpected {tag} record; see serial log")
                faults.append(safe)
    if faults not in ([], [FAULT_TRAP], [FAULT_TRAP, FAULT_STOP]):
        raise RuntimeError("unexpected order or count of fault and stop records")
    return faults == [FAULT_TRAP, FAULT_STOP]


def check_boot(text: str, boot: int) -> None:
    check_diagnostics(text)
    if text.count(SCHEDULER) != 1:
        raise RuntimeError(f"expected exactly one {SCHEDULER} marker")
    expected = "previous empty" if boot == 1 else "previous boot readable"
    actual = PREVIOUS.findall(text)
    if actual != [expected]:
        raise RuntimeError(f"expected exactly one '{expected}' marker, got {actual}")
    actual = GENERATION.findall(text)
    if actual != [str(boot - 1)]:
        raise RuntimeError(f"expected previous generation {boot - 1}, got {actual}")


def read_log(stream) -> str:
    stream.seek(0)
    data = stream.read(MAX_SERIAL + 1)
    if len(data) > MAX_SERIAL:
        raise RuntimeError("serial log exceeded the 8 MiB release-mode limit")
    return clean(data.decode("utf-8", errors="replace"))


def boot_once(command: list[str], serial: Path, qemu_log: Path, work: Path,
              timeout: int, boot: int | None = None) -> None:
    fault = boot is None
    with qemu_log.open("wb") as log:
        process = subprocess.Popen(
            [*command, "-serial", f"file:{serial}"], cwd=work,
            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT,
        )
    try:
        deadline = time.monotonic() + timeout
        offset = 0
        tail = b""
        reached_scheduler = False
        stop_seen: float | None = None
        with serial.open("rb") as stream:
            while time.monotonic() < deadline:
                # Poll before reading so an exited QEMU is followed by draining
                # all serial bytes, including markers written at reboot.
                rc = process.poll()
                offset, tail, text, drained = read_serial(stream, offset, tail)
                if offset > MAX_SERIAL:
                    raise RuntimeError("serial log exceeded the 8 MiB release-mode limit")
                check_diagnostics(text, fault=fault)
                if not fault and not reached_scheduler and SCHEDULER in text:
                    reached_scheduler = True
                    print(f"boot {boot}: entered the scheduler", flush=True)
                if not drained:
                    continue
                if fault:
                    if rc is not None:
                        raise RuntimeError(f"QEMU exited before the guest stopped (code {rc}); see {qemu_log}")
                    if (stop_seen is not None or "[BSOD]" in text) and fault_complete(read_log(stream)):
                        now = time.monotonic()
                        if stop_seen is None:
                            stop_seen = now
                        elif now - stop_seen >= FAULT_SETTLE:
                            return
                elif rc is not None:
                    if rc != 0:
                        raise RuntimeError(f"QEMU exited with code {rc}; see {qemu_log}")
                    check_boot(read_log(stream), boot)
                    return
                time.sleep(0.1)
        waiting = "redacted page-fault and stop records" if fault else (
            "guest reboot" if reached_scheduler else SCHEDULER)
        raise RuntimeError(f"timed out after {timeout}s waiting for {waiting}")
    finally:
        if process.poll() is None:
            process.kill()
        process.wait()


def drive(path: Path, options: str = "") -> str:
    # QEMU's -drive option parser escapes literal commas by doubling them.
    return f"{options}format=raw,file={str(path).replace(',', ',,')}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fault", action="store_true", help="boot a page-fault self-test ISO")
    parser.add_argument("--image", type=Path,
                        help="input image (default: out/novus-desktop.img or out/novus-live.iso with --fault)")
    parser.add_argument("--output", type=Path, default=ROOT / "out" / "ci" / "klog-boot",
                        help="directory for per-boot serial and QEMU logs")
    parser.add_argument("--timeout", type=int, default=120,
                        help="per-boot wall-clock limit in seconds (default: %(default)s)")
    parser.add_argument("--qemu", default=os.environ.get("QEMU_BIN", "qemu-system-x86_64"))
    parser.add_argument("--ovmf-code", default=os.environ.get("OVMF_CODE"))
    parser.add_argument("--ovmf-vars", default=os.environ.get("OVMF_VARS"))
    args = parser.parse_args()
    if not 1 <= args.timeout <= MAX_TIMEOUT:
        parser.error(f"--timeout must be between 1 and {MAX_TIMEOUT} seconds")

    boot = 0
    serial: Path | None = None
    try:
        default_image = "novus-live.iso" if args.fault else "novus-desktop.img"
        image = (args.image or ROOT / "out" / default_image).resolve()
        if not image.is_file():
            raise RuntimeError(f"missing boot image: {image}")
        qemu = shutil.which(args.qemu)
        if qemu is None:
            raise RuntimeError(f"QEMU not found: {args.qemu}")
        qemu = str(Path(qemu).absolute())
        code = pick_firmware(args.ovmf_code, OVSMF_CODE_CHOICES, "OVMF code image",
                             "ovmf-code", "OVMF_CODE").resolve()
        variables = pick_firmware(args.ovmf_vars, OVMF_VARS_CHOICES, "OVMF variable store",
                                  "ovmf-vars", "OVMF_VARS").resolve()
        output = args.output.resolve()
        output.mkdir(parents=True, exist_ok=True)
        work_root = ROOT / "out"
        work_root.mkdir(exist_ok=True)
        with CleanTempDir(prefix="novus-klog-boot-", dir=work_root) as work:
            work = Path(work)
            varcopy = work / "vars.fd"
            shutil.copyfile(variables, varcopy)
            command = [
                qemu, "-machine", "q35", "-smp", "2", "-m", "3G", "-accel", "tcg",
                "-drive", drive(code, "if=pflash,readonly=on,"),
                "-drive", drive(varcopy, "if=pflash,"),
                "-display", "none", "-monitor", "none", "-no-reboot", "-nic", "none",
            ]
            if args.fault:
                command += ["-cdrom", str(image)]
                names = ("fault",)
            else:
                disk = work / "disk.img"
                shutil.copyfile(image, disk)
                command += ["-drive", drive(disk)]
                names = ("boot-1", "boot-2", "boot-3")
            share = Path(qemu).resolve().parent / "share"
            if share.is_dir():
                command += ["-L", str(share)]
            logs = [(output / f"{name}.serial.log", output / f"{name}.qemu.log") for name in names]
            for paths in logs:
                for path in paths:
                    if path.exists() and any(path.samefile(src) for src in (image, code, variables)):
                        raise RuntimeError(f"refusing to overwrite an input with a log: {path}")
            # Clear old evidence for later boots even if an earlier boot fails.
            for paths in logs:
                for path in paths:
                    path.write_bytes(b"")
            if args.fault:
                serial, qemu_log = logs[0]
                boot_once(command, serial, qemu_log, work, args.timeout)
                print("fault: redacted page-fault and stop records verified", flush=True)
            else:
                for boot, (serial, qemu_log) in enumerate(logs, start=1):
                    boot_once(command, serial, qemu_log, work, args.timeout, boot)
                    print(f"boot {boot}: previous generation {boot - 1}, guest rebooted", flush=True)
    except (OSError, RuntimeError) as exc:
        stage = f"boot {boot}: " if boot else ""
        print(f"check-klog-boot: FAIL: {stage}{exc}", file=sys.stderr)
        if serial is not None:
            print(f"serial log: {serial}", file=sys.stderr)
        return 1

    print(f"check-klog-boot: PASS; logs: {output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

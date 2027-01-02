#!/usr/bin/env python3
"""Host selftest for tools/phonekit/phonekit.py."""

import hashlib
import importlib.util
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

CHECKS = 0
FAILS = 0


def check(name, ok, detail=""):
    global CHECKS, FAILS
    CHECKS += 1
    if not ok:
        FAILS += 1
        print("FAIL %s%s" % (name, (": " + detail) if detail else ""))
    elif os.environ.get("PHONEKIT_TEST_VERBOSE"):
        print("ok   %s" % name)


def expect_error(name, fn):
    try:
        fn()
    except Exception as exc:  # PhoneKitError or ValueError
        check(name, exc.__class__.__name__ == "PhoneKitError", str(exc))
        return
    check(name, False, "did not raise")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def write_exec(path, text):
    path.write_text(text, encoding="utf-8")
    os.chmod(str(path), 0o755)


def bash_path():
    for cand in (os.environ.get("BASH"), shutil.which("bash"), "/usr/bin/bash", "/bin/bash"):
        if cand and Path(cand).exists():
            return cand
    return "bash"


def run_bash(script, *args, cwd=None, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(
        [bash_path(), str(script)] + [str(a) for a in args],
        cwd=str(cwd) if cwd else None, env=e,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )


def main():
    root = Path(__file__).resolve().parents[1]
    tool_path = root / "tools" / "phonekit" / "phonekit.py"
    spec = importlib.util.spec_from_file_location("phonekit", str(tool_path))
    pk = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pk)

    tmp = Path(tempfile.mkdtemp(prefix="phonekit-selftest."))
    try:
        # ---- profiles and helpers -----------------------------------------
        for name in ("huawei", "honor", "oppo", "oneplus", "realme", "xiaomi", "generic"):
            p = pk.get_profile(name)
            check("profile-present-" + name, p["name"] == name and p["display_name"])
        check("profile-case-insensitive", pk.get_profile("HuAwEi")["name"] == "huawei")
        check("profile-huawei-manus", "huawei" in pk.get_profile("huawei")["manufacturers"] and
              "honor" in pk.get_profile("huawei")["manufacturers"])
        check("profile-oppo-manus", "oppo" in pk.get_profile("oppo")["manufacturers"] and
              "oneplus" in pk.get_profile("oppo")["manufacturers"])
        check("profile-generic-no-guard", pk.get_profile("generic")["manufacturers"] == [])
        expect_error("profile-unknown", lambda: pk.get_profile("nokia"))

        # ---- Android boot image v2 ---------------------------------------
        kernel = bytes(((i * 17) % 251) for i in range(5000))
        ramdisk = b"# ramdisk\n" + bytes((i % 256) for i in range(300))
        dtb = bytes((i % 256) for i in range(512))
        boot_v2 = pk.build_boot_image(
            kernel, ramdisk, dtb, page_size=2048, header_version=2,
            cmdline="console=ttyMSM0,115200n8", board="testboard",
        )
        info = pk.parse_boot_image(boot_v2)
        check("bootv2-magic", boot_v2[:8] == b"ANDROID!")
        check("bootv2-header", info["header_version"] == 2)
        check("bootv2-page", info["page_size"] == 2048 and len(boot_v2) % 2048 == 0)
        check("bootv2-sizes", info["kernel_size"] == len(kernel) and
              info["ramdisk_size"] == len(ramdisk) and info["dtb_size"] == len(dtb))
        check("bootv2-bytes", info["kernel"] == kernel and info["ramdisk"] == ramdisk and info["dtb"] == dtb)
        check("bootv2-cmdline-board", info["cmdline"] == "console=ttyMSM0,115200n8" and
              info["name"] == "testboard")
        want_id = hashlib.sha1(kernel + ramdisk + dtb).hexdigest() + "00" * 12
        check("bootv2-sha1-id", info["id"] == want_id, info["id"])
        check("bootv2-total-size", len(boot_v2) == 2048 + 6144 + 2048 + 2048)

        # ---- Android boot image v0 ---------------------------------------
        boot_v0 = pk.build_boot_image(
            kernel, ramdisk, page_size=4096, header_version=0,
            cmdline="androidboot.test=1", board="v0board",
        )
        info0 = pk.parse_boot_image(boot_v0)
        check("bootv0-header", info0["header_version"] == 0)
        check("bootv0-page", info0["page_size"] == 4096 and len(boot_v0) % 4096 == 0)
        check("bootv0-sections", info0["kernel"] == kernel and info0["ramdisk"] == ramdisk and
              info0["dtb_size"] == 0)
        want_id0 = hashlib.sha1(kernel + ramdisk).hexdigest() + "00" * 12
        check("bootv0-sha1-id", info0["id"] == want_id0)
        check("bootv0-size", len(boot_v0) == 4096 + 8192 + 4096)

        # ---- boot image validation ---------------------------------------
        expect_error("boot-empty-kernel", lambda: pk.build_boot_image(b""))
        expect_error("boot-bad-page-small", lambda: pk.build_boot_image(kernel, page_size=1024))
        expect_error("boot-bad-page-nonpow2", lambda: pk.build_boot_image(kernel, page_size=3000))
        expect_error("boot-bad-header-version", lambda: pk.build_boot_image(kernel, header_version=1))
        expect_error("boot-v0-dtb", lambda: pk.build_boot_image(kernel, dtb=dtb, header_version=0))
        expect_error("boot-cmdline-too-long", lambda: pk.build_boot_image(kernel, cmdline="x" * 512))
        expect_error("boot-board-too-long", lambda: pk.build_boot_image(kernel, board="x" * 16))
        expect_error("boot-parse-bad-magic", lambda: pk.parse_boot_image(b"NOTBOOT" + b"\0" * 2000))
        trunc = boot_v2[:2048 + 1000]
        expect_error("boot-parse-truncated-kernel", lambda: pk.parse_boot_image(trunc))

        # ---- package inputs ----------------------------------------------
        system = tmp / "system.img"
        system.write_bytes(bytes((i * 31) % 251 for i in range(9000)))
        rec_bytes = b"RECOVERY-IMAGE-" * 64
        out1 = tmp / "out1"
        outs1 = pk.build_phone_packages(
            "huawei", {"system": system, "boot": boot_v2, "recovery": rec_bytes},
            out1, name="novus", version="0.0.2", codename="HWTEST",
            timestamp=1704067200,
        )
        check("pkg-two-files", len(outs1) == 2)
        fb = out1 / "novus-huawei-0.0.2-fastboot.zip"
        rc = out1 / "novus-huawei-0.0.2-recovery.zip"
        check("pkg-filenames", fb.is_file() and rc.is_file())

        out2 = tmp / "out2"
        outs2 = pk.build_phone_packages(
            "huawei", {"system": system, "boot": boot_v2, "recovery": rec_bytes},
            out2, name="novus", version="0.0.2", codename="HWTEST",
            timestamp=1704067200,
        )
        check("pkg-deterministic-fastboot",
              outs2[0].read_bytes() == fb.read_bytes())
        check("pkg-deterministic-recovery",
              outs2[1].read_bytes() == rc.read_bytes())

        # ---- fastboot zip structure --------------------------------------
        with zipfile.ZipFile(str(fb)) as zf:
            names = set(zf.namelist())
            check("fb-zip-crc", zf.testzip() is None)
            for want in ("images/boot.img", "images/recovery.img", "images/system.img",
                         "manifest.json", "SHA256SUMS", "flash_all.sh", "flash_all.bat",
                         "verify_sha256.ps1", "README.txt"):
                check("fb-entry-" + want, want in names, str(sorted(names)))
            mf = json.loads(zf.read("manifest.json").decode("utf-8"))
            check("fb-manifest-schema", mf["schema"] == pk.SCHEMA and mf["package_type"] == "fastboot")
            check("fb-manifest-profile", mf["profile"] == "huawei" and mf["codename"] == "hwtest")
            check("fb-manifest-guard", mf["manufacturer_allowlist"] == ["huawei", "honor"])
            check("fb-order", [i["partition"] for i in mf["images"]] == ["boot", "recovery", "system"])
            for entry in mf["images"]:
                blob = zf.read(entry["file"])
                check("fb-manifest-size-" + entry["partition"], len(blob) == entry["size"])
                check("fb-manifest-sha-" + entry["partition"],
                      hashlib.sha256(blob).hexdigest() == entry["sha256"])
            sums = zf.read("SHA256SUMS").decode("utf-8").strip().splitlines()
            check("fb-sums-count", len(sums) == 3)
            check("fb-sums-boot", any(line.endswith("  images/boot.img") and
                                      line.startswith(hashlib.sha256(boot_v2).hexdigest())
                                      for line in sums))
            zin = zf.getinfo("flash_all.sh")
            check("fb-script-exec-mode", ((zin.external_attr >> 16) & 0o777) == 0o755)
            sm = zf.read("flash_all.sh").decode("utf-8")
            check("fb-script-codename", 'CODENAME="hwtest"' in sm and "--wipe" in sm)
            check("fb-script-flash-boot", '"$FASTBOOT" flash boot "images/boot.img"' in sm)
            check("fb-script-flash-recovery", '"$FASTBOOT" flash recovery "images/recovery.img"' in sm)
            check("fb-script-flash-system", '"$FASTBOOT" flash system "images/system.img"' in sm)
            check("fb-script-shasums", "sha256sum -c SHA256SUMS" in sm)
            bm = zf.read("flash_all.bat").decode("utf-8")
            check("fb-bat-flash", 'flash boot' in bm and 'images\\boot.img' in bm and
                  'flash system' in bm and 'images\\system.img' in bm)
            check("fb-bat-guard", "CODENAME=hwtest" in bm and "verify_sha256.ps1" in bm)
            rd = zf.read("README.txt").decode("utf-8")
            check("fb-readme-limits", "Limitations" in rd and "unlocked" in rd)
            fb_dir = tmp / "fb_extract"
            fb_dir.mkdir()
            zf.extractall(str(fb_dir))
        os.chmod(str(fb_dir / "flash_all.sh"), 0o755)
        syn = subprocess.run([bash_path(), "-n", str(fb_dir / "flash_all.sh")],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        check("fb-sh-syntax", syn.returncode == 0, syn.stdout)

        # verify_sha256.ps1
        ps = shutil.which("powershell") or shutil.which("powershell.exe") or shutil.which("pwsh")
        if ps:
            r = subprocess.run([ps, "-NoProfile", "-ExecutionPolicy", "Bypass",
                                "-File", str(fb_dir / "verify_sha256.ps1")],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            check("fb-ps1-verify-ok", r.returncode == 0, r.stdout)
            (fb_dir / "images" / "boot.img").write_bytes(b"corrupt")
            r2 = subprocess.run([ps, "-NoProfile", "-ExecutionPolicy", "Bypass",
                                 "-File", str(fb_dir / "verify_sha256.ps1")],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            check("fb-ps1-verify-reject", r2.returncode != 0)
            (fb_dir / "images" / "boot.img").write_bytes(boot_v2)

        # ---- fastboot flash_all.sh simulation ----------------------------
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        fake_fb = bin_dir / "fake-fastboot"
        write_exec(fake_fb, """#!/usr/bin/env bash
printf '%s\\n' "$*" >> "$FASTBOOT_LOG"
if [ "${1:-}" = "getvar" ] && [ "${2:-}" = "product" ]; then
  echo "product: ${FAKE_PRODUCT:-hwtest}" >&2
  exit 0
fi
exit 0
""")
        log = tmp / "fastboot.log"
        env = {"FASTBOOT": str(fake_fb), "FASTBOOT_LOG": str(log), "FAKE_PRODUCT": "hwtest"}
        r = run_bash(fb_dir / "flash_all.sh", cwd=fb_dir, env=env)
        calls = log.read_text(encoding="utf-8").strip().splitlines() if log.exists() else []
        check("fb-sim-ok", r.returncode == 0, r.stdout)
        check("fb-sim-order", calls == [
            "getvar product",
            "flash boot images/boot.img",
            "flash recovery images/recovery.img",
            "flash system images/system.img",
            "reboot",
        ], str(calls))
        log.unlink()
        env["FAKE_PRODUCT"] = "wrongdev"
        r = run_bash(fb_dir / "flash_all.sh", cwd=fb_dir, env=env)
        calls = log.read_text(encoding="utf-8").strip().splitlines() if log.exists() else []
        check("fb-sim-mismatch-rc", r.returncode != 0)
        check("fb-sim-mismatch-noflash", calls == ["getvar product"], str(calls))
        env["FAKE_PRODUCT"] = "hwtest"
        log.unlink()
        r = run_bash(fb_dir / "flash_all.sh", "--wipe", cwd=fb_dir, env=env)
        calls = log.read_text(encoding="utf-8").strip().splitlines() if log.exists() else []
        check("fb-sim-wipe", r.returncode == 0 and "-w" in calls and calls[-1] == "reboot")

        # ---- recovery zip structure --------------------------------------
        with zipfile.ZipFile(str(rc)) as zf:
            names = set(zf.namelist())
            check("rc-zip-crc", zf.testzip() is None)
            for want in ("META-INF/com/google/android/update-binary",
                         "META-INF/com/google/android/updater-script",
                         "payload/boot.img", "payload/recovery.img", "payload/system.img",
                         "manifest.json", "README.txt"):
                check("rc-entry-" + want, want in names)
            mf = json.loads(zf.read("manifest.json").decode("utf-8"))
            check("rc-manifest", mf["schema"] == pk.SCHEMA and mf["package_type"] == "recovery" and
                  mf["profile"] == "huawei" and mf["codename"] == "hwtest")
            check("rc-order", [i["partition"] for i in mf["images"]] == ["boot", "recovery", "system"])
            ub_info = zf.getinfo("META-INF/com/google/android/update-binary")
            check("rc-update-binary-mode", ((ub_info.external_attr >> 16) & 0o777) == 0o755)
            ub = zf.read("META-INF/com/google/android/update-binary")
            check("rc-shebang", ub.startswith(b"#!/sbin/sh\n"))
            check("rc-update-binary-hash-check", b"sha256sum" in ub and b"unzip -t" in ub)
            check("rc-updater-script", b"ui_print" in zf.read("META-INF/com/google/android/updater-script"))
            rc_dir = tmp / "rc_extract"
            rc_dir.mkdir()
            zf.extractall(str(rc_dir))
        upd = rc_dir / "META-INF" / "com" / "google" / "android" / "update-binary"
        os.chmod(str(upd), 0o755)
        syn = subprocess.run([bash_path(), "-n", str(upd)], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True)
        check("rc-sh-syntax", syn.returncode == 0, syn.stdout)

        # ---- recovery update-binary simulation ---------------------------
        getprop = bin_dir / "fake-getprop"
        def set_props(manuf, brand, device):
            write_exec(getprop, """#!/usr/bin/env bash
case "$1" in
  ro.product.manufacturer) echo "%s" ;;
  ro.product.brand) echo "%s" ;;
  ro.product.device) echo "%s" ;;
  ro.build.product) echo "%s" ;;
  *) echo "" ;;
esac
""" % (manuf, brand, device, device))
        set_props("HUAWEI", "HUAWEI", "hwtest")
        byname = tmp / "by-name"
        byname.mkdir()
        payloads = {"boot": boot_v2, "recovery": rec_bytes, "system": system.read_bytes()}
        for part, data in payloads.items():
            (byname / part).write_bytes(b"\0" * len(data))
        envr = {"PHONEKIT_BY_NAME": str(byname), "PHONEKIT_GETPROP": str(getprop)}
        r = run_bash(upd, "3", str(rc), "1", env=envr)
        check("rc-sim-ok", r.returncode == 0, r.stdout)
        for part, data in payloads.items():
            check("rc-sim-flashed-" + part, (byname / part).read_bytes() == data)

        # wrong manufacturer leaves partitions untouched
        set_props("XIAOMI", "XIAOMI", "hwtest")
        for part, data in payloads.items():
            (byname / part).write_bytes(b"\0" * len(data))
        r = run_bash(upd, "3", str(rc), "1", env=envr)
        check("rc-sim-manufacturer-reject", r.returncode != 0 and
              all((byname / p).read_bytes() == b"\0" * len(d) for p, d in payloads.items()))

        # wrong codename rejects
        set_props("HUAWEI", "HUAWEI", "otherdev")
        r = run_bash(upd, "3", str(rc), "1", env=envr)
        check("rc-sim-codename-reject", r.returncode != 0 and
              all((byname / p).read_bytes() == b"\0" * len(d) for p, d in payloads.items()))

        # missing partition preflight prevents partial flash
        set_props("HUAWEI", "HUAWEI", "hwtest")
        for part, data in payloads.items():
            (byname / part).write_bytes(b"\0" * len(data))
        (byname / "system").unlink()
        r = run_bash(upd, "3", str(rc), "1", env=envr)
        check("rc-sim-missing-partition", r.returncode != 0)
        check("rc-sim-no-partial-flash", (byname / "boot").read_bytes() == b"\0" * len(payloads["boot"]))
        (byname / "system").write_bytes(b"\0" * len(payloads["system"]))

        # corrupted zip CRC rejected before any write
        bad_zip = tmp / "bad-recovery.zip"
        bad_data = bytearray(rc.read_bytes())
        bad_data[len(bad_data) // 2] ^= 0xFF
        bad_zip.write_bytes(bad_data)
        for part, data in payloads.items():
            (byname / part).write_bytes(b"\0" * len(data))
        r = run_bash(upd, "3", str(bad_zip), "1", env=envr)
        check("rc-sim-bad-crc-reject", r.returncode != 0 and
              (byname / "boot").read_bytes() == b"\0" * len(payloads["boot"]))

        # generic profile has no manufacturer guard
        outg = tmp / "outg"
        outsg = pk.build_phone_packages(
            "generic", {"boot": boot_v0}, outg, name="novus", version="0.0.2",
            timestamp=1704067200,
        )
        with zipfile.ZipFile(str(outsg[1])) as zf:
            mfg = json.loads(zf.read("manifest.json").decode("utf-8"))
            check("generic-manifest-empty-guard",
                  mfg["manufacturer_allowlist"] == [] and mfg["brand_allowlist"] == [])
            gd = tmp / "generic_extract"
            gd.mkdir()
            zf.extractall(str(gd))
        gup = gd / "META-INF" / "com" / "google" / "android" / "update-binary"
        gby = tmp / "generic-by"
        gby.mkdir()
        (gby / "boot").write_bytes(b"\0" * len(boot_v0))
        set_props("SomeVendor", "SomeBrand", "any")
        r = run_bash(gup, "3", str(outsg[1]), "1",
                     env={"PHONEKIT_BY_NAME": str(gby), "PHONEKIT_GETPROP": str(getprop)})
        check("generic-sim-accept", r.returncode == 0 and (gby / "boot").read_bytes() == boot_v0)

        # ---- CLI: list-profiles / mkboot / inspect-boot / build ----------
        cli = [sys.executable, str(tool_path)]
        r = subprocess.run(cli + ["list-profiles"], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        check("cli-list-profiles", r.returncode == 0 and '"huawei"' in r.stdout and
              '"oppo"' in r.stdout)
        kfile = tmp / "Image"
        kfile.write_bytes(kernel)
        rfile = tmp / "ramdisk.cpio.gz"
        rfile.write_bytes(ramdisk)
        dfile = tmp / "board.dtb"
        dfile.write_bytes(dtb)
        boot_out = tmp / "cli-boot.img"
        r = subprocess.run(cli + ["mkboot", "--kernel", str(kfile), "--ramdisk", str(rfile),
                                  "--dtb", str(dfile), "--cmdline", "console=ttyMSEC",
                                  "--board", "cliboard", "--format", "v2",
                                  "--output", str(boot_out)],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        check("cli-mkboot-ok", r.returncode == 0 and boot_out.is_file(), r.stdout)
        r = subprocess.run(cli + ["inspect-boot", "--image", str(boot_out)],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            iinfo = json.loads(r.stdout)
        except Exception:
            iinfo = {}
        check("cli-inspect-boot", r.returncode == 0 and iinfo.get("header_version") == 2 and
              iinfo.get("dtb_size") == len(dtb) and iinfo.get("name") == "cliboard")

        out_cli = tmp / "out_cli"
        r = subprocess.run(cli + ["build", "--profile", "oppo", "--name", "novus",
                                  "--version", "0.0.2", "--codename", "OPPOTEST",
                                  "--kernel", str(kfile), "--ramdisk", str(rfile),
                                  "--dtb", str(dfile), "--image", "system=" + str(system),
                                  "--output-dir", str(out_cli)],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        check("cli-build-oppo-ok", r.returncode == 0, r.stdout)
        ofb = out_cli / "novus-oppo-0.0.2-fastboot.zip"
        orc = out_cli / "novus-oppo-0.0.2-recovery.zip"
        check("cli-build-oppo-files", ofb.is_file() and orc.is_file())
        if ofb.is_file():
            with zipfile.ZipFile(str(ofb)) as zf:
                b = zf.read("images/boot.img")
                check("cli-oppo-boot-magic", b[:8] == b"ANDROID!")
                bi = pk.parse_boot_image(b)
                check("cli-oppo-boot-parts", bi["dtb_size"] == len(dtb) and
                      bi["ramdisk"] == ramdisk and bi["kernel"] == kernel)
                mf = json.loads(zf.read("manifest.json").decode("utf-8"))
                check("cli-oppo-manifest", mf["profile"] == "oppo" and
                      "oppo" in mf["manufacturer_allowlist"])

        # ---- package validation errors -----------------------------------
        expect_error("pkg-unknown-profile", lambda: pk.build_phone_packages(
            "nokia", {"boot": boot_v0}, tmp / "bad", version="0.0.2", timestamp=1704067200))
        expect_error("pkg-bad-partition", lambda: pk.build_phone_packages(
            "huawei", {"../evil": boot_v0}, tmp / "bad", version="0.0.2", timestamp=1704067200))
        expect_error("pkg-upper-partition", lambda: pk.build_phone_packages(
            "huawei", {"Boot": boot_v0}, tmp / "bad", version="0.0.2", timestamp=1704067200))
        expect_error("pkg-empty-images", lambda: pk.build_phone_packages(
            "huawei", {}, tmp / "bad", version="0.0.2", timestamp=1704067200))
        expect_error("pkg-missing-image", lambda: pk.build_phone_packages(
            "huawei", {"boot": tmp / "missing.img"}, tmp / "bad", version="0.0.2",
            timestamp=1704067200))
        expect_error("pkg-bad-name", lambda: pk.build_phone_packages(
            "huawei", {"boot": boot_v0}, tmp / "bad", name="a/b", version="0.0.2",
            timestamp=1704067200))
        expect_error("pkg-bad-version", lambda: pk.build_phone_packages(
            "huawei", {"boot": boot_v0}, tmp / "bad", version="1 2", timestamp=1704067200))
        expect_error("pkg-bad-codename", lambda: pk.build_phone_packages(
            "huawei", {"boot": boot_v0}, tmp / "bad", codename="bad device",
            version="0.0.2", timestamp=1704067200))
        expect_error("pkg-bad-timestamp", lambda: pk.build_phone_packages(
            "huawei", {"boot": boot_v0}, tmp / "bad", version="0.0.2", timestamp=100))
        expect_error("pkg-no-package", lambda: pk.build_phone_packages(
            "huawei", {"boot": boot_v0}, tmp / "bad", version="0.0.2", timestamp=1704067200,
            make_fastboot=False, make_recovery=False))
        r = subprocess.run(cli + ["build", "--profile", "nokia", "--image",
                                  "boot=" + str(boot_out), "--output-dir", str(tmp / "bad")],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        check("cli-bad-profile-rc", r.returncode == 2 and "unknown profile" in r.stdout)

    finally:
        shutil.rmtree(str(tmp), ignore_errors=True)

    print("[PHONEKIT-TEST] %d checks, %d failures" % (CHECKS, FAILS))
    return 0 if FAILS == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

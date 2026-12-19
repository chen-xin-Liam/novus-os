"""Run section 2.4 host tests and retain reproducible evidence, not hardware sign-off."""
import hashlib
import json
import subprocess
from pathlib import Path

from hostbash import build_root, child_env, host_bash, is_stub, spawn

ROOT = Path(__file__).resolve().parents[1]
# Native cases compile themselves, and mingw ld cannot write an output path
# containing non-ASCII characters, so the cases run from the spelling the
# operator started in (see ci_common.BUILD_ROOT).
BUILD_ROOT = Path(build_root(ROOT))
OUT = ROOT / "out" / "ci"
SUITES = {
    "irq": "0059-0060,0063",
    "xhci-physical": "0059-0060",
    "proc": "0061",
    "time": "0062,0064-0065",
}


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    # The suites are shell scripts; "bash" alone is the WSL launcher on a
    # machine where System32 comes first on PATH, and its "install a distro"
    # advert was being stored as the evidence for all four of them.
    bash = host_bash()

    if is_stub(bash):
        print(f"check-time: no POSIX bash found (resolved {bash!r}); "
              f"set NOVUS_HOST_BASH to one")
        return 1

    report = {}
    env = child_env(shell=bash)
    for suite, items in SUITES.items():
        script = f"scripts/{suite}-selftest.sh"
        log = OUT / f"check-time-{suite}.log"
        with log.open("wb") as stream:
            argv, cwd = spawn(BUILD_ROOT, [bash, script])
            result = subprocess.run(argv, cwd=cwd, env=env,
                                    stdout=stream,
                                    stderr=subprocess.STDOUT, check=False)
        data = log.read_bytes()
        report[suite] = {"items": items, "exit": result.returncode,
                         "log": log.name, "sha256": hashlib.sha256(data).hexdigest()}
        print(f"{suite}: exit={result.returncode} ({log.name})")
        lines = data.decode(errors="replace").splitlines()
        for line in lines[-15 if result.returncode else -3:]:
            print(line)
    (OUT / "check-time.json").write_text(json.dumps(report, indent=2) + "\n",
                                         encoding="utf-8")
    return int(any(row["exit"] for row in report.values()))


if __name__ == "__main__":
    raise SystemExit(main())

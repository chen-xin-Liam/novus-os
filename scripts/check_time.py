"""Run section 2.4 host tests and retain reproducible evidence, not hardware sign-off."""
import hashlib
import json
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "out" / "ci"
SUITES = {
    "irq": "0059-0060,0063",
    "xhci-physical": "0059-0060",
    "proc": "0061",
    "time": "0062,0064-0065",
}


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    report = {}
    for suite, items in SUITES.items():
        script = f"scripts/{suite}-selftest.sh"
        log = OUT / f"check-time-{suite}.log"
        with log.open("wb") as stream:
            result = subprocess.run(["bash", script], cwd=ROOT, stdout=stream,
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

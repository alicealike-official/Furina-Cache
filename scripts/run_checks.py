#!/usr/bin/env python3
"""Run every RefModel check target and print one consolidated PASS/FAIL summary."""
from __future__ import annotations

import subprocess
import sys
from datetime import datetime
from pathlib import Path

REFMODEL = Path(__file__).resolve().parents[1] / "RefModel"
LOG_DIR = REFMODEL / "build" / "check_logs"

CHECK_TARGETS = [
    "run-dcache-mem",
    "run-dcache-wbb",
    "run-dcache-wbb-shared",
    "run-dcache-mshr",
    "run-dcache-mshr-shared",
    "run-dcache-filldata",
    "run-dcache-top",
    "run-dcache-top-full",
    "run-dcache-stage2",
    "run-dcache-subword",
    "run-dcache-perf",
    "run-dcache-perf-matrix",
    "run-dcache-perf-policy",
    "run-dcache-perf-filldata",
    "run-policy",
    "run-memory",
    "run-icache-mem",
    "run-icache-mshr",
    "run-icache-mshr-shared",
    "run-icache-top",
    "run-icache-top-shared",
    "run-icache-stage2",
    "run-icache-perf",
    "run-config-contract",
]


def run_target(target: str, log_path: Path) -> tuple[int, float]:
    started = datetime.now()
    command = ["make", "--no-print-directory", "-C", str(REFMODEL), target]
    with log_path.open("w") as log:
        log.write(f"$ {' '.join(command)}\n")
        log.flush()
        process = subprocess.run(
            command,
            cwd=REFMODEL,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
    elapsed = (datetime.now() - started).total_seconds()
    return process.returncode, elapsed


def main() -> int:
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    total = len(CHECK_TARGETS)
    failed: list[tuple[str, int, Path]] = []
    print(f"RefModel checks: {total} targets, logs -> {LOG_DIR}", flush=True)

    for index, target in enumerate(CHECK_TARGETS, 1):
        log_path = LOG_DIR / f"{target}.log"
        code, elapsed = run_target(target, log_path)
        status = "PASS" if code == 0 else "FAIL"
        print(f"[{index:>2}/{total}] {status} {target} ({elapsed:.2f}s)", flush=True)
        if code != 0:
            failed.append((target, code, log_path))
            tail = log_path.read_text(errors="replace").splitlines()[-20:]
            for line in tail:
                print(f"    {line}", flush=True)

    passed = total - len(failed)
    print("\n========== CHECK SUMMARY ==========")
    for target in CHECK_TARGETS:
        status = "FAIL" if any(target == item[0] for item in failed) else "PASS"
        print(f"{status:<4} {target}")
    print(f"TOTAL={total} PASS={passed} FAIL={len(failed)}")
    if failed:
        print("RESULT: FAIL")
        for target, code, log_path in failed:
            print(f"  {target}: exit={code}, log={log_path}")
        return 1
    print("RESULT: ALL CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())

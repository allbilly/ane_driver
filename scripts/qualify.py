"""Run inside the prepared FreeANE checkout. Does not switch modules."""
from pathlib import Path
import argparse
import subprocess as sp
import sys
import tempfile
import time

power = Path("/sys/class/accel/accel0/device/power")


def resume_cycles():
    for i in range(3):
        deadline = time.monotonic() + 20
        while (power / "runtime_status").read_text().strip() != "suspended":
            if time.monotonic() > deadline:
                raise RuntimeError("ANE did not autosuspend; check other clients")
            time.sleep(0.1)
        before = int((power / "runtime_suspended_time").read_text())
        time.sleep(0.15)
        if int((power / "runtime_suspended_time").read_text()) <= before:
            raise RuntimeError("runtime suspend counter did not advance")
        if sp.check_output([".ci/build/example-matmul"], text=True).strip() != "0.5":
            raise RuntimeError("incorrect first matmul after autosuspend")
        print(f"runtime resume {i+1}: PASS", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--jobs", type=int, default=1000)
    parser.add_argument("--skip-ci", action="store_true")
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[1] / "tests/matrix_stress.cpp"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "stress"
        sp.run(["c++", "-std=c++17", "-Wall", "-Werror", "-O2", "-pthread", "-Iinclude",
                source, ".ci/build/libfreeane.a", "-o", exe], check=True)
        sp.run([exe, str(args.jobs), str(args.seconds)], check=True,
               timeout=max(120, args.seconds + 60))
    resume_cycles()
    if not args.skip_ci:
        sp.run([sys.executable, "scripts/ci_hardware.py", "--bench"], check=True)


if __name__ == "__main__":
    main()

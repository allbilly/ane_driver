"""One correctness check, one warm-up and one forced ANE TG128 measurement."""
import json
import math
import os
from pathlib import Path
import re
import resource
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(Path.cwd()))
from scripts.ci_hardware import plugins, run, smollm


def system_power():
    for label in Path("/sys/class/hwmon").glob("*/power*_label"):
        try:
            if label.read_text().strip() == "Total System Power":
                return label.with_name(label.name.replace("_label", "_input"))
        except OSError:
            continue


def sample(sensor, stop, watts):
    while sensor is not None and not stop.is_set():
        try:
            watts.append(int(sensor.read_text()) / 1e6)
        except (ValueError, OSError):
            watts.clear()
            return
        stop.wait(0.1)


def child_cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


model = smollm()
if subprocess.check_output([".ci/build/example-matmul"], text=True).strip() != "0.5":
    raise RuntimeError("Incorrect matrix multiplication")
sensor = system_power()
for stage in ("warmup", "trial"):
    load = os.getloadavg()[0]
    watts = []
    stop = threading.Event()
    monitor = threading.Thread(target=sample, args=(sensor, stop, watts), daemon=True)
    monitor.start()
    cpu, start = child_cpu(), time.monotonic()
    try:
        out, log = run(plugins, stage, "llama-bench", "-m", model, "-dev", "FreeANE",
                       "-ngl", "99", "-fa", "1", "-p", "0", "-n", "128", "-t", "4",
                       "-r", "1", "-o", "json", "-v", force=True)
    finally:
        elapsed, cpu_time = time.monotonic() - start, child_cpu() - cpu
        stop.set()
        monitor.join()
    row, = json.loads(out)
    if (row["backends"] != "FreeANE" or row["devices"] != "FreeANE" or
            row["n_gpu_layers"] != 99 or row["n_threads"] != 4 or not row["flash_attn"] or
            (row["n_prompt"], row["n_gen"]) != (0, 128) or
            not re.search(r"FreeANE: [1-9]\d* device submissions", log) or
            not math.isfinite(row["avg_ts"]) or row["avg_ts"] <= 0):
        raise RuntimeError("Invalid forced FreeANE TG128 measurement")
print(json.dumps({"tps": row["avg_ts"], "load1": load, "process_s": elapsed,
                  "cpu_core_pct": 100 * cpu_time / elapsed,
                  "system_j_per_run": elapsed * sum(watts) / len(watts) if watts else None}))

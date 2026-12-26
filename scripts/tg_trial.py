"""One correctness check, one warm-up and one forced ANE TG128 measurement."""
import json
import math
import os
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path.cwd()))
from scripts.ci_hardware import plugins, run, smollm

model = smollm()
if subprocess.check_output([".ci/build/example-matmul"], text=True).strip() != "0.5":
    raise RuntimeError("Incorrect matrix multiplication")
for stage in ("warmup", "trial"):
    load = os.getloadavg()[0]
    out, log = run(plugins, stage, "llama-bench", "-m", model, "-dev", "FreeANE",
                   "-ngl", "99", "-fa", "1", "-p", "0", "-n", "128", "-t", "4",
                   "-r", "1", "-o", "json", "-v", force=True)
    row, = json.loads(out)
    if (row["backends"] != "FreeANE" or row["devices"] != "FreeANE" or
            row["n_gpu_layers"] != 99 or row["n_threads"] != 4 or not row["flash_attn"] or
            (row["n_prompt"], row["n_gen"]) != (0, 128) or
            not re.search(r"FreeANE: [1-9]\d* device submissions", log) or
            not math.isfinite(row["avg_ts"]) or row["avg_ts"] <= 0):
        raise RuntimeError("Invalid forced FreeANE TG128 measurement")
print(json.dumps({"tps": row["avg_ts"], "load1": load}))

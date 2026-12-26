"""Run from the prepared FreeANE checkout as a normal user.

python3 ~/ane_driver/scripts/bench_matrix.py --all --run -- bash scripts/ci_bench.sh .ci/llama.cpp

Supply trusted, already built M1 modules. Override paths with --module PROFILE=PATH.
Without --run this only checks the plan. Never unload the permanent DT overlay.
"""
import argparse
import fcntl
import fnmatch
import hashlib
import json
import random
import re
import statistics
import os
from pathlib import Path
import shutil
import signal
import subprocess as sp
import tempfile
import time


kernel = os.uname().release
home = Path.home()
module = Path("/sys/module/ane")
device = Path("/sys/class/accel/accel0/device")
installed = Path("/lib/modules") / kernel / "extra/ane.ko"
defaults = {
    "ane_driver": Path(__file__).resolve().parents[1] / "ane.ko",
    "omarchy-stock": home / "omarchy-ane/ane/ane.ko",
    "omarchy-patched": home / "omarchy-ane-patched/ane/ane.ko",
    "aurora-stock": home / "aurora/drivers/accel/ane/ane.ko",
    "aurora-patched": home / "aurora-patched/drivers/accel/ane/ane.ko",
}


def output(*args):
    return sp.check_output(args, text=True).strip()


def live_id():
    note = (module / "notes/.note.gnu.build-id").read_bytes()
    if note[12:16] != b"GNU\0":
        raise RuntimeError("Unexpected build ID note")
    return note[16:16 + int.from_bytes(note[4:8], "little")].hex()


def verify(expected):
    if (live_id() != expected or (device / "driver/module").resolve() != module
            or not os.access("/dev/accel/accel0", os.R_OK | os.W_OK)):
        raise RuntimeError(f"accel0 unavailable or wrong driver; expected {expected}")


def inspect(path, alias):
    if not path.is_file():
        raise ValueError(f"missing {path}")
    if (output("modinfo", "-F", "name", path) != "ane"
            or output("modinfo", "-F", "vermagic", path).split()[0] != kernel
            or not any(fnmatch.fnmatchcase(alias, a) for a in
                       output("modinfo", "-F", "alias", path).splitlines())):
        raise ValueError(f"incompatible module name, kernel or device: {path}")
    notes = output("readelf", "-n", path)
    for line in notes.splitlines():
        if "Build ID:" in line:
            return line.split()[-1]
    raise ValueError(f"missing build ID: {path}")


def params(privileged=False):
    values = {}
    for path in (module / "parameters").glob("*"):
        if not path.stat().st_mode & 0o200:
            continue
        try:
            values[path.name] = path.read_text().strip()
        except PermissionError:
            values[path.name] = output("sudo", "cat", path) if privileged else None
    return values


def unload():
    sp.run(["sudo", "-v"], check=True)
    if (module / "refcnt").read_text().strip() != "0":
        raise RuntimeError("ANE busy; refusing to unload")
    sp.run(["sudo", "-n", "rmmod", "ane"], check=True)


def load(path, expected, options=()):
    sp.run(["sudo", "insmod", path, *options], check=True)
    sp.run(["udevadm", "settle", "--timeout=10"], check=True)
    verify(expected)


def benchmark(folder, name, bid, command):
    verify(bid)
    folder.mkdir()
    metadata = dict(profile=name, kernel=kernel, build_id=bid, parameters=params(),
                    command=command, status="incomplete")
    for repo in [Path.cwd(), Path(".ci/llama.cpp")]:
        if (repo / ".git").exists():
            metadata[str(repo)] = output("git", "-C", repo, "rev-parse", "HEAD")
    record = folder / "manifest.json"
    record.write_text(json.dumps(metadata, indent=2))
    results = Path(".ci/results")
    before = {p: p.stat().st_mtime_ns for p in results.glob("*") if p.is_file()}
    print(f"Running {name} {bid}", flush=True)
    try:
        with (folder / "benchmark.log").open("w") as log:
            with sp.Popen(command, stdout=log, stderr=sp.STDOUT,
                          start_new_session=True) as child:
                try:
                    code = child.wait()
                except BaseException:
                    if child.poll() is None:
                        os.killpg(child.pid, signal.SIGKILL)
                    raise
                if code:
                    log.flush()
                    print((folder / "benchmark.log").read_text(errors="replace")[-1800:], flush=True)
                    metadata.update(status="failed", exit_code=code)
                    raise sp.CalledProcessError(code, command)
        verify(bid)
        if params() != metadata["parameters"]:
            raise RuntimeError("driver parameters changed during benchmark")
        metadata["status"] = "passed"
    finally:
        (folder / "results").mkdir()
        for p in results.glob("*"):
            if p.is_file() and before.get(p) != p.stat().st_mtime_ns:
                shutil.copy2(p, folder / "results")
        record.write_text(json.dumps(metadata, indent=2))


def check_power_domains(folder, expected):
    """Sample genpd from the parent terminal so sudo can authenticate."""
    status = device / "power/runtime_status"
    deadline = time.monotonic() + 20
    while status.read_text().strip() != "suspended":
        if time.monotonic() > deadline:
            raise RuntimeError("device did not autosuspend after benchmark")
        time.sleep(0.1)
    text = output("sudo", "cat", "/sys/kernel/debug/pm_genpd/pm_genpd_summary")
    states = {fields[0]: fields[1] for line in text.splitlines()
              if len(fields := line.split()) >= 2 and fields[0].startswith("ane_set")}
    print("Idle genpd states:", states, flush=True)
    if not all(states.get(f"ane_set{n}", "").startswith("off") for n in range(1, 6)):
        raise RuntimeError("Could not confirm all five ANE sets powered off")
    if output(".ci/build/example-matmul") != "0.5":
        raise RuntimeError("incorrect output after domain power cycle")
    verify(expected)
    (folder / "power-cycle.json").write_text(json.dumps(states, indent=2))


def check_iova(folder):
    """Check for recycled mappings on two independent opens using a private trace."""
    root = Path("/sys/kernel/tracing/instances") / f"ane-matrix-{os.getpid()}"
    # The two workers block until their PIDs have been selected. No global tracing.
    workers = []
    sp.run(["sudo", "mkdir", root], check=True)
    try:
        for _ in range(2):
            workers.append(sp.Popen(["sh", "-c", "read start && exec .ci/build/example-matmul"],
                                    stdin=sp.PIPE, stdout=sp.PIPE, text=True))
        def write(name, value):
            sp.run(["sudo", "tee", root / name], input=value + "\n",
                   stdout=sp.DEVNULL, text=True, check=True)
        write("set_event_pid", " ".join(str(p.pid) for p in workers))
        write("events/iommu/map/enable", "1")
        write("events/iommu/unmap/enable", "1")
        write("tracing_on", "1")
        for worker in workers:
            out, _ = worker.communicate("start\n", timeout=20)
            if worker.returncode or out.strip() != "0.5":
                raise RuntimeError("incorrect result during IOVA reuse test")
        write("tracing_on", "0")
        trace = output("sudo", "cat", root / "trace")
        # Only retain counts. Trace lines may contain physical addresses.
        released = set()
        recycled = set()
        for line in trace.splitlines():
            match = re.search(r"-(\d+)\s+.*\b(map|unmap): IOMMU: iova=(0x[\da-fA-F]+)", line)
            if not match:
                continue
            pid, action, addr = match.groups()
            if action == "unmap" and int(pid) == workers[0].pid:
                sizes = re.search(r" size=(\d+) unmapped_size=(\d+)", line)
                if sizes and sizes[1] == sizes[2] and int(sizes[1]):
                    released.add(addr)
            if (action == "map" and int(pid) == workers[1].pid and addr in released
                    and re.search(r" size=[1-9]\d*\b", line)):
                recycled.add(addr)
        if not recycled:
            raise RuntimeError("IOVA reuse not confirmed in filtered IOMMU trace")
        print("Recycled IOVA starts across opens:", len(recycled), flush=True)
        (folder / "iova.json").write_text(json.dumps({"recycled_starts": len(recycled)}))
    finally:
        for worker in workers:
            if worker.poll() is None:
                worker.kill()
                worker.wait()
        sp.run(["sudo", "rmdir", root], check=True)


def diagnose(run, plan):
    """Isolate mapping settings without treating incorrect results as timings."""
    failures = []
    for name, (path, bid) in plan.items():
        for mode, batch in [(3, 1), (3, 0), (0, 1), (0, 0)]:
            label = f"{name}-map{mode}-batch{batch}"
            unload()
            load(path, bid, [f"map_mode={mode}", f"map_batch={batch}"])
            if params().get("map_mode") != str(mode) or params().get("map_batch") != "NY"[batch]:
                raise RuntimeError("Mapping options did not take effect")
            folder = run / label
            try:
                benchmark(folder, label, bid, [".ci/build/example-matmul"])
            except sp.CalledProcessError as exc:
                observed = (folder / "benchmark.log").read_text().strip()
                if exc.returncode != 1 or not observed:
                    raise
                # The example prints a single float only after successful submission.
                float(observed)
                print(f"{label}: expected 0.5, got {observed}", flush=True)
                failures.append(label)
                continue
            print(f"{label}: 0.5 OK; checking linked MUL_MAT", flush=True)
            try:
                benchmark(run / (label + "-ops"), label, bid,
                          ["python3", "-c", "from scripts.ci_hardware import check_ops; check_ops('linked')"])
            except sp.CalledProcessError:
                out = folder.with_name(label + "-ops") / "results/linked.out"
                if not out.exists() or "ERR =" not in out.read_text():
                    raise
                failures.append(label)
                print(f"{label}: MUL_MAT failed", flush=True)
            else:
                print(f"{label}: MUL_MAT passed", flush=True)
    if failures:
        raise SystemExit("Incorrect results: " + ", ".join(failures))


def driver_settings(boost=0, retain=False, spin=0, bars=False):
    return dict(boost_idle_ms=str(boost), retain_client="Y" if retain else "N",
                poll_sleep_us="1", poll_spin_us=str(spin), reuse_bars="Y" if bars else "N")


driver_tests = {
    "boost": (driver_settings(), driver_settings(boost=100)),
    "retain": (driver_settings(), driver_settings(retain=True)),
    "combined": (driver_settings(), driver_settings(boost=100, retain=True)),
    "retain-spin": (driver_settings(retain=True), driver_settings(retain=True, spin=20)),
    "retain-bars": (driver_settings(retain=True), driver_settings(retain=True, bars=True)),
    "retain-both": (driver_settings(retain=True), driver_settings(retain=True, spin=20, bars=True)),
    "total": (driver_settings(), driver_settings(retain=True, spin=20, bars=True)),
    "bars-spin": (driver_settings(retain=True, bars=True), driver_settings(retain=True, spin=20, bars=True)),
}

upstream_tests = {
    "omarchy": ({"tq_bar_cache": "0"}, {"tq_bar_cache": "3"}),
    "aurora": ({}, {"reuse_bars": "Y"}),
}

comparisons = {}
for family, (stock, patched) in upstream_tests.items():
    comparisons[family] = (family + "-stock", family + "-patched")
    comparisons[family + "-bars"] = (family + "-stock", family + "-bars")
    comparisons[family + "-spin"] = (family + "-bars", family + "-patched")
    comparisons[family + "-vs-local"] = (family + "-patched", "ane_driver")
comparisons["aurora-sweep"] = ("aurora-patched", "aurora-patched")
comparisons["aurora-boost-off"] = ("aurora-patched", "aurora-patched")


def control_path(family):
    patch = Path(__file__).with_name(f"{family}-bars.patch")
    key = hashlib.sha256(defaults[family + "-stock"].read_bytes() + patch.read_bytes()).hexdigest()
    return home / ".local/state/freeane/bar-controls" / family / key / "ane.ko"


def ab_design(name):
    if name in driver_tests:
        return ("ane_driver", "ane_driver"), driver_tests[name]
    if name == "spin":
        return (), None
    keys = comparisons[name]
    def config(key, arm):
        if key == "ane_driver":
            return driver_tests["total"][1]
        family, variant = key.split("-")
        settings = upstream_tests[family][int(variant != "stock")].copy()
        if key == "aurora-patched":
            settings["skip_sweep"] = "N" if name == "aurora-spin" or (
                name == "aurora-sweep" and arm == "A") else "Y"
            if name == "aurora-boost-off":
                settings["boost_idle_ms"] = "100" if arm == "A" else "0"
        return settings
    return keys, tuple(map(config, keys, "AB"))


def paired_test(args, run, plan, initial, alias):
    rng = random.Random(args.seed)
    pairs = ["AB", "BA"] * (args.pairs // 2)
    rng.shuffle(pairs)
    print("Order:", " ".join(pairs), flush=True)
    spin = module / "parameters/poll_spin_us"
    local = args.ab == "spin"
    keys, arms = ab_design(args.ab)
    previous = spin.read_text().strip() if local else None
    def set_spin(value):
        sp.run(["sudo", "tee", spin], input=value + "\n", text=True,
               stdout=sp.DEVNULL, check=True)
        if spin.read_text().strip() != value:
            raise RuntimeError("poll_spin_us did not change")
    if local and params()["poll_sleep_us"] == "0":
        raise RuntimeError("poll_sleep_us must be nonzero for a bounded polling test")
    (run / "design.json").write_text(json.dumps(dict(test=args.ab, seed=args.seed,
        pairs=pairs, previous_spin=previous, arms=arms, modules=keys,
        metric="forced tg128 tok/s"), indent=2))
    ratios = []
    references = {}
    checked = set()
    try:
        for i, order in enumerate(pairs, 1):
            scores = {}
            for arm in order:
                if local:
                    verify(initial)
                    set_spin("0" if arm == "A" else "20")
                    bid = initial
                else:
                    expected = arms["AB".index(arm)]
                    key = keys["AB".index(arm)]
                    path, bid = plan[key]
                    if inspect(path, alias) != bid:
                        raise RuntimeError("module changed during trial")
                    options = []
                    if key in ("ane_driver", "aurora-patched"):
                        options = [f"{k}={v}" for k, v in expected.items()]
                    unload()
                    load(path, bid, options)
                settings = params()
                if local:
                    settings.pop("poll_spin_us")
                else:
                    for key, value in expected.items():
                        if settings.pop(key, None) != value:
                            raise RuntimeError(f"{key}={value} did not take effect")
                    if arm not in checked:
                        benchmark(run / f"check-{arm}", arm, bid, ["python3", "-c",
                            "from scripts.ci_hardware import check_ops; check_ops('linked'); check_ops('dl')"])
                        checked.add(arm)
                group = arm if args.ab.endswith("-vs-local") else "shared"
                if settings != references.setdefault(group, settings):
                    raise RuntimeError("Other module parameters differ between trials")
                label = f"{i:03}-{arm}"
                folder = run / label
                benchmark(folder, label, bid, ["python3", str(Path(__file__).with_name("tg_trial.py").resolve())])
                result = json.loads((folder / "benchmark.log").read_text().splitlines()[-1])
                scores[arm] = result["tps"]
                print(label, result, flush=True)
            ratios.append(100 * (scores["B"] / scores["A"] - 1))
            print(f"Pair {i}: {ratios[-1]:+.2f}%", flush=True)
    finally:
        if local and spin.read_text().strip() != previous:
            set_spin(previous)
    # Resample whole pairs, preserving the balance of AB and BA orders.
    groups = [[r for r, o in zip(ratios, pairs) if o == order] for order in ("AB", "BA")]
    samples = sorted(statistics.median(rng.choices(groups[0], k=len(groups[0])) +
                                       rng.choices(groups[1], k=len(groups[1]))) for _ in range(10000))
    report = dict(paired_percent=ratios, median_percent=statistics.median(ratios),
                  bootstrap95=[samples[250], samples[9749]], wins=sum(r > 0 for r in ratios),
                  order_medians=dict(zip(("AB", "BA"), map(statistics.median, groups))))
    for arm in "AB":
        rows = [json.loads(f.read_text().splitlines()[-1])
                for f in run.glob(f"[0-9]*-{arm}/benchmark.log")]
        report[arm] = {key: statistics.median(row[key] for row in rows)
                       for key in ("tps", "cpu_core_pct", "system_j_per_run")
                       if rows and all(row.get(key) is not None for row in rows)}
        print(arm, "medians", report[arm], flush=True)
    (run / "summary.json").write_text(json.dumps(report, indent=2))
    print(f"B vs A: median {report['median_percent']:+.2f}%, approximate 95% bootstrap interval "
          f"[{samples[250]:+.2f}%, {samples[9749]:+.2f}%], B won {report['wins']}/{args.pairs}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--all", action="store_true", help="require all five candidates")
    parser.add_argument("--ab", choices=["spin", *comparisons, *driver_tests], help="paired forced TG128 trials")
    parser.add_argument("--optimized", action="store_true", help="use retention, BAR reuse and 20 us spin on the local --all candidate")
    parser.add_argument("--check-domains", action="store_true", help="check genpd after each --all test (requires debugfs)")
    parser.add_argument("--check-iova", action="store_true", help="confirm IOVA reuse via private tracefs instance")
    parser.add_argument("--pairs", type=int, default=20)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--diagnose", action="store_true", help="probe stock M1 mapping modes only")
    parser.add_argument("--module", action="append", default=[], metavar="PROFILE=PATH")
    parser.add_argument("--run", action="store_true", help="execute; otherwise preflight only")
    parser.add_argument("--artifacts-only", action="store_true", help="check builds without checking active topology")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if (args.optimized or args.check_domains or args.check_iova) and not args.all:
        parser.error("--optimized, --check-domains and --check-iova require --all")
    if args.artifacts_only and args.run:
        parser.error("--artifacts-only cannot be used with --run")
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if args.ab:
        if args.all or args.diagnose or args.module or command or args.pairs < 4 or args.pairs % 2:
            parser.error("--ab requires an even pair count >=4 and no other profiles or command")
        command = [".ci/build/example-matmul"]
        if not Path(command[0]).exists() or not Path(".ci/dl/bin/llama-bench").exists():
            parser.error("run from the prepared ~/freeane-matrix checkout")
    if args.diagnose:
        if args.all or args.module or command:
            parser.error("--diagnose takes no profiles or benchmark command")
        command = [".ci/build/example-matmul"]
    if os.geteuid() == 0 or (args.run and not command):
        parser.error("run as normal user; specify benchmark after -- for --run")
    paths = defaults.copy() if args.all else {}
    if args.ab:
        keys, arms = ab_design(args.ab)
        paths = {k: defaults[k] if k in defaults else control_path(k.split("-")[0]) for k in keys}
        for arm, key, settings in zip("AB", keys, arms or ()):
            print(arm, key, settings, flush=True)
    if args.diagnose:
        paths = {k: v for k, v in defaults.items() if k.endswith("-stock")}
    for item in args.module:
        key, _, path = item.partition("=")
        if key not in defaults or not path:
            parser.error(f"expected PROFILE=PATH for one of {list(defaults)}")
        paths[key] = Path(path).expanduser().resolve()
    root = home / ".local/state/freeane/matrix"
    root.mkdir(parents=True, exist_ok=True)
    lock = (root / ".lock").open("a")
    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    initial = live_id()
    verify(initial)
    alias = (device / "modalias").read_text().strip()
    print("current", initial, flush=True)
    original = installed
    if paths and not args.artifacts_only:
        archived = home / ".local/state/freeane/driver-builds" / kernel / initial / "ane.ko"
        for candidate in (installed, defaults["ane_driver"], archived):
            if not candidate.is_file():
                continue
            try:
                matches = inspect(candidate, alias) == initial
            except ValueError:
                continue
            if matches:
                original = candidate
                break
        else:
            parser.error("no installed, local or archived recovery module matches the live build ID")
        print("recovery", original, flush=True)
    plan = {}
    errors = []
    for name, path in paths.items():
        try:
            bid = inspect(path, alias)
            print(name, bid, path, flush=True)
            plan[name] = (path, bid)
        except ValueError as exc:
            errors.append(f"{name}: {exc}")
    if errors:
        parser.error("\n".join(errors))
    if args.ab in driver_tests or args.optimized or (args.ab and args.ab.endswith("-vs-local")):
        names = output("modinfo", "-F", "parmtype", paths["ane_driver"]).splitlines()
        if not {"retain_client:bool", "boost_idle_ms:uint", "reuse_bars:bool"}.issubset(names):
            parser.error("rebuild ane.ko with boost_idle_ms, reuse_bars and retain_client support")
    if args.artifacts_only:
        return
    # All candidates on this branch require three Linux-managed DARTs.
    node = device / "of_node"
    if plan:
        if b"apple,t8103-ane" not in (node / "compatible").read_bytes().split(b"\0"):
            parser.error("matrix requires T8103")
        entries = (node / "iommus").read_bytes()
        # Each T8103 DART specifier is a phandle followed by one stream ID.
        providers = [node.resolve().parent / f"iommu@26b8{i}0000" for i in range(3)]
        if (len(entries) != 24 or len({entries[i:i+4] for i in range(0, 24, 8)}) != 3 or
                any(not (p / "phandle").exists() or
                    entries[i*8:i*8+8] != (p / "phandle").read_bytes() + bytes(4)
                    for i, p in enumerate(providers))):
            parser.error("matrix requires DART0/1/2 on stream 0; active overlay incompatible. No modules changed.")
    if not args.run:
        return
    run = Path(tempfile.mkdtemp(dir=root, prefix=time.strftime("%Y%m%d-%H%M%S-")))
    print(run, flush=True)
    benchmark(run / "current", "current", initial, command)
    if args.check_domains:
        check_power_domains(run / "current", initial)
    if args.check_iova:
        check_iova(run / "current")
    if not plan and not args.ab:
        return
    saved = params(True)
    (run / "restore.json").write_text(json.dumps(saved, indent=2))
    verify(initial)
    def interrupt(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, interrupt)
    signal.signal(signal.SIGHUP, interrupt)
    if args.ab == "spin":
        # Never unload a module for a parameter-only trial.
        paired_test(args, run, plan, initial, alias)
        verify(initial)
        if params(True) != saved:
            raise RuntimeError("original parameters were not restored")
        return
    try:
        if args.ab:
            paired_test(args, run, plan, initial, alias)
            return
        if args.diagnose:
            diagnose(run, plan)
            return
        for name, (path, bid) in plan.items():
            if inspect(path, alias) != bid:
                raise RuntimeError(f"{path} changed since preflight")
            unload()
            settings = driver_tests["total"][1] if args.optimized and name == "ane_driver" else {}
            load(path, bid, [f"{k}={v}" for k, v in settings.items()])
            if not settings.items() <= params().items():
                raise RuntimeError("optimized settings did not take effect")
            benchmark(run / name, name, bid, command)
            if args.check_domains:
                check_power_domains(run / name, bid)
            if args.check_iova:
                check_iova(run / name)
    finally:
        for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            signal.signal(sig, signal.SIG_IGN)
        if not module.exists() or live_id() != initial or params(True) != saved:
            print(f"Restoring {original} {initial}", flush=True)
            if inspect(original, alias) != initial:
                raise RuntimeError("recovery module changed")
            if module.exists():
                unload()
            load(original, initial, [f"{k}={v}" for k, v in saved.items()])
        verify(initial)
        if params(True) != saved:
            raise RuntimeError("original parameters were not restored")


if __name__ == "__main__":
    main()

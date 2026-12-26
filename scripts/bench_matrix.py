"""Run from the prepared FreeANE checkout as a normal user.

python3 ~/ane_driver/scripts/bench_matrix.py --all --run -- bash scripts/ci_bench.sh .ci/llama.cpp

Supply trusted, already built M1 modules. Override paths with --module PROFILE=PATH.
Without --run this only checks the plan. Never unload the permanent DT overlay.
"""
import argparse
import fcntl
import fnmatch
import json
import random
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
}

upstream_tests = {
    "omarchy": ({"tq_bar_cache": "0"}, {"tq_bar_cache": "3"}),
    "aurora": ({}, {"reuse_bars": "Y"}),
}


def paired_test(args, run, plan, initial, alias):
    rng = random.Random(args.seed)
    pairs = ["AB", "BA"] * (args.pairs // 2)
    rng.shuffle(pairs)
    print("Order:", " ".join(pairs), flush=True)
    spin = module / "parameters/poll_spin_us"
    local = args.ab == "spin"
    driver_test = args.ab in driver_tests
    arms = driver_tests.get(args.ab, upstream_tests.get(args.ab))
    previous = spin.read_text().strip() if local else None
    def set_spin(value):
        sp.run(["sudo", "tee", spin], input=value + "\n", text=True,
               stdout=sp.DEVNULL, check=True)
        if spin.read_text().strip() != value:
            raise RuntimeError("poll_spin_us did not change")
    if local and params()["poll_sleep_us"] == "0":
        raise RuntimeError("poll_sleep_us must be nonzero for a bounded polling test")
    (run / "design.json").write_text(json.dumps(dict(test=args.ab, seed=args.seed,
        pairs=pairs, previous_spin=previous, arms=arms,
        metric="forced tg128 tok/s"), indent=2))
    ratios = []
    reference = None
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
                    key = "ane_driver" if driver_test else args.ab + ("-stock" if arm == "A" else "-patched")
                    path, bid = plan[key]
                    if inspect(path, alias) != bid:
                        raise RuntimeError("module changed during trial")
                    options = []
                    if driver_test:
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
                if reference is None:
                    reference = settings
                if settings != reference:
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
    (run / "summary.json").write_text(json.dumps(report, indent=2))
    print(f"B vs A: median {report['median_percent']:+.2f}%, approximate 95% bootstrap interval "
          f"[{samples[250]:+.2f}%, {samples[9749]:+.2f}%], B won {report['wins']}/{args.pairs}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--all", action="store_true", help="require all five candidates")
    parser.add_argument("--ab", choices=["spin", "omarchy", "aurora", *driver_tests], help="paired forced TG128 trials")
    parser.add_argument("--pairs", type=int, default=20)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--diagnose", action="store_true", help="probe stock M1 mapping modes only")
    parser.add_argument("--module", action="append", default=[], metavar="PROFILE=PATH")
    parser.add_argument("--run", action="store_true", help="execute; otherwise preflight only")
    parser.add_argument("--artifacts-only", action="store_true", help="check builds without checking active topology")
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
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
        paths = {k: v for k, v in defaults.items() if k.startswith(args.ab + "-")}
        if args.ab in driver_tests:
            paths = {"ane_driver": defaults["ane_driver"]}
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
    if args.ab in driver_tests:
        for arm, settings in zip("AB", driver_tests[args.ab]):
            print(arm, settings, flush=True)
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
            load(path, bid)
            benchmark(run / name, name, bid, command)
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

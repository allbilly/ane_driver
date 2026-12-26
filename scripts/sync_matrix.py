"""Refresh both source pairs before building. Never reset a user's Git changes."""
import argparse
import concurrent.futures
import json
from pathlib import Path
import shutil
import subprocess as sp
import tempfile

home = Path.home()
scripts = Path(__file__).resolve().parent
stock = home / "omarchy-ane"
patched = home / "omarchy-ane-patched"
aurora = home / "aurora"
aurora_p = home / "aurora-patched"
opatch = scripts / "omarchy-poll.patch"
apatch = scripts / "aurora-poll.patch"
obar = scripts / "omarchy-bars.patch"
abar = scripts / "aurora-bars.patch"
asweep = scripts / "aurora-sweep.patch"


def git(repo, *args):
    return sp.check_output(["git", "-C", repo, *args], text=True).strip()


def download(url):
    return sp.check_output(["curl", "-fsSL", "--max-time", "60", "--retry", "2", url])


def verify_pair(base, other, folder, poll, bars, revision=None):
    """Upgrade only exact prefixes of the known patch series."""
    paths = [Path(folder) / name for name in ("ane.h", "ane_tm.c")]
    stages = [poll, bars]
    if bars == abar:
        paths.append(Path(folder) / "ane_drv.c")
        stages.append(asweep)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        (root / folder).mkdir(parents=True)
        for path in paths:
            data = ((base / path).read_bytes() if revision is None else
                    sp.check_output(["git", "-C", base, "show", f"{revision}:{path}"]))
            (root / path).write_bytes(data)
        actual = [(other / p).read_bytes() for p in paths] if other else None
        remaining = None
        for i, stage in enumerate(stages):
            git(root, "apply", stage)
            if actual == [(root / p).read_bytes() for p in paths]:
                remaining = stages[i+1:]
        if other is None:
            return
        if remaining is None:
            raise SystemExit(f"Unexpected edits in {other}; refusing to overwrite")
        for stage in remaining:
            git(other, "apply", stage)


def refresh_aurora(sha):
    # Keep the previous trees, including binaries and any local edits.
    with tempfile.TemporaryDirectory(dir=home) as tmp:
        new = Path(tmp) / "stock"
        other = Path(tmp) / "patched"
        files = ["drivers/accel/ane/" + f for f in
                 "Makefile ane.h ane_tm.h ane_drv.c ane_tm.c ane_dart.c ane_perf.c ane_boost.c ane_pm.h ane_stats.h ane_mem.h".split()]
        files += ["include/uapi/drm/ane_accel.h", "include/linux/soc/apple/pmp-report.h"]

        def fetch(name):
            path = new / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(download(f"https://raw.githubusercontent.com/aurora-silicon/linux/{sha}/{name}"))

        with concurrent.futures.ThreadPoolExecutor(5) as pool:
            list(pool.map(fetch, files))
        (new / "REVISION").write_text(sha + "\n")
        shutil.copytree(new, other)
        git(other, "apply", apatch)
        git(other, "apply", abar)
        git(other, "apply", asweep)
        backup = Path(tempfile.mkdtemp(prefix="aurora-previous-", dir=home))
        print("Previous Aurora pair:", backup, flush=True)
        for old, fresh in [(aurora, new), (aurora_p, other)]:
            old.rename(backup / old.name)
            fresh.rename(old)


def main():
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--offline", action="store_true", help="use local revisions")
    mode.add_argument("--check", action="store_true", help="report stale sources without updating or building")
    args = parser.parse_args()
    current = git(stock, "rev-parse", "HEAD")
    old = (aurora / "REVISION").read_text().strip()
    if any((tree / ".git").exists() or tree.is_symlink() for tree in (aurora, aurora_p)):
        raise SystemExit("Expected extracted Aurora sources, not checkouts or links")
    if old != (aurora_p / "REVISION").read_text().strip():
        raise SystemExit("Aurora revisions differ")
    if git(stock, "branch", "--show-current") != "main" or git(stock, "status", "--porcelain"):
        raise SystemExit("Omarchy stock must be clean and on main")
    if git(patched, "branch", "--show-current") or git(patched, "rev-parse", "HEAD") != current:
        raise SystemExit("Expected detached Omarchy worktree at stock HEAD")
    target, remote = current, old
    if not args.offline:
        git(stock, "fetch", "origin", "main")
        target = git(stock, "rev-parse", "FETCH_HEAD")
        git(stock, "merge-base", "--is-ancestor", current, target)
        remote = json.loads(download("https://api.github.com/repos/aurora-silicon/linux/commits/HEAD"))["sha"]
    print(f"Omarchy {current} -> {target}\nAurora  {old} -> {remote}", flush=True)
    if args.check:
        raise SystemExit(int(current != target or old != remote))
    if (git(patched, "diff", "--cached", "--name-only") or
            git(patched, "ls-files", "--others", "--exclude-standard") or
            set(git(patched, "diff", "--name-only").splitlines()) - {"ane/src/ane_tm.c", "ane/src/ane.h"}):
        raise SystemExit("Unexpected Omarchy worktree changes")
    verify_pair(stock, patched, "ane/src", opatch, obar, current)
    verify_pair(aurora, aurora_p, "drivers/accel/ane", apatch, abar)
    if current != target:
        verify_pair(stock, None, "ane/src", opatch, obar, target)
        git(patched, "apply", "-R", obar)
        git(patched, "apply", "-R", opatch)
        try:
            git(patched, "switch", "--detach", target)
            git(stock, "merge", "--ff-only", target)
        except sp.CalledProcessError:
            git(patched, "switch", "--detach", current)
            raise
        finally:
            git(patched, "apply", opatch)
            git(patched, "apply", obar)
    if old != remote:
        refresh_aurora(remote)


if __name__ == "__main__":
    main()

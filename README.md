# ANE runtime device tree overlay and loadable KMD

**Experimental T8103 three-DART pair.** Keep `ane_dt.ko` and `ane.ko` from
this build together. Do not install over the known-good pair. The runtime
overlay persists until reboot. Start on a fresh boot with the old overlay
and driver prevented from autoloading. Check the three DART bindings and
the shared IRQ before running `example-matmul` (expected `0.5`). Stop on
any fault or incorrect output. Reboot with the original modules to revert.
Before merging, test allocation/free and IOVA reuse, repeated inference,
physical power cycling, suspend/resume, and llama.cpp correctness on M1.

## Decode experiments

See [T8103 review branches and measurements](docs/t8103-series.md) for
the individual commits, tested upstream bases and remaining hardware checks.

`boost_idle_ms=100` requests the maximum CPU policy frequency during engine
execution and holds the request for 100 ms after the last job. This can
raise power use. Set `boost_idle_ms=0` to disable it. The governor and
thermal limits remain in control. The implementation is adapted from
Aurora Linux `1f8601e72b01` (`drivers/accel/ane/ane_boost.c`).

`retain_client=0` keeps per-job DMA isolation. For trusted workloads only,
`retain_client=1` lets a job access other previously mapped buffers belonging
to the same DRM client, including callers sharing a file descriptor. A
client change or mixed-owner job forces a mapping sweep. Disabling retention
takes effect at the next submission. Buffer destruction still unmaps the BO.

From a prepared FreeANE checkout on a three-DART boot, run
`python3 ~/ane_driver/scripts/bench_matrix.py --ab combined --pairs 20 --run`.
Both arms load the same local module. A disables both features; B enables
both. Use `--ab boost` or `--ab retain` for the isolated comparisons.
The runner needs sudo to switch modules. Keep the recovery binary intact.

For incremental decode tests use `--ab retain-spin`, `--ab retain-bars`,
or `--ab retain-both`. Both arms retain same-client buffers with CPU boost
disabled. A uses no initial spin and rewrites all BARs. B adds a 20 µs
initial spin, BAR reuse, or both, respectively. The sleep interval stays
at 1 µs. `combined` still means boost plus retention.

### Patched Omarchy and Aurora modules

The matrix calls Joshua Warren's standalone `omarchy-ane` driver `omarchy`
and the `aurora-silicon/linux` driver `aurora`. Official Omarchy Mac images
use a separately pinned `linux-aurora` kernel. See
[driver sources and contribution targets](docs/t8103-series.md#driver-sources-and-contribution-targets)
for how these relate.

Both experimental M1 builds apply `scripts/*-poll.patch` followed by
`scripts/*-bars.patch`. The first adds one initial spin window of up to
20 µs per job. The second skips unchanged queue BAR1 writes on T8103.
Aurora additionally applies `scripts/aurora-sweep.patch`. Its default
`skip_sweep=1` skips job tagging and the mapped-list scan only for repeated
jobs owned entirely by the cached DRM client. Client switches, mixed
ownership and disabled caching use Aurora's original scan. Submit errors
and task manager enable clear the cached owner. The mapping policy,
DMA permissions, buffer lifetimes and default CPU boost are unchanged.

| A/B test | A: stock | B: patched | Tested source base |
| --- | --- | --- | --- |
| `omarchy` | `tq_bar_cache=0` | `tq_bar_cache=3`, 20 µs spin | `886bd429a97a` |
| `aurora` | Write all BARs, scan every job | `reuse_bars=1`, 20 µs spin, `skip_sweep=1` | `1f8601e72b01` |

Omarchy modes 1 (skip unchanged zeros) and 2 (readback audit) remain
available. In both builds the first enqueue and queue changes rewrite all
BARs. Each enqueue invalidates the shadow until clean completion. Task
manager enable, including resume and recovery, invalidates it too. A
changed word is always written, including transitions back to zero.
The patched drivers still write queue status, descriptor size, address,
and NID every time.

With the prepared sibling source trees, build and test from `~/ane_driver`:

```bash
bash scripts/build_matrix.sh --offline
python3 tests/matrix_bars.py
python3 tests/aurora_sweep.py
```

`--offline` preserves the local source revisions. Without it, the build
checks upstream first. The updater recognizes the older polling-only
trees and applies BAR reuse before building. Keep local changes to these
files in the patch series. The enqueue test uses simulated registers.
On kernels without the Aurora PMP exports, both Aurora builds use the
same optional-provider fallback.

For hardware testing, start on a verified three-DART boot with an idle
ANE, a matching recovery module, and a FreeANE build accepting M1 ABI 1:

```bash
cd ~/freeane-matrix
sudo -v
for driver in omarchy aurora; do
    python3 ~/ane_driver/scripts/bench_matrix.py --ab "$driver" --pairs 20 --run || break
done
```

The runner checks linked and dynamic MUL_MAT correctness once per arm,
then measures forced TG128 in balanced, shuffled AB/BA pairs. Each trial
includes a small matmul check and a discarded warm-up. Results go under
`~/.local/state/freeane/matrix/`. Each comparison measures the full patch
series for that driver.

On the local `ane_driver` build `5fcb4f6c`, `retain-both` measured 81.90
versus 95.92 tokens/s (arm medians), with a median paired change of
+16.85% over 20 pairs on SmolLM2-135M F16. This result applies only to
`ane_driver`. The same benchmark on 2026-12-26 compared each upstream
stock build against its own BAR reuse + polling build. These measurements
predate Aurora's same-client scan optimization:

| Driver | Stock → patched build ID | A → B median tok/s | Median paired change (approx. 95% bootstrap interval) | Wins |
| --- | --- | --- | --- | --- |
| Omarchy | `53b54e37` → `c8c5f23f` | 78.89 → 94.45 | +16.93% (+15.88 to +23.33%) | 19/20 |
| Aurora | `04aa7659` → `26bea69d` | 65.19 → 76.65 | +17.89% (+12.36 to +23.86%) | 15/20 |

Both arms passed linked and dynamic MUL_MAT. These are within-driver
comparisons; the runs had different host loads. llama.cpp `012ae5e2`,
FreeANE `00fb5817` with local T8103 ABI 1 discovery, kernel `7.3.8+`.

### Hardware qualification

The six profiles in `20261226-150239-e5exz8la` passed two-client stress,
three runtime resumes each, IOVA reuse, SET domain checks, both 116-case
suites and exact eight-token completion. Aurora `26bea69d` in that run
predates sweep skipping. On Aurora `1309f632`, enabling sweep skipping
improved forced TG128 by 3.22% (20/20 pairs). Both arms passed operator
checks. The full stability suite still needs repeating on that build.
From an idle three-DART boot:

```bash
cd ~/ane_driver
bash scripts/build_matrix.sh --offline
cd ~/freeane-matrix
bash ~/ane_driver/scripts/validate_matrix.sh --check
bash ~/ane_driver/scripts/validate_matrix.sh --run
```

The full run uses sudo for module switching and kernel observations. It
tests the starting module, local optimized module, and both upstream pairs.
`STRESS_SECONDS` defaults to 120 per profile. Two clients continually
allocate and release weight plans and check every result. The runner checks
autosuspend, linked/dynamic operators, exact text, PP512 and TG128. Inspect
the PP512 medians for regressions; no automatic slowdown threshold is set.
Where available, a private tracefs instance checks for recycled IOVA starts
between two processes and debugfs checks the five SET domains report off
before a correct resume. Missing kernel interfaces produce explicit skips.
Runtime suspend alone does not prove physical power gating.

`PAIRS` defaults to 20 per comparison. The additional `--ab` modes are:

* `total`: local strict baseline vs retention, reuse and spin (boost off).
* `bars-spin`: local retention + reuse vs adding the spin.
* `omarchy-bars`, `aurora-bars`: stock vs BAR-only control, built from
  stock plus the BAR patch in temporary build directories.
* `omarchy-spin`, `aurora-spin`: BAR-only control vs adding polling.
  Aurora sweep skipping is disabled for this comparison.
* `aurora-sweep`: same patched binary, `skip_sweep=0` vs `1`.
* `aurora-boost-off`: sweep enabled, `boost_idle_ms=100` vs `0`.
* `omarchy-vs-local`, `aurora-vs-local`: patched upstream vs optimized
  local settings. These compare whole configurations.

`summary.json` reports medians including child CPU time as a percentage
of one core and estimated whole-system joules per benchmark invocation
when the SMC sensor is available. This includes startup, warm-up inside
llama-bench and other machine activity; it does not measure ANE-only energy.

The suite never initiates system sleep or induces hardware faults. On a
supervised test host, save work, verify a wake source, then use
`systemctl suspend`. After waking, rerun `python3 ~/ane_driver/scripts/qualify.py`
from the FreeANE checkout and inspect the kernel log. Live fault recovery
and physical rail measurements remain separate hardware checks.

## Known issues

- [ ] [H13 performance counter access](docs/h13-counters.md) remains blocked. Both one-shot probes are retired.

This standalone driver was extracted from [allbilly/ane](https://github.com/allbilly/ane/blob/ec00e48bb3312b5df4a63dfd2fa48a9a42334ac2/kmod/README.md). Stock Asahi device trees omit its
ANE, DART and six power controller nodes. This package supplies those resources
with a runtime overlay; the kernel image and boot DTB do not need to be rebuilt.

This overlay supports **base M1 (T8103)**. M1 Pro/Max and M2 or later need their
own resource definitions. It requires `CONFIG_OF_OVERLAY=y`,
`CONFIG_OF_DYNAMIC=y`, `CONFIG_DRM_ACCEL=y`, and the stock Apple AIC, DART and
PMGR drivers. The Fedora Asahi 6.17.12 and 6.19.14 development packages inspected
on this machine enable these options.

## Build and install

Install `gcc`, `make`, `dtc`, `python3`, and the **kernel development files
matching `uname -r`**. On Fedora Asahi, the matching package is normally
`kernel-16k-devel`. A custom kernel can use its already built source tree via
`KDIR=/path/to/linux`. This build uses its own ANE UAPI header and does not write
into the kernel source or headers.

The build checks `include/config/kernel.release` against `KVER` and requires
`Module.symvers`. For a compile-only check against another installed kernel,
use `make KVER=<release>`. Never load that build on a different kernel.

Choose either the manual installation below or [DKMS](#dkms). Do not mix
them for the same kernel. For manual installation from the repository root:

```bash
make -j"$(nproc)"
sudo make install
sudo modprobe ane
ls -l /dev/accel/
```

`modprobe ane` loads the following dependencies:

1. The stock `apple-dart` driver.
2. `ane_dt.ko`, which resolves the existing AIC and ANE power controller
   phandles from the running tree and calls `of_overlay_fdt_apply()` with the
   embedded overlay.
3. `ane.ko`, which binds to the new accelerator node.

The overlay adds `ane_base`, `ane_set1` through `ane_set5`, DARTs at
`0x26b800000`, `0x26b810000`, `0x26b820000`, and the ANE engine at `0x26bc04000`. It uses AIC
interrupts 416 and 417 and DART stream 0. Those resources come from
[Eileen Yoon's T8103 device tree patch](https://github.com/eiln/linux/commit/bf6651bb55212f2cfab573bd0d49bf5c601b4703).
Existing boot ANE nodes are used as-is; conflicting partial trees are refused.

The installed udev rule gives the `render` group and an active local user
session access to the ANE device. For SSH access, join the `render` group and
start a new login session, or grant a temporary ACL:

```bash
sudo setfacl -m "u:$USER:rw" /dev/accel/accel0
```

## DKMS

For a fresh base M1 installation, install DKMS and the build dependencies
above. On Fedora Asahi with the distribution kernel:

```bash
sudo dnf install dkms gcc make dtc python3 kernel-16k-devel
make check-kernel
make test
sudo make dkms-install
dkms status -m ane
sudo modprobe ane
ls -l /dev/accel/
python3 topology.py
```

Stop if the kernel check fails. A newly installed development package may
target a newer kernel than the one currently running. For a custom kernel,
pass `KVER=<release> KDIR=/path/to/prepared/tree` to `make check-kernel`
and `sudo make dkms-install`. Future kernel package hooks need matching
development trees available at `/lib/modules/<release>/build`.

`dkms-install` stages a source-only snapshot under `/usr/src/ane-0.1.0`,
registers both `ane_dt` and `ane`, and installs the shared udev rule.
DKMS rebuilds the overlay from the DTS when it builds for another supported
kernel. `AUTOINSTALL` relies on the distribution's DKMS hooks; it does not
load modules or replace a running overlay. Check `dkms status -m ane` after
updates. If needed, run `sudo dkms autoinstall -k <release>` before rebooting.
Follow the distribution's module-signing policy if signature enforcement
is enabled.

The target refuses an existing manual installation in `extra/ane` or an
existing source snapshot. Before migrating, preserve working binaries,
confirm the target headers match, and plan a maintenance reboot. Do not
use `load-test.sh` for DKMS: it installs manual copies. To retry a failed
build with an already registered snapshot, inspect its `make.log`, correct
the build prerequisites and use `sudo dkms install ane/0.1.0 -k <release>`.
After a successful retry install `99-ane.rules` in `/etc/udev/rules.d/`
and reload the rules with `sudo udevadm control --reload-rules`.

To retire this DKMS version, stop clients, run `sudo make dkms-remove`
from the same source version and reboot. This removes the version for **all**
kernels and deletes its staged source files. The shared udev rule remains;
remove it only when no other ANE installation uses it. Bump `PACKAGE_VERSION`
in `dkms.conf` when releasing changed sources. This package version is
independent of the DRM ABI.

### Build and diagnostic checks

`make test` exercises the submission size checks on the host without
opening the device. `python3 topology.py` reads T8103 device-tree and
supplier links after loading the overlay. It cannot verify actual power
state. These checks derive from the
[archived experiment](https://github.com/allbilly/Apple-Neural-Engine/commit/ab7226d217d0e0e6f9eb8a366744b5867a4eb51f).
The driver checks the first descriptor, minimum chain space, bootstrap
capacity and aligned command boundary. It does not validate individual
instructions or qualify experimental workloads.

For an isolated build, use `make dkms-source DESTDIR=/path/to/empty/stage`
and point `dkms add` and `dkms build` at that `usr/src` directory with
`--sourcetree` and a writable temporary `--dkmstree`. DKMS 3.2.2 built
both modules against Fedora Asahi 6.19.14 and 7.3.4 development trees.
These were unsigned compile checks only.

## Test on this machine

The numerical checks use `../ane/examples` from a sibling checkout of
[allbilly/ane](https://github.com/allbilly/ane) with NumPy in `../ane/.venv`.
On an idle test machine with matching modules, run:

```bash
sudo ./load-test.sh
```

The script installs the two already built modules for the running kernel,
loads them with `modprobe`, grants the invoking user a device ACL, and compares
ADD, MUL, MAX, MIN, SUMSQ, RELU, CONV, GEMM, CONCAT and SIGMOID against expected
results. It checks submission after autosuspend, then unloads and reloads
the KMD and repeats the numerical checks. Logs are in `test-output/`.
The script also fails on new kernel warnings, translation faults or unhandled
interrupts, even if the numerical checks pass.
Use `ANE_TEST_PYTHON=/path/to/python` when NumPy is in another environment.

After loading the driver, check GPT-2 as a normal user from `../ane`:

```bash
gpt2/.venv/bin/python gpt2/gpt2.py verify --backend ane --all-kernels
gpt2/.venv/bin/python gpt2/gpt2.py generate --backend ane \
    --prompt 'The Apple Neural Engine' --max-tokens 32
OPENBLAS_NUM_THREADS=1 gpt2/.venv/bin/python gpt2/training/asahi.py train \
    --steps 10 --checkpoint
```

On this machine all 49 inference kernels and generation parity passed, all
54 training fixtures from ANEForge and Orion matched exactly, and ten full
GPT-2 Adam updates reduced fixed-batch loss from 4.42788 to 0.000207.
[Training instructions and timing scope](https://github.com/allbilly/ane/blob/ec00e48bb3312b5df4a63dfd2fa48a9a42334ac2/gpt2/training/README-asahi.md)
describe the ANE/CPU split and captured-reference checks.

## Rebuild only the driver

```bash
sudo modprobe -r -i ane
make -j"$(nproc)"
sudo make install
sudo modprobe ane
```

`ane_dt` and its overlay intentionally remain until reboot. The stock
`apple-pmgr-pwrstate` driver has no removal callback and its registered power
domains retain references to the added nodes. Removing that overlay would
leave stale kernel pointers. Reboot to change the resource overlay; driver
code changes can be reloaded independently. Stop ANE clients before unloading
the driver. `-i` skips removal of its persistent overlay soft dependency.
Rebuild the modules against matching development files after a
kernel update; a `.ko` is specific to its kernel build.

## Submission profiling

### Raw task-manager events

Load with `stats=1` to expose `ane_stats` on the platform device, e.g.
`/sys/class/accel/accel0/device/ane_stats` for Coreglass. This independent
option defaults off. `busy_ns` counts serialized host TM execution windows
including pre-launch drain, polling, cleanup and the in-flight tail.
`jobs` counts completed execution attempts, including errors. `in_flight`
is 1 while a TM execution window is open and 0 otherwise. Both counters start
at zero on bind. Neither field measures DMA, PE cycles or SRAM stalls.

With both `profile_submit=1` and `profile_events=1` (the latter defaults
off), read `/sys/kernel/debug/ane_tm_<platform-device-name>` as root on a
debugfs-enabled kernel. Each snapshot retains up to 256 records. Read the
header before and after a short, exclusive run on the same binding. Reject
the run if `overwritten` exceeds the starting `head`. No reads consume data.
Disabling recording leaves the prior snapshot available until unbind.

Rows contain decimal `seq id ns nid tasks kind line info tick rc`. `id` counts
profiled executions, `ns` is host monotonic time. B begins execution, S marks
a stale pre-launch event, P precedes push, E records a drained event, X is
an invalid hardware event count (`info`), F records the return code. Only
E/S carry raw 32-bit TM ticks. Drain order depends on line polling. Tick
units, reset behavior and relation to internal engine activity are unknown.
Reading a snapshot takes the engine lock; avoid sampling during benchmarks.
The original `profile_last` format is unchanged. With `profile_submit=1`,
`/sys/module/ane/parameters/profile_setup_last` also reports buffer lookup,
validation and BAR setup (`lookup_ns`), engine mutex acquisition (`lock_ns`),
and locked device checks plus per-job DART confinement (`confine_ns`).
Both snapshots update on successful completion. Read them with exclusive
device access between submissions; separate reads are not atomic as a pair.

The optional `perf_snapshot=1` parameter (with `profile_submit=1` and
`profile_events=1`) snapshots raw H13 counters per traced submission in
`/sys/kernel/debug/ane_perf_<platform-device-name>`. `perf_mask` selects
descriptors (default all ten). Each sample uses the TM submission `id` and
stores one start and one end raw 64-bit read per descriptor, mirroring
Apple's static M1 path (its sixteen-instance sum needs runtime entry flags
that are zero). The dump prints `s` lines for the start and `d` lines for the
end, plus `paired`. A separate `ane_perf_pair_<platform-device-name>` file
reads each selected descriptor twice with no intervening work: equal values
indicate a persistent counter, a value followed by zero a counter that clears
on read, and two zeros are inconclusive. Samples carry an unverified status
bit because counter width and reset behavior are unknown; deltas are only
trustworthy after calibration clears it. The start read is taken after queue
enqueue and before the push; the end read after the TM run returns and before
the F marker, so a delta covers the submission window and the sample timestamp
stays inside [B, F]. The header reports `captured`, `lost` (overwritten) and
`head`. Values are raw: no scale, wrap or reset inference happens in the
driver.

```text
# captured=1 lost=0 capacity=64 head=1
sample 0 id 1 ns 1234 mask 0x3ff status 0x8 paired 1
s0 ANE_NE_NOMINAL_CYCLES 0
d0 ANE_NE_NOMINAL_CYCLES 1
...
```

The pair file reads the config register first, then the two reads of each
selected descriptor:

```text
# mask=0x3ff status=0x8
cfg ANE_PERF_CONFIG fff0000fff
a0 ANE_NE_NOMINAL_CYCLES 0
b0 ANE_NE_NOMINAL_CYCLES 0
...
```

The `cfg` line is the read-only config register at the window base, omitted
if that read fails; it separates disabled counters from enabled counters that
read zero. Readiness is checked before any access and config is read before
any descriptor, so `perf_mask=0` performs only that config read: the smallest
possible first MMIO exposure. A failed config read stops the pair. Apple's Start value `0x00000fff00000fff` and Stop
value `0x0000000000000fff` share the low `0xfff` bits; only bits 32-43 differ,
so the low bits do not indicate enablement. The pair read holds a runtime-PM
reference across both reads.

Status bit 3 is unverified, bit 2 is a read error, and bits 0–1 are reserved
for reset and overflow once a status source is identified.

Real MMIO capture is disabled at compile time (`ANE_PERF_MMIO_VERIFIED` in
`ane_tm.c`) until the offline counter-access review is approved. The counter
block (config `0x190c000`, descriptors `0x190c080`–`0x190c0c8`) is outside
the driver's 0x24000-byte engine mapping; the T8103 macOS device tree places
it at `0x26b90c000` inside the ANE's 32 MiB aperture at `0x26a000000`. The
driver maps an optional `perf` platform resource when present (current
kernels provide none) and never falls back to `engine`. Descriptor offsets
stay aperture-relative and are translated into that page; the resource must
be page-aligned, cover at least the 0x1000-byte window, stay outside the
engine mapping, and on T8103 start exactly at the counter block derived from
the engine resource (aperture offset 0x190c000). The Linux power path does not establish
Apple's clock or firmware prerequisites. Whether counters count without
Apple's Start config write is not established, so an all-zero pair is
inconclusive rather than proof that nothing is counted. Host tests drive the
ring through mock register ops only. Enabling MMIO requires a reviewed code
change, not a module parameter.

The optional `profile_submit=1` module parameter records the last submission
in `/sys/module/ane/parameters/profile_last`, readable without sudo. It reports
task count, enqueue/push/completion-wait/IRQ-drain/release wall times in
nanoseconds, drained event counts and the result. Completion wait includes
polling and scheduling; it is not an ANE cycle counter. Profiling defaults off
and does not change the submission ABI or task registers.

To load the locally built profiling driver while retaining the existing overlay:

```sh
sudo rmmod ane && sudo insmod "$PWD/ane.ko" profile_submit=1
sudo setfacl -m "u:$USER:rw" /dev/accel/accel0
cat /sys/module/ane/parameters/profile_last
```

For controlled polling experiments, `poll_sleep_us` changes the maximum sleep
argument passed to the existing completion poll. It defaults to the original
1 microsecond, accepts 0 for busy polling, and rejects values above 1,000.
The one-second submission timeout is unchanged. Updating this parameter
normally requires root; keep it at 1 outside an explicit experiment. The new
control was tested on M1 with SmolLM2-135M F16.

`poll_spin_us` optionally spends up to 100 microseconds polling before
sleeping (default 0). It stops early on completion, fault or `need_resched()`.
The budget applies once per submission, including DART recovery. It has no
effect with `poll_sleep_us=0`. Unlike Rocket's IRQ completion flag, polling
here reads MMIO and acknowledges TM events. Measure CPU cost as well as
latency. Start with 0, 25, 50 and 100 on an isolated host and restore 0.
The initial comparison measured 86.12, 86.12, 86.56 and 86.46 tok/s
respectively; continuous polling measured 86.31. Leave spin disabled.

`reuse_bars=1` skips writes to unchanged task queue buffer addresses
(default off). The first job, a queue change, resume or failed execution
forces a full rewrite. Only register values are cached. Per-job buffer
lookup and DART confinement still run. Linux synchronizes the fast unmap
gather before new mappings and handles mapping invalidations for all banks.

GEM buffers are mapped cacheable (`MT_NORMAL`) by default with `IOMMU_CACHE`
and batched per-job DART TLB invalidations, since T8103 DART DMA is hardware
cache-coherent; this raises CPU BO readout from ~0.23 GB/s/core (`MT_NORMAL_NC`)
to ~46–55 GB/s. Set `map_wc=1` (runtime writable via
`/sys/module/ane/parameters/map_wc`) to restore legacy `pgprot_writecombine`
mappings for A/B testing.

On this M1, the unchanged 1,779-task Whisper stream was profiled on all three
clips with bitwise output checks. Median dispatch was 14.20 ms, including
14.16 ms in completion wait, 0.009 ms enqueue and 0.011 ms IRQ drain. Thus
enqueue and IRQ cleanup do not explain the Mac execution gap. See
[`whisper/results/asahi-fast-20261007.json`](https://github.com/allbilly/ane/blob/ec00e48bb3312b5df4a63dfd2fa48a9a42334ac2/whisper/results/asahi-fast-20261007.json)
for scope, repetition counts and the CPU/core-load controls.

`ane-overlay.dts` contains external phandle markers that the module resolves
at load time. **Do not pass the generated `ane.dtbo` directly to a boot loader
or a generic overlay loader.** The embedded overlay has no dependency on
`/__symbols__`, so it works with stock Asahi DTBs that lack symbol tables.

## Width-64 guard: host validation only

`ane_guard.c` implements a separate, kernel-buildable transaction policy
for the base-M1 Apple width-64 sum. It has **no registered hardware
backend or ioctl**. Existing submissions still use `ane_drv.c` and
`ane_tm.c`. Building this source does not enable experimental execution.

`make test` needs a C11 compiler and OpenSSL development headers for the
host SHA-256 check. The kernel object uses the kernel SHA-256 implementation.
To exercise the exact command in addition to the synthetic lifecycle tests,
use the extracted [compiler run](https://github.com/allbilly/Apple-Neural-Engine/actions/runs/50530535184)
after verifying the ZIP SHA-256
`d2e2624a3205409dc9e0f853038065513dab7585d6e9718ae0fd97ad1a80ceb9`:

```sh
ANE_T2_HWX="$extracted/bundles/reduce_probe_sum_ax3_1x1x1x64/0.hwx" make test
```

The host backend uses ordinary memory and synthetic events. The exact
fixture test checks the pinned 504-byte Apple task and NID-only bootstrap,
zero constants and command padding, the 128-byte input extent and initial
destination fill. It deliberately changes nine bytes in separate trials.
It does not establish that an accelerator wrote a numerical result.

The engine owner must serialize transactions, supply sealed private pages
with verified physical backing, and keep device, domain, power and page
references alive until `release`. `exclusive` must prove an empty dedicated
address space before mapping and after teardown. `verify_domain` must
check the actual translations and permissions. Only the output page may
be writable by DMA. A 16 KiB DART page is larger than the 64-byte output
row: checking the tail after synchronization detects overrun within that
page but cannot prevent it. The normal shared GEM mappings do not meet
this contract.

The candidate completion rule requires one terminal record on each line
after a prelaunch fence, queue 4, NID `0x40`, task 0, idle, no pending work
and no faults. The event format follows the archived FreeANE prototype.
The backend must prove a common monotonic clock for samples and extended
event timestamps, handle rollover and report all DART/TM errors. Neither
the event interpretation nor the clock has been validated on silicon.
Do not substitute a host timestamp taken while draining an old event.

Timeout and ambiguous completion retain all mappings. Reset retirement
requires a verified power-down and power-up, domain checks and an empty,
quiet queue before reverse unmapping. Partial map/unmap, failed reset or
uncertain teardown keeps resources quarantined. Successful retirement
never reopens the engine. There is no verified reset provider yet. A future
backend must also demonstrate safe close, suspend, unbind and removal
while resources are held. Do not install this as a qualification fix.

`ane_private.c` and `ane_private.h` add a detached private-buffer DMA backend
(`ane_private_stage`, `ane_private_discard`) verified by `tests/private.c`.
It allocates sealed per-job pages with `alloc_pages_exact` and a separate
`iommu_paging_domain_alloc` domain with unmapped guard pages between regions,
rolls back proven mappings in reverse order on `-ECANCELED`, and permanently
retains resources under quarantine on partial map, short unmap, or timeout.
The host tests and AddressSanitizer/UndefinedBehaviorSanitizer runs passed
against the pinned T2 HWX fixture. There is no domain attachment, MMIO or
submission path here; in-kernel `verify_private` intentionally returns
`-EOPNOTSUPP`.

## Source and validation

The KMD is derived from the local `allbilly/libane` checkout at
`1e0afd832cf171be543d18069cef726aae2b9634`, including its `linux/device.h` include
fix. The three providers own the translation tables and invalidations.
During synchronous execution the driver masks the shared DART IRQ to
preserve fault latches for polling, then restores it on return.
It retains the original MIT/GPL licensing and Eileen Yoon's copyright.

The earlier single-DART builds passed against the `7.1.13+` tree and the installed stock Fedora
Asahi `6.17.12-400.asahi.fc42.aarch64+16k` and
`6.19.14-400.asahi.fc42.aarch64+16k` development packages. An offline
`fdtoverlay` merge against this machine's live tree passed the register,
interrupt, IOMMU and power controller checks. Hardware validation requires
running the privileged load script; compilation and offline merging alone do
not establish hardware operation.

**Hardware revalidated on 2026-10-05 after upgrading Fedora:** base M1 MacBook
Air (J313), running Fedora Asahi Remix 44 and `7.1.13+` with no ANE nodes in
the boot tree. The runtime overlay created `/dev/accel/accel0`; all ten
operation checks passed, submission after runtime autosuspend passed, and
unloading/reloading `ane.ko` and repeating all ten checks passed without a
reboot or kernel rebuild. Final kernel logs had no new faults or unhandled
IRQs. GPT-2 inference also passed all 49 reference kernels, full generation
parity, and a fresh 32-token generation. Stock Fedora kernel versions were
compile checked; they were not booted for hardware testing in this session.

The first runtime attempt exposed a difference from `fdtoverlay`: the kernel
rejects an overlay exporting `__symbols__` when the live tree has no symbol
table. The corrected build omits `dtc -@`, retains `__local_fixups__`, and the
embedding script rejects exported symbols or external symbol fixups.

DeepWiki was consulted for the nine repositories listed in
[REFERENCE.md](https://github.com/allbilly/ane/blob/ec00e48bb3312b5df4a63dfd2fa48a9a42334ac2/REFERENCE.md).
[The query result](https://deepwiki.com/search/we-are-implementing-an-outoftr_678e1254-d4e7-47f6-97db-8be9024bc35c)
points to `eiln/ane` for the Linux KMD; those reference projects did not supply
a Linux runtime overlay implementation.

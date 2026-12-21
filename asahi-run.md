# Asahi runbook: base M1 (`apple,t8103`)

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


**Counter access blocked:** the [offline review](mac-run.md#counter-access)
found no safe mapping or verified readiness sequence. Repeat the
inventory after kernel or driver changes. Keep the 64 MiB weight cap in normal
use. The [Linux timing controls](https://github.com/allbilly/freeane/blob/main/docs/m1-weight-timing.md#controlled-weight-cliff-experiments)
locate the slowdown in the final task-manager (TM) interval. They do not
identify the event causing it or establish a driver defect.

## 1. Find a supported source

From the repository root on the running Asahi host:

```sh
uname -r
tr '\0' '\n' </proc/device-tree/compatible
.venv/bin/python -m silicon.timing_audit
```

Confirm `apple,t8103`. Save the kernel release and JSON. `host` describes
this machine; `archived` and `proposed` are historical data and experiment
design. The command submits no jobs.

- Inspect `host.perf_sources`, `host.driver_profile` and `host.tracefs`.
  On `PermissionError`, use the operator export below.
  If missing, have them verify the tracefs mount and kernel tracing support.
- For each candidate, inspect `events/<system>/<event>/format` under tracefs
  or the PMU's `events/` and `format/` in `/sys/bus/event_source/devices/`.
  Record scope, units, clock, submission identifier and loss reporting.
  Check driver sysfs statistics for the same information. A host-wide total
  or `busy_ns` alone cannot identify a stall.
- If a supported source meets the [experiment requirements](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/timing_audit.py),
  go to [step 3](#3-join-and-calibrate). Otherwise document what is missing
  before considering a driver extension.

### Asahi 7.3.9 inventory

On `apple,j313` / `apple,t8103`, `7.3.9-400.asahi.fc44.aarch64+16k`,
`.venv/bin/python -m silicon.timing_audit > build/asahi-audit.json` reported
CPU PMUs (Firestorm and Icestorm, named events `cycles` and `instructions`),
breakpoint, kprobe, software, tracepoint and uprobe. No ANE PMU.
`profile_submit=N`, `stats=N`, `poll_sleep_us=1`; `profile_events` was
unreadable. Loaded and installed `ane.ko.xz` build IDs match:
`cd7c35ced531b2a0d9fe2b9353ab2c7cad929596`. The installed ELF lacks
tracepoint and ftrace event sections. Among 1,717 `__tracepoint_` symbols
in `/proc/kallsyms`, none belonged to `ane`. Generic DMA mapping and fence
events do not measure ANE transfers or stalls.

The driver maps only the `engine` resource: `0x26bc04000`–`0x26bc28000`
(`0x24000`, 144 KiB) on `/soc/ane@26a000000`, plus the three ANE DARTs. The
macOS T8103 device tree gives the ANE a 32 MiB aperture at `0x26a000000`
(`reg` entries `0x26a000000+0x2000000` and `0x23b700000+0x8c000`), placing the
H13 counter block (config `0x190c000`, descriptors `0x190c080`–`0x190c0c8`)
at `0x26b90c000`–`0x26b90c0c8`: inside the macOS aperture, outside every Linux
mapping. [adt_ane.py](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/adt_ane.py) reproduces the decode.
`power-domains` lists five genpds (`ane_set1..5`) under `ane_base`,
`ane_sys_cpu` and `ane_sys`; the node declares no clocks. Runtime PM resume
remaps TTBR, clears DART faults and enables TM, while genpd powers the rails;
the driver loads no ANE firmware and has no ready handshake. Autosuspend is
one second, so the ANE is suspended between spaced submissions. The ioctl
wrapper holds runtime PM across `ane_tm_run`.

Tracefs is mounted with tracing enabled in the kernel config. The directory
is root-only and `sudo -n` required authentication. An authorized operator
can export the full event list from the repository root:

```sh
sudo cat /sys/kernel/tracing/available_events > build/asahi-available-events.txt
```

The operator export contained 2,335 events (SHA-256
`e44dc34bcfdbbc83562fe350574148dc6cc9ca9d840593590587b3f680870ce5`).
No ANE counter event was present. DMA allocation, mapping and synchronization,
DRM scheduling and devfreq events cannot attribute ANE bytes or stall cycles
to a submission. Direct counter collection requires driver instrumentation.

The historical 7.1.13+ rollback module (`92f1005`) is incompatible with 7.3.9.
Preserve the current build and settings on this host; never load the old
module here or assume the historical profiling settings apply.

## 2. If the driver needs instrumentation

**Steps 1–2 are offline only.** The [safety review](mac-run.md#counter-access)
must establish safe access and record predictions before a physical trial.
Do not probe unverified MMIO. Limit work in `~/ane_driver` to T6 telemetry.

1. Map the ANE aperture on Linux. The macOS device tree places the H13
   counters inside the 32 MiB ANE aperture at `0x26a000000`, but the Linux
   node maps only the 144 KiB engine subrange (plus DARTs). A platform
   mapping change is required before any counter access. Never enable the
   existing `ane->engine + offset` read: the offsets exceed that mapping.
   Then document startup, teardown and the conditions that prevent access
   after a failed resume or timeout.
2. The collector is complete offline in `~/ane_driver`; MMIO remains gated
   (`ANE_PERF_MMIO_VERIFIED` is zero). With tracing and `perf_snapshot`
   enabled, `ane_perf_<device>` holds one start (`s`) and one end (`d`) raw
   64-bit value per selected descriptor for each TM submission, keyed by TM
   id, and counts overwritten samples. The end read precedes the F marker, so
   a joined sample stays inside the submission window.
   `ane_perf_pair_<device>` reads the config register first, then performs
   two reads with no intervening work for reset-semantics calibration, and
   holds a runtime-PM reference; `perf_mask=0` is therefore config-only and is
   the smallest first access. Samples carry an unverified bit until counter
   width and reset behavior are established, and read failures are explicit.
   Descriptor offsets are translated into the mapped counter page. Host mock
   tests cover masks, wrap, failures, unpaired samples, clear-on-read pairs
   and window bounds. Enabling MMIO is a reviewed code change, not a
   parameter.
3. Record `uname -r`, the loaded module build ID, installed module path
   (`modinfo -n ane`), hash and parameters, including privileged settings.
   Verify the rollback image matches the running build. Stop on mismatch.
   Keep the installed image untouched and build the trial separately for
   that kernel. Review trial hashes, kernel compatibility and rollback.
4. Obtain explicit approval before loading the reviewed trial. The
   [trial review package](docs/ane-counter-trial.md) records the proposed
   diff, overlay, capture steps and rollback plan.
   On an idle device, preserve power settings, use the exclusive `~/ane.lock`
   and restore settings and the baseline on exit, including failures. Verify
   the restored build ID and every recorded parameter against the preflight
   snapshot. On the audited 7.3.9 host `profile_submit` started disabled.

If a userspace runtime cannot open the device or allocate buffers, check
`journalctl -k | grep 'refusing bo init'`. A wedged ANE refuses buffer
initialization with `ENODEV` and retains mappings until reboot: reboot
instead of reloading the module. Profiling runtimes also need
`profile_submit=1`, a privileged parameter change that must be restored.

**Do not use [t6_sweep.sh](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/t6_sweep.sh) as a counter collector.**
It swaps in the pinned TM-only `8626092` trial. A new collector needs its
own reviewed identity checks and rollback path. Never bypass the hash checks.

## 3. Join and calibrate

For a reviewed counter trial use the Python API in
[tm_calibrate.py](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/tm_calibrate.py). Follow the
[v2 manifest and receipt procedure](docs/t6-verification.md#3-rehearse-capture-and-analysis-without-hardware).
Keep the receipt outside the archive and use `analyze_trial_archive()` to
verify both rings and score timing. The historical capture CLI remains TM-only.

Internally `join_telemetry` takes a validated analysis and a stream with `events_sha256`
(exact TM text), `lost` and `samples`. `parse_perf_dump` parses the driver's
`ane_perf` debugfs text, checks descriptor identities and unsigned 64-bit
values, and preserves unpaired samples and read errors for diagnosis.
The join rejects those records. Treat arithmetic deltas as provisional until
calibration. A caller-supplied `events_sha256` alone cannot prove provenance.
Each sample needs the ring job `id`,
host `ns` between B and F, `reset` and `overflow` flags and a `raw` counter
dictionary. The synthetic tests cover split tiles and invalid joins. This
checks sample identity only. A physical collector must establish counter
scope and clock semantics independently. Keep tile extents and IDs before
summing a split call.

On an idle physical M1, compare recording off and on. Vary bytes and compute
work independently. Establish Linux units, counter width, reset and read
semantics. Difference adjacent samples only for verified cumulative counters;
reject negative deltas and ambiguous wraps. The [Mac's 64-byte DMA unit](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md#calibration-outcome)
is a comparison point. Reject any compute proxy that fails scaling controls.

| Claim | Minimum evidence |
|---|---|
| DMA overlap | Transfer bytes and synchronized DMA and compute busy intervals |
| Banking | Verified pitch and bank mapping plus conflict cycles |
| Tile stalls | Verified tile boundaries, ready/start/end times and a stall reason or dependency trace |

Before extending the driver, specify which row the proposed data can test.
The ten H13 descriptors alone give no synchronized busy intervals, verified
bank-conflict event or tile dependency trace. Without that evidence, report
only the measured quantities and keep the mechanism open.

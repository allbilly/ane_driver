# ANE counter trial: review package

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


**Full counter collection remains blocked.** The
[single config experiment](#single-config-experiment) is complete. See the
[two-read review](#two-read-dma-review) for the completed workload experiment. Normal driver
builds keep MMIO disabled until the
[access review](freeane-driver-scope.md#counter-access-review) is approved and
every prerequisite has a verified Linux equivalent. This page records the
remaining trial diff, the frozen predictions and the rollback plan so the
trial can be reviewed once that evidence exists. The driver-side `perf_base`
mapping, window translation, PM lifetime, snapshot ordering and read-only
config diagnostic are in place behind the gate. Both isolated trials are spent.

## Single config experiment

**Complete — stop here.** The operator's J313 Linux `7.3.8+` log
(`/var/lib/ane-t6-once.log`, kernel records 1021–1023) confirms the
`0x26b90c000–0x26b90ffff` reservation and one config-only response:

```text
# mask=0x0 status=0x8
cfg ANE_PERF_CONFIG fff
```

`parse_perf_pair()` reports `unverified=True`, `read_error=False` and no
descriptors. The value matches Apple's Stop pattern; bits 32–43 are clear.
The frozen stop condition applies. This demonstrates one completed read
under forced runtime power, without a Linux Start write. It establishes
neither descriptor accessibility nor whether any event counts during jobs.
The runner reported rollback; the baseline ELF ID and `auto`/`suspended`
power state were independently rechecked. Do not repeat this trial.

The operator accepted the freeze/reboot risk for one standalone config read
on this J313. This is an experiment with unverified clock, firmware and
pre-Start state. It does not authorize the descriptor trial below.

- Driver branch `t6-config-once`, commit `fd867075e39aa2cf5dcfb5f46796c883a662a35c`,
  built separately at `build/t6-config-once/ane.ko` for `7.3.8+`.
  SHA-256 `46e21f316cfbbad7a550ac678565abaaadb977ee6b6e142da19be305f8f036f3`,
  ELF ID `882018eaa1589d843d8a91d2512b9235569317bd`. Do not install this
  binary or replace `ane_dt`. Driver `main` stays gated off.
- Probe checks J313/T8103 and engine extent, then reserves and maps the
  entire 16 KiB page. Workload opens fail. The mask accepts only zero.
  Under the engine lock with runtime PM held, the reader rejects every
  offset except config and atomically consumes a single attempt before
  `readq`. The driver still performs ordinary engine and DART setup.
- The [runner](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/t6_once.py) retired the config command after
  the attempt. Keep `/var/lib/ane-t6-once.log`. An uncertain read requires reboot;
  never retry or force removal. A frozen CPU cannot execute rollback.
- Zero, Stop-like, Start-like and other values all end this experiment.
  No result proves that the counters run or explains the timing cliff.

## Two-read DMA review

**Complete — prediction missed. Do not repeat.** The [operator transcript](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/m1_t6_dma_once.json)
records one bit-exact 8 MiB T job, 11 TM records, matching first and
terminal IRQ ticks, no ring loss and DMA read **0 → 0** (`0x100`, status
`0x8`). The two samples bracketed the job within B–F (235374 ns). Both
reads completed. This gives no usable DMA scale or evidence of movement.
Config was not sampled during the workload. Rollback was verified by the
runner, including `auto` and suspension. Preserve `/var/lib/ane-t6-dma.log`.

Kernel record 1029 reports DART1 stream 15 `NO_TTBR`, status `0x8f000001`,
IOVA `0x100100`. In `ane_dart.c:61–69`, the driver logs this exact unmanaged
condition once, acknowledges it and continues. The runner did not classify it
as a fault. This qualifies the clean-log requirement: retain the raw result,
exclude it from calibration, and do not assume the latch caused the zeros
or that no DART errors occurred. Log print time does not date latch onset.

The following is the historical protocol. The
operator accepted freeze/reboot risk despite unresolved clock and firmware
readiness. This does not authorize retries, config accesses, calibration
or full collection. This is a separate
J313/T8103 experiment. The question is whether the DMA-read register
changes across one successful job. A single pair cannot establish causation,
calibrate a unit, or distinguish a stopped block from an uncounted event.

### Candidate and preflight

The isolated `ane_driver` branch `t6-dma-probe` contains source
`ba3861f00b3726d825a5f679e5af1f05443c9915` and host tests `19d9b96`.
The local `build/t6-dma-probe/ane.ko` for `7.3.8+` has SHA-256
`dcb22d677757469091f78167a5dc3ea0b49bb8cc8e959426639db17765da91aa`
and ELF ID `7aea33be384e410e757375731e796e93fc5dddcb`. It is uninstalled.
The CLI was retired after the run. Do not manually insert the candidate.

The candidate limits open and submit to one attempt by a load-time PID.
It checks four 504-byte task descriptors and NID, not the payload digest.
The runner verifies the concatenated discovery T weights and inputs
(`build/t6-dma-probe.bin`, SHA-256
`3b3cf2fae6387b8288aae558b945e79b40517e380217d1d6cecff16cd512e9cf`),
loads a private copy of the pinned library and runs the workload in its
own process. `--dma-once` repeats preflight and creates the exclusive,
synced `/var/lib/ane-t6-dma.log` before swapping. Never remove this marker.
The PID restriction does not protect against PID reuse after a crash;
reboot if rollback is uncertain. Failed pre-push checks after enqueue deliberately
retain mappings and require reboot. Host tests execute the guard functions
using a fake `readq`; they cannot model a stalled bus or firmware.

### Access boundary

Only descriptor index 8, Apple ID `0x1f`, mask `0x100`, `ANE_DMA_READ_BYTES`.
The [25G83 table](freeane-driver-scope.md#counter-access-review) selects
an aligned 64-bit read at `0x26a000000 + 0x190c0c0 = 0x26b90c0c0`.
Require exclusive reservation of `0x26b90c000–0x26b90ffff`. Two `readq`
attempts maximum at page offset `0xc0`; zero config accesses, counter writes,
other descriptors, debugfs pair reads, retries or idle probes. Ordinary
engine and DART operations for the workload still include writes. Reading
may consume a value. A bus stall can freeze the machine before any timeout.

The config result at offset zero only establishes that one transaction.
Apple can reach Read before Start programming under its own power flags;
Read can also return cached data. Neither that call nor the shared page
proves Linux descriptor safety. The PMGR parent mapping does not establish
the counter clock or firmware state. These remain open gates for all
further experiments beyond the explicitly approved exception.

### Required sequence and abort paths

Source review: `ane_driver` at `94c894bad6c568756ed860cf2f9e746312bb4c16`.
`ane_drv.c:597–614` holds runtime PM across the ioctl; `:530–555` holds
`engine_lock` across confinement, enqueue and execution. Opening the DRM
file alone does not keep power on. The standard collector is unsuitable:

- `ane_tm.c:663–667` calls begin **before** `:549–562` checks DART and
  drains old events. `ane_perf.c:74–77` can return true with a read error.
- `ane_tm.c:673–674` attempts end regardless of `rc`. A contained DART
  fault at `:599–615` returns `-EIO` without necessarily setting `wedged`.
  `ane_perf_pair()` additionally reads config and has no workload between reads.

Require a separately built, reviewed module with a single exclusive client,
one submission and no generic collector or mutable access mask. Keep the
normal gate at zero. Pin source, module SHA-256, ELF ID, kernel, runner and
workload before separate approval. Verify the baseline below, no clients,
empty rings, zero in-flight jobs, exclusive lock, recovery access and a
durable attempt marker before swapping. Never install the replacement.

1. Use discovery **T** from `silicon.t6_controls` only, capped library
   `183bb2b01c599014b535e3e12625ebc28ebe8374695065ce3c1179f3adcb2ef9`.
   Verify fixture digests and one unpadded 32 × 1024 × 4096 projection
   (8 MiB FP16 weights), four tasks, one tile, no warmup, no fallback.
2. Under the ioctl PM reference and lock, after B, clean DART check and
   empty stale drain, before P/push, verify active power, owner, address,
   job ID, deadline, no removal or wedge. Atomically consume the first
   attempt **before** the load. On failure or all-ones, suppress launch
   and end read; handle the already enqueued request safely. No rearming.
3. Push once. Only after successful completion, both terminal lines agree,
   correct NID, queue cleanup, no fault (including contained), zero `rc`
   and renewed readiness under the same lock and PM reference, consume
   attempt two for that same job before F. Any anomaly forbids further
   reads. Record both timestamps around the workload; export from RAM only.
4. Require one successful TM job, matching paired sample, no loss, status
   `0x8` only, exact output and clean kernel log. Userspace can check output
   only after the end read. Preserve incomplete records as failures.

### Frozen workload prediction and rollback

Primary prediction: `end > start` (including zero to positive). A tie
misses: zero/zero is inconclusive; equal nonzero can be stale. Any decrease
misses and is ambiguous between clearing, reset and wrap. Reject all-ones
as suspect. Never infer bytes or repair a decrease. Conditional reference
only: one 8 MiB pass at 64 bytes/unit would contribute 131072 units.
This is a workload pair, distinct from the idle predictions below. There
is no concurrent config observation. **Every outcome ends the trial.**

On clean completion or clean pre-access cancellation, close the client,
verify quiescence, remove only the transient module and restore the pinned
baseline, parameters (`stats=N`, both profiles `N`, `poll_sleep_us=1`),
`auto` and runtime suspension. Check ELF ID and kernel log. On uncertainty,
fault, wedge or stalled access, do not unload, force removal or retry;
reboot to the unchanged baseline, verify restoration and retain the log.
The [offline scorer](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/t6_probe.py) checks returned evidence only;
it cannot enforce access limits or establish readiness.

## Preconditions

See the [verification steps and test cases](t6-verification.md) for the
required evidence. The readiness ordering is fixed in driver `d001333`; the
previously prepared binary predates it and must not be loaded.

All must be true before loading a trial module:

- [ ] A reviewed Linux mapping covers the counter page. The T8103 macOS tree
      places it at `0x26b90c000` inside the ANE aperture at `0x26a000000`
      ([decode](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/adt_ane.py)); no current Linux node maps it. This
      host has no runtime device-tree overlay support, so the mapping is
      either a boot-time overlay or the trial-only ioremap below.
- [ ] ANE clock readiness is established. The macOS node names clock IDs
      `0x140`–`0x142` and clock gate `0x12e`; this kernel has no verified
      mapping for them.
- [ ] Firmware readiness is established or shown unnecessary. macOS loads ANE
      firmware through `RTBuddyService`; Linux has no equivalent handshake.
- [ ] Establish standalone pre-Start config access and verify the kernel-side
      readiness/PM path around the pair dump.
- [ ] The collector commit and gate flip are reviewed together.
- [ ] Freeze a v2 manifest for the exact build and ordered plans. Reserve
      independent storage for the capture receipt.
- [ ] The baseline module, matching kernel and rollback image are verified.

If any box is unchecked, stop: a trial would produce untrustworthy values or
hang the ANE.

## Remaining diff

The gate stays `0` except in an approved trial commit. The following
historical diff is incomplete: resolve config access and mapping safety
before preparing a replacement.

`ane_tm.c`:

```diff
-#define ANE_PERF_MMIO_VERIFIED 0
+#define ANE_PERF_MMIO_VERIFIED 1   /* approved trial only */
```

Already in place behind that gate: `ane->perf_base` in `ane.h`; an optional
`"perf"` platform resource, size-checked against the counter window and
mapped with `devm_ioremap_resource()` in `ane_platform_probe()`; descriptor
offsets translated from the ANE aperture into that window
(`ane_perf_window_offset()`); a runtime-PM reference held across the idle pair
reads; the per-submission end snapshot taken before the F marker so its
timestamp stays inside `[B, F]`; and a read-only `cfg ANE_PERF_CONFIG` line in
the pair dump. With no `"perf"` resource the collector stays inert, and it
never falls back to the 144 KiB engine mapping.

Trial device-tree overlay (platform side, not this repository):

```dts
/ {
	fragment@5 {
		target-path = "/soc/ane@26a000000";
		__overlay__ {
			reg = <0x2 0x6bc04000 0x0 0x24000>,
			      <0x2 0x6b800000 0x0 0x4000>,
			      <0x2 0x6b810000 0x0 0x4000>,
			      <0x2 0x6b820000 0x0 0x4000>,
			      <0x2 0x6b90c000 0x0 0x1000>;
			reg-names = "engine", "dart0", "dart1",
				    "dart2", "perf";
		};
	};
};
```

The `perf` page covers config `0x190c000` and every descriptor through
`0x190c0c8`. It does not overlap any current Linux resource, but the overlay
must be reviewed against the full address map first.

### Trial-only ioremap fallback

**Rejected as written.** The fallback below bypasses resource validation
and reservation. A replacement must check the exact T8103 address, exclude
conflicts across the full 16 KiB page and limit access to the 4 KiB window.
This host has no `device-tree` configfs overlay, and `ane_dt`
cannot be unloaded, so a boot-time overlay costs another reboot with a
modified `ane_dt`. The alternative is a compile-time fallback in the trial
build:

```diff
--- a/ane_tm.c
+++ b/ane_tm.c
@@
-#define ANE_PERF_MMIO_VERIFIED 0
+#define ANE_PERF_MMIO_VERIFIED 1   /* approved trial only */
--- a/ane_drv.c
+++ b/ane_drv.c
@@
 		dev_info(dev, "perf counter window: %pR\n", res);
 	}
+#ifdef ANE_PERF_TRIAL_IOREMAP
+	else {
+		/* Trial only: no Linux node covers the counter page. The
+		 * physical address comes from the macOS ADT decode and is a
+		 * compile-time constant, never a module parameter. */
+		ane->perf_base = devm_ioremap(dev, ANE_PERF_TRIAL_IOREMAP,
+					     ANE_PERF_WINDOW_SIZE);
+		if (!ane->perf_base) {
+			err = -ENOMEM;
+			goto detach_genpd;
+		}
+		dev_info(dev, "perf counter window: trial ioremap %#lx\n",
+			 (unsigned long)ANE_PERF_TRIAL_IOREMAP);
+	}
+#endif
```

The rejected build used `KCFLAGS=-DANE_PERF_TRIAL_IOREMAP=0x26b90c000` and
the gate flipped. The address is the ADT-decoded counter page, not a runtime
parameter. A 7.3.8+ build from `eb44896` plus this diff compiled without
warnings (sha256
`fcf3a736b75d4202e56a8907e48f70631c71dce2b0ce5a58f03123c2c2ca7021`) but has
not been loaded. **Do not load this build:** it predates `d001333`, which
moved readiness ahead of every read and the config read into the checked pair
path. Rebuild from the current driver before any trial. The current `readq()`
matches Apple's descriptor reads and the width of its post-write
[config readback](freeane-driver-scope.md#counter-access-review).
Standalone pre-Start access remains unverified. A runtime-PM
reference alone cannot establish clock readiness.

## Frozen predictions

Recorded before any counter data. A miss is reported, never widened.

- **Pair semantics.** On a powered block, each descriptor is either
  `persistent` (two equal nonzero reads), `clears` (nonzero then zero) or
  free-running (the parser's `changed` with a larger second read). A nonzero
  read that decreases, or a zero first read followed by a nonzero second, is
  a miss and aborts.
  Two zeros are inconclusive. A second pair must repeat equal increments for
  a free-running counter before it is treated as cumulative.
- **Config.** Apple's Start writes `0x00000fff00000fff` and Stop writes
  `0x0000000000000fff`: the low `0xfff` bits are set in both, so they are not
  evidence of enablement. Only bits 32-43 differ and are the activation
  candidates; their meaning is unverified. If every counter reads zero and
  the high bits are clear, stop: the counters are not running. If the high
  bits are set but every counter is zero, suspect clock or firmware gating
  and stop. A nonzero counter with the high bits clear refutes the
  config-gates-counting assumption and is reported, not interpreted.
- **Clear-on-read counters.** If a counter clears on read, end-minus-start is
  not a workload delta: each read consumes the value. Only paired interval
  reads whose deltas are summed are interpretable, and an interval's first
  read captures residual idle value. Persistent and free-running counters use
  ordinary end-minus-start.
- **DMA volume.** After unit calibration, a 64 MiB FP16 projection that
  streams its weights once predicts at least 64 MiB of DMA read traffic;
  72 MiB predicts at least 72 MiB. In macOS's 64-byte beats that is
  1,048,576 and 1,179,648 raw. Less rejects weight streaming by DMA; more
  indicates re-fetch or other traffic.
- **Proportional vs re-fetch.** With identical inputs, the weight increment
  predicts `read(W) - read(B)` about 8 MiB once calibrated. A larger
  difference supports re-fetch; a flat difference rejects both.
- **Split recovery.** If recovery is per tile, `read(S)` is much closer to
  `read(B)` than to `read(W)`. `read(S)` near `read(W)` means the excess
  traffic persists across the split.
- **Rate.** Nominal cycles grow with the final TM interval across cases. A
  2.3x longer interval with flat nominal cycles rejects the clock-rate
  explanation.
- **Compute.** Compute cycles are MAC-proportional: equal at matched MACs
  (C vs W), and `compute(W)` about 12.5% above `compute(B)` because W has
  12.5% more MACs. A value that tracks time instead of MACs points to stalls.
- **Footprint controls.** L2 throttle grows with the weight footprint, so
  `L2(C)` is near `L2(B)` (both 64 MiB) if capacity pressure drives it, and
  near `L2(W)` if MACs do. Input stall grows with the 72 MiB footprint; flat
  rejects weight starvation.
- **Idle control.** With no submission, DMA, L2 and stall counters do not
  increase between two reads. Cycle counters may tick; that alone does not
  make them workload counters.

Per-descriptor Batch E predictions stay in the
[measurement matrix](https://github.com/allbilly/freeane/blob/main/docs/m1-weight-timing.md#counter-measurement-matrix).

### Review before interpreting results

Keep the predictions above for scoring. Record any replacement model separately
before capture. Three limits affect interpretation:

- A split still transfers both tiles. Compare `read(S)` to the sum of separate
  64 and 8 MiB controls. If W streams once, S and W can have similar totals
  without any re-fetch. Test whether **excess** traffic disappears.
- Flat cycles over a longer interval can mean a lower effective rate. Establish
  what nominal cycles count and match the timing and counter windows before
  making a clock claim. A submission snapshot spans more than the final TM
  interval.
- Two idle zeros cannot distinguish inactivity from a disabled block. Stop
  on an all-zero dump and report it as inconclusive. For a verified clearing
  counter, discard the initial residual and sum the end reads of disjoint
  intervals; ignore the parser's arithmetic `delta`.

## Activation

The standalone config read is complete. No repeat is authorized. Apple's Start
and Stop program `0x190c000` with values that differ only in bits 32-43, but
no Linux sequence for those writes is validated (ordering, required power
state and interaction with Stop are open). The high bits were clear;
the original stop condition applies. Adding a config write needs a new access review,
not a trial parameter.

## Build identity

Current host state (2026-12-21, after the wedge-clearing reboot):

- Kernel `7.3.8+`; the `7.3.9-400.asahi` audit elsewhere in the docs is now
  historical. Headers for 7.3.8+ are installed and the collector builds.
- Installed baseline `/lib/modules/7.3.8+/extra/ane.ko`, sha256
  `c9eb50596b2edc56b5fa07ae3a40200bb3e2be670457f978fde48aba080ae851`;
  loaded build ID `cd09b7fd8759cb78923dfe7e04f44b23609347a5`.
- The loaded baseline exposes TM telemetry but not `perf_snapshot` or
  `perf_mask`, so it cannot collect H13 counters.
- The operator loaded the isolated config trial once and restored this baseline.
- The ANE hardware smoke test passes, so the previous wedge is gone.

Record in the trial log, filled at build time:

- Kernel release and build ID: `uname -r`, `modinfo -F vermagic ane.ko`
- Trial source commit and `sha256sum ane.ko`
- Baseline module path, build ID and `sha256sum`
- Overlay source and `sha256sum` of the compiled DTBO
- Module parameters: `stats`, `profile_submit`, `profile_events`, `perf_snapshot`,
  `perf_mask`, `poll_sleep_us`

## Historical full-collection plan — blocked, do not execute

1. Stop ANE clients, confirm the device is idle and take the exclusive
   `~/ane.lock`.
2. Record the baseline: loaded build ID, parameters, power state, dmesg tail.
3. Confirm the reviewed overlay's `perf` resource or the reviewed fallback.
   Load the approved replacement with `stats=1 profile_submit=1 profile_events=1
   poll_sleep_us=1 perf_snapshot=0 perf_mask=0`. Keep clients stopped.
4. Confirm that dmesg shows `perf counter window: [mem 0x26b90c000-0x26b90cfff]`
   (or the trial ioremap message with that address). Any other range means
   the mapping is wrong: unload without reading counters.
5. Verify `perf_mask=0` before enabling `perf_snapshot`. Save a separate
   config-only dump of `ane_perf_pair_<device>`; a stalled descriptor read
   can prevent the entire debugfs response from returning. Stop on missing
   or unexpected config, including clear bits 32–43. Only after the config
   passes review, set `perf_mask=0x3ff` and read the pair twice. Record each
   verdict and increment. Stop on an aborted verdict or all-zero counters.
6. Run one previously qualified command. Read `ane_perf_<device>` and the
   matching `ane_tm_<device>` text. Require bit-exact output, matching IRQ
   lines, `lost=0` and every sample timestamp inside its `[B, F]` marker.
7. Repeat with recording off, then with the mask limited to one descriptor,
   to measure overhead and mask behavior.

## Abort conditions

Stop immediately on: kernel oops or stall, TM wedge, DART fault,
unexpected reset or overflow status, a pair verdict that is neither
persistent, clearing nor free-running, a decreasing nonzero counter, all-zero
readings across the block, a `perf counter window` range other
than the counter block, lost samples, output mismatch, or any value outside
the frozen predictions. Do not widen a bound, write the config register or
retry with a different mask to make a run look valid.

## Rollback

If wedged, reboot into the baseline without attempting unload or reload.
The driver retains mappings until reboot. Otherwise:

1. Set `perf_snapshot=0`, then `rmmod ane`.
2. Remove the overlay (or reboot without it) and restore the baseline module.
3. Verify the loaded build ID, parameters and dmesg against the preflight
   record.
4. Archive the trial log with the baseline comparison and state which
   preconditions, if any, failed.

## What a trial could establish

- Whether the counter page is readable at all on Linux, and with which units,
  width and reset behavior.
- The config register's enable state, and whether counters run without
  Apple's Start write.
- Idle-pair semantics and per-descriptor mask behavior.
- Overhead and whether samples join cleanly to TM submissions.

It cannot establish DMA/compute overlap, bank conflicts or a stall reason
without synchronized busy intervals or a dependency trace.

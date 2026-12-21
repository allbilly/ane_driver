# FreeANE and the M1 kernel driver

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


**Decision: use existing drivers for validated workloads.** Hosted CI runs
the numerical oracle, Verilator and GGML on ordinary Linux. It needs no
ANE device, kernel module or driver build. The base M1 supplies reference
measurements that the simulators can replay.

## Why we investigated the driver

Two questions arose during hardware validation:

1. **What does submission time measure?** The Asahi submission ioctl
   blocks until the driver finishes waiting for the engine and handling
   events. Timing that call gives an aggregate. Separating enqueue, push,
   wait, event handling and release requires instrumentation. The installed
   module lacked the profiling interface available in a separate local build.
2. **Could we run newly compiled H13 reductions and activations?**
   The installed driver reported DRM `0.0.0`; the reviewed Aurora runtime
   used ABI 1 on M1. The request layouts matched, but the reviewed local
   source lacked several descriptor bounds checks, matching completion
   events and per-job DMA isolation. The available M1 execution records
   covered add and matvec. They did not establish that these new commands
   would execute safely or produce correct results.

## Apple width-64 offline review

The [reviewer](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/h13_sum64_review.py) pins the Apple sum from
[run 50530535184](https://github.com/allbilly/Apple-Neural-Engine/blob/main/docs/freeane.md#batch-input-packing-and-stage-extraction),
the local parser and six source files from standalone `~/ane_driver`
revision `167f90a`. This review applies to source, not a loaded binary.
After verifying and extracting that artifact, run:

```sh
export H13_REVIEW_ROOT="$extracted"
python3 -m silicon.h13_sum64_review "$H13_REVIEW_ROOT/bundles/reduce_probe_sum_ax3_1x1x1x64"
.venv/bin/python -m pytest -q oracle/test_h13_sum64_review.py
```

The HWX SHA-256 is `9f8d514c00bc8040e97e4bd75487318a98c067a66a6e38001728ff2708ab288f`.
The single 504-byte descriptor terminates with no next pointer. The pinned
Asahi parser and the packet decoder agree on every register. The Apple
header selects input BAR 4 and output BAR 5. The 128-byte read and
64-byte destination row agree with the callback and fit separate 16 KiB
segments. Only two output bytes represent the sum. The existing compact
training loader rejects that stride. The Linux ANEC package has different
selectors and cannot stand in for this image.

The training loader's BAR relocation leaves this task unchanged. Its
bootstrap changes only the NID byte to `0x40`. The 32 KiB command image
includes a zero 16 KiB constant section at offset 512, separately copied
to BAR 2. With no coefficients, the loader requests 32,769 command bytes.
On this 16 KiB page system GEM rounds to 49,152 bytes, leaving synthesized
BAR 1 at offset 32,768 inside the allocation. The host test compiles the
actual `ane_check_sizes` predicate: this envelope passes; a 32 KiB command
allocation, a 503-byte bootstrap or a 503-byte task each fail.

**Admission remains closed.** The following checks require separate evidence:

| Reviewed standalone source | Remaining requirement |
|---|---|
| `ane_submit.h:6–19`, `ane_drv.c:251–287` check the request envelope and look up buffer handles. | Bind the reviewed command, bootstrap, constants and distinct buffers to the executing job; prevent mutation during execution. |
| `ane_drv.c:57–137,201–214` maps BO pages read/write in a device domain and unmaps at object destruction. | Demonstrate per-job DMA containment and fault handling. Port sizes alone cannot prove confinement. |
| `ane_tm.c:156–219` polls idle for up to one second and drains IRQ records without validating their identity. | Match a terminal event to the submitted job and distinguish stale events and faults. |
| `ane_tm.c:211–231`, `ane_drv.c:293–305` clear queue status and release request references after the wait, including timeout. | Demonstrate quiescence or reset before releasing DMA mappings or accepting another job, including failed recovery. |

The host checks do not open a device, build a kernel module, establish
hardware placement or modify any qualification allowlist.

## Standalone guard host tests

Standalone `~/ane_driver` commit `adcc01a` adds a kernel-buildable
transaction guard separate from the six reviewed files above. After
checking the run `50530535184` ZIP digest:

```sh
ANE_T2_HWX="$extracted/bundles/reduce_probe_sum_ax3_1x1x1x64/0.hwx" make -C ~/ane_driver test
```

The mock backend passed the exact task and bootstrap, nine payload
mutations, DMA bounds and alias checks, rejected stale and duplicate
events, retained mappings on timeout and blocked reuse after retirement.
Faults during teardown and failed reset verification retained ownership.
The host guard also passed AddressSanitizer and UndefinedBehaviorSanitizer.
An isolated `7.3.8+` compile linked `ane_guard_begin`, `ane_guard_poll`
and `ane_guard_retire`; no module was installed or loaded.

There is no live guard backend. The existing ioctl still uses the
original shared DMA and idle polling path. Require independently verified
private staging, DART permissions, timestamp freshness, queue and fault
semantics, reset evidence and resource retention across power and removal
events before hardware admission. The event rule in the mock backend
is a hypothesis. Keep the ANEC allowlist empty.

Standalone `~/ane_driver` commit `44fe13a` adds the detached
private-buffer DMA backend (`ane_private.c`, `ane_private.h`,
`tests/private.c`). All host tests and AddressSanitizer /
UndefinedBehaviorSanitizer runs passed against the pinned T2 HWX fixture:
allocation, granule, shared-domain and payload-tamper rejections,
distinct domains with unmapped guard pages, all seven reverse map
rollbacks on `-ECANCELED`, permanent quarantine retention on partial map,
short unmap or timeout, and pinned T2 staging. An isolated DKMS-staged
`7.3.8+` build linked `ane_private_stage`, `ane_private_discard` and
`ane_guard_validate` alongside the guard symbols without installing or
loading a module. In-kernel `verify_private` intentionally returns
`-EOPNOTSUPP`; the running kernel remains `7.1.13+` while
`/home/asahi/linux` provides `7.3.8+`.

The pre-capture scope restriction limited driver work to T2 admission.
The ANEC allowlist remains empty.

## Fairydust `7.1.13+` live backend (`~/ane_driver` `92f1005`)

After restoring the Fairydust `7.1.13+` build tree in `~/linux`
(`ce9f2eba72c0`, preserving USB-C monitor support), `~/ane_driver`
commit `dcb5b44` ported `omacom/linux-aurora` (`aurora-7.3.0-6`)
per-job DART confinement (`ane_dart_confine`), explicit `dart1`/`dart2`
TLB flushes (`ane_dart_invalidate_all`), latch-first DART fault
containment with zeroed scratch-page draining, two-line terminal
completion matching (`0x05000000 | (nid << 16) | (td_count - 1)`), and
fail-closed wedge retention. Commit `92f1005` logs once and W1C-clears
only unmanaged `dart1`/`dart2` stream-15 `NO_TTBR` (`0x8f000001`), while
keeping all `dart0` faults and all other `dart1`/`dart2` fault words
fail-closed. `ane->dart_irq` stays masked under `apple,ane-polled-fault-irq`.

Loaded directly via `insmod` (build ID
`46e9cc2b70e1c4949554e69d556865e735bd5482`; original installed `ane.ko`
backed up at `~/ane_driver/previous-7.1.13+/installed-7.1.13+-ane.ko`),
this module passed:
- All 10 `smoke.py` operations and post-autosuspend `elementwise:add`.
- FreeANE hardware regressions (`verify_asahi.py` 7,488 exact × 2,
  `check_boundaries.py` 0 mismatches, `raw_linear.py` 0/3,072).
- The 4-submission T2 width-64 admission test (`0x5400` control,
  `0x6c10` wide sum on both `0x55` and `0xaa` fills).
- All 318/318 compiled Apple H13 HWX graphs via
  `silicon/h13_capture.py` (45,250 submissions, 4,159,344 raw FP16
  output words, zero DART faults, zero fill mismatches, zero tail
  overwrites).

Driver engineering is complete for Batches B–D.

## T6 telemetry only

`~/ane_driver` is open for telemetry research. Keep `92f1005` and the
loaded build above as the comparison baseline. Preserve submission,
completion matching, DMA confinement, fault handling and power management.
Module replacement requires separate approval.

Start with opt-in recording of the `TM_IRQ_TMST` values already read by
`ane_tm_collect_events`, alongside IRQ line, `TM_IRQ_INFO`, submission
identity and event order. Bound storage and report drops. Preserve the
existing register read and acknowledgement sequence. Validate clock units,
wraparound and event semantics before deriving durations. A queue event
does not by itself identify a descriptor or a DMA interval.

FreeANE's weight-tile cap addresses the observed performance drop. To
explain its cause, seek independent evidence of transferred bytes, busy
intervals and stalls. Keep the historical uncapped runtime distinct from
the capped implementation when comparing measurements.

### Local telemetry references

`~/omarchy-ane` (`3da7be74`) provides the closest working example:

* `ane/include/ane_stats.h` and `ane/ane_stats_show.c` implement a bounded
  submission ring with sequence checks. `tools/ane_tl.py` reads the seven
  fields `seq submit_ns start_ns end_ns tasks rc tmst`. Keep any compatible
  submission summary separate from the richer event stream.
* `ane/src/ane_tm.c` overwrites global `ane_last_tmst` on every event.
  A single value loses line identity and can be stale. In our driver,
  distinguish pre-launch drains from request events, retain both lines and
  use a monotonic submission ID independent of the hardware NID. Drain order
  across lines does not establish hardware event order.
* Reference host checks passed locally: `tools/test_ane_stats.c` linked
  with `ane/ane_stats_show.c`, `ane/test/tm_telemetry_test.py` and all seven
  `tests/test_ane_tl.py` cases. Repeat equivalent tests against our own
  implementation before loading it. Distinguish ring overwrites from a
  hardware event-count error, which must retain its existing failure path.

`~/coreglass` (`1435908`, `coreglass/sampler.py`) consumes cumulative
`busy_ns` and `jobs` from `ane_stats`. The Omarchy producer measures the
union of host submission windows. This can quantify dispatch gaps but
cannot separate DMA and compute. `~/hwx_compiler/josh` uses the same
accounting in its H14 unary receipts. The T8103 clock ladder documented in
`~/ane-linux-experiments/receipts/2026-10-01-t8103-ane-fw-vs-t602x` does
not establish the TM tick rate. Later-generation H16–H18 and
M4 telemetry/trace register descriptions are not established T8103 mappings;
the H13 firmware PMU references found locally are power-control commands,
not readable performance counters. `powermetrics -s ane_power` produced no
ANE power or frequency rows and `ioreg` exposed no live ANE performance
counters. No unverified M1 register probe was installed.

A public review refines this: the counter block is identified, but access is
not. Known: [sbryngelson/ane-guide, chapter
33](https://ane-guide.readthedocs.io/en/latest/part-8-system-internals/33-telemetry.html)
describes 24 framework counter names (NE, L2 and L2PE cycles, stalls, DMA
bytes, energy) and a stats mask at
`ANEProgramCreateArgs+0x6c`; the [ANE-REFERENCE
gist](https://gist.github.com/andyoneal/f1227ad5a5583704bb75a49b703b180f)
reports the H13 counter register block at `0x0190c0xx`; and macOS IOReport
may expose aggregate DRAM bytes, energy and clock residency. A prior
macOS ioreg capture lists the
counter machinery's kext classes (`AppleANEPerfCounterReadFunction`,
`ANEProgramLegacyResource`) but no register map. The [restore analysis](#t8103-restore-analysis)
below recovers offsets and read paths. Power requirements and Linux arming
remain open. On [physical macOS](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md#runtime-and-counters-macos-on-the-physical-m1),
third-party MIL mask 2 reaches program creation as 4 and returns calibrated
DMA differences without an explicit debug flag.
Apple's compiler does expose a related switch: our HWX samples
embed `--enable-summary-performance-stats=false`, and the option probe
recovered its key as `EnableSummaryPerformanceStats` from ANECompiler on
macOS 15 and 26. FreeANE's compiler source emits no stats section. What
public sources do give is the runtime mask key `kANEFPerformanceStatsMask`
(with `_ANEPerformanceStats driverMaskForANEFMask:` mapping 0→0, 1→1, 2→4,
4→8, 8→2 and anything above 0xF→0) and the compiler options channel
(`optionsPlist:`, a two-level plist keyed by `h13g`, or
`ANECCreateCompilerOptionsCFString`). The macOS CI job (`h13-compiler.yml`)
can test the recovered option, but has no ANE to run or arm it. Community
reports in `maderix/ANE`
[issue #57](https://github.com/maderix/ANE/issues/57) confirm that the
`ANECCompile` flags dictionary is the channel that works (`optionsPlist` has
no effect) and that ~220 option names can be recovered from the framework's
strings; [PR #2](https://github.com/maderix/ANE/pull/2) confirms the macOS
arming surface is `_ANEModel.perfStatsMask` feeding `_ANEPerformanceStats`.
Neither gives a Linux path, and neither shows how to arm the mask from Linux.

We acted on the compiler half: `silicon/h13_stats_probe.py` compiles the
width-64 sum once per compiler mode (default, debug, debug-mask, summary,
debug+summary, dump-status, static-analytics, analytics-buffer) through the
bridge and diffs the HWX `LC_SEGMENT_64` section tables. The first hosted run (`67a90bd`, macOS
26.7.3, ANECompiler 9.510.0) exited 0 in both modes but emitted no
`__DEBUG,__debug_info`. Both images were 49,152 bytes with identical sections
(128 const, 64 data, 504 text, 16,384 const), no added or removed sections and
`hwx_size_delta: 0`, although the full-image SHA-256s differed. Those two keys
had been placed in the I/O dictionary. `0f6a4a1` moves them into the flags
dictionary, and the rerun now emits `__DEBUG,__debug_info`: the width-64 sum
grew 49,152 → 65,536 bytes (+16,384), with a 2,232-byte debug section at
offset 16,384 and every other section unchanged. Both images decode as one
program and one task with zero decode errors. The option probe also recovered
`enable-summary-performance-stats`/`EnableSummaryPerformanceStats` from
ANECompiler on macOS 15 and 26. The gist warns that ANECompiler caches
compiled programs, so a bit-identical payload across runs should be repeated
with a per-trial MIL salt. Even the confirmed debug section satisfies only the
compiler prerequisite: nothing here arms a stats mask or maps a stats buffer.
The matrix at `a09bfbf` showed that only the debug flag adds the section
(+16 KiB). The eight-byte size change is confined to the text-bearing
record, including a changed output path. The section embeds the compiler's
50-flag command line, in which no stats-mask or PMU-counter option appears.
See [record comparisons](https://github.com/allbilly/Apple-Neural-Engine/blob/main/docs/freeane.md#h13-debug-records) and runtime
steps in the [macOS measurement archive](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md).

The readable whole-engine channels are aggregate, not
per-descriptor; [freedomtan's
ane_pmu_profiler](https://github.com/freedomtan/ane_pmu_profiler) reaches the
29-register PMU on macOS through `aned` and CoreML. [m1n1's
`hw/ane.py`](https://github.com/AsahiLinux/m1n1/blob/main/proxyclient/m1n1/hw/ane.py)
CLK0-3/CTR0-3 are a 24 MHz timebase, and the local T6001 measurement read CTR
as constant `0x3`. ARM Ltd's [US11663107B2](https://patents.google.com/patent/US11663107B2/en)
(a general performance-monitoring unit for neural-network work) and Apple's
[US20240095541A1](https://patents.google.com/patent/US20240095541A1/en)
(comparing task schedules by a hardware performance metric) describe the
concept but expose no T8103 register interface. The gated block must not be
probed from Linux without an offline-validated prediction. m1n1 has full
register access and could physically read the block, but that does not make it
a validated source: the register mapping is decompile-derived, the per-TD
counters still need the stats-descriptor section to be armed, and an
unverified access while a power domain is off can hang the SoC. On the same
M1, [IOReport around Core ML](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md#ioreport-outcome) showed
flat ANE reads per MiB and [mask 2](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md#calibration-outcome)
gave calibrated DMA differences. Neither brackets our Linux submissions.

A survey of public Linux ANE drivers (`eiln/ane`, `hitori-chan/libane`,
`awesome-os/omarchy-ane`) found no stats-mask or stats-buffer interface;
`omarchy-ane` exposes only PMU power-state addresses, and those are for
T6022/T8112.

The ANE-REFERENCE gist associates stats with `__DEBUG,__debug_info`.
The 25G83 analysis below separates task mapping from buffer sizing.
`CompileANEProgramForDebugging=YES` grows the compiled program by one 16 KiB
page (81,920 to 98,304 bytes through the E5RT options channel). Loading a
verified debug program through the service cache with a nonzero mask remains open.

#### T8103 restore analysis

The option probe at
`2c6d6cb` found both CI VM kernel collections
(`BootKernelExtensions.kc`, 204 entries; `SystemKernelExtensions.kc`, 172
entries) are `MH_FILESET` but contain no ANE kext, and the plain
`kernel.release.*` files are `MH_EXECUTE`. On Asahi, range requests to
Apple's UniversalMac 26.6.2 (25G83) IPSW recovered the `j274ap` identity
with `ApChipID=0x8103` and `kernelcache.release.mac13g`. The 31,197,823-byte
IM4P matched the pinned BuildManifest SHA-384. Its decompressed kernelcache
is 116,637,696 bytes, SHA-256
`36408a3933512f5a5aeb8feee14ae44ae334322515935d2a67a955228469357d`.

```sh
python3 -m venv build/ipsw
build/ipsw/bin/pip install remotezip lzfse
build/ipsw/bin/python -m silicon.h13_ipsw build/t8103-25G83
```

[The extractor](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/h13_ipsw.py) saves five segments and `report.json`
locally. Do not treat the range between fileset headers as a complete kext:
`__TEXT_EXEC`, `__DATA` and the shared `__LINKEDIT` reside elsewhere.
The report includes symbol addresses, segment hashes and initialization
instruction bytes. No Apple binary is checked in.

`ANEH13_PerfCtr` spans 560 bytes up to `ANEH13_TLimitConfig`: ten 56-byte
entries. Names cover NE nominal, throttle and compute cycles, input/output/
kernel stalls, L2 throttle, DMA read/write bytes, DMA read bytes and DPE
energy. These correspond to ten of the 24 framework names (the input stall
label ends in singular `CYCLE`). Each entry is `char name[32]`, a 32-bit
counter ID at `0x20`, a 32-bit register offset at `0x28` and a 32-bit
per-instance stride at `0x34` (zero in the static image):

| ID | Name | Register | ID | Name | Register |
|---:|---|---:|---:|---|---:|
| 0x17 | NE nominal | 0x190c080 | 0x19 | L2 throttle | 0x190c090 |
| 0x18 | NE throttle | 0x190c088 | 0x1e | DMA read/write | 0x190c0b8 |
| 0x1a | NE compute | 0x190c098 | 0x1f | DMA read | 0x190c0c0 |
| 0x1b | input stall | 0x190c0a0 | 0x20 | DPE energy | 0x190c0c8 |
| 0x1c | output stall | 0x190c0a8 |  |  |  |
| 0x1d | kernel stall | 0x190c0b0 |  |  |  |

This is the `0x0190c0xx` block the public gist mentions. Re-decode the table
from the extracted kernelcache with
`build/ipsw/bin/python -m silicon.h13_perfcounter build/t8103-25G83`; the
script checks the extent, unique IDs, uniform zero stride and the 8-byte
register spacing. `ReadPerformanceCounters` has both a direct 64-bit load
and a split-word path. In carry-check mode the helper at `0xfffffe00092bbd9c`
reads high (offset + 4), then low and high, accepting the pair if the two
high words agree. It allows up to 21 low/high attempts. Selection is by the request's
ID list (`ANEPerfCounter`, 32-bit entries) matched against entry `0x20`, in
request order; with a null list, results are written in descriptor-table
order. No kernel-side mask-to-ID table exists: the kext has no bit-scan over
the mask, and the only mapping in evidence is the user-space
[`driverMaskForANEFMask:` permutation](#t6-telemetry-only) applied by `aned`.
`StartPerformanceCounters` is called from `0x9276280` and `0x9276c90`,
`StopPerformanceCounters` from `0x9276ffc`; Start and Stop call
`ReadPerformanceCounters` themselves, and the `ANEPerfRequest` wrapper at
`0x92bb928` forwards a caller-supplied ID list to it. The read is skipped
unless the enable byte at `0x372d` is set (initialized to 1 in
`initializeANEProperties` on this build), the count at `0x3720` is nonzero and
the request passes its flag checks. These offsets are fields of Apple's
device object; the hardware access is `MMIO_base + offset`, where
`MMIO_base` is `[[device + 0xe0e0] + 8]`.

Both archived j313 and j274 ADTs contain `ane-type = 0x40` (`40 00 00 00`).
The previous `0x20` identification conflated the `h13` and `h13g` paths.
`initializeANESoCConfig` reads the `ane-type` property (`0x92afd0c–84`).
With no override, the comparison at `0x92affa4` selects `0x92b1550`,
stores `0x40` at device `+0xe030` and selects `h13g`. At `0x92b15cc–ec`
it installs the same H13 config and descriptor tables as the `0x20`
branch, with counts 1 and 10. Verify against a decompressed ADT with
`python3 -m silicon.h13_perfcounter build/t8103-25G83 --adt PAYLOAD`.
The verifier pins the three segment hashes and checks instruction sites;
it cannot observe a runtime override.

For that config table, `StartPerformanceCounters` writes
the sole `ANEH13_PerfCtrConfig` entry: `0x190c000 ← 0x00000fff00000fff`
(64-bit); `StopPerformanceCounters` writes `0x190c000 ← 0x0000000000000fff`.
Both use **one 64-bit readback**. In the 25G83 `__DATA` entry at
`0xc5c7d48`, byte 25 is zero. Start (`0x92baa10–14`) and Stop
(`0x92bb2b4–b8`) therefore branch to `0x92baa80` and `0x92bb324`.
Both pass `w3=1` to `0x92bbe9c`. The helper stores `x2` at `0x92bbea8`,
falls through `cbz w3` and reads `xzr` at `0x92bbeb4`. The two `wzr`
loads at `0x92bbec4–c8` require `w3=0`. This corrects the earlier width
interpretation. Neither site demonstrates a standalone pre-Start read.
The per-instance programming at
`0x1c09000 + 0x300 × i + 0x54 … 0x78` belongs to the `[+0x372c] & 1` path,
which the decoded initialization leaves clear: `0x92af2ac` stores zero
at `0x3598 + 404 = 0x372c`. The 8-byte
constant at `+0x3718` packs the config-entry count (low word, 1) and the
descriptor count (high word, 10); the high word is also the Read loop bound
at `+0x371c`. The conditional instance-sum path uses the instance count
`[+0x3720]` (16) and each entry's stride at `+0x34`; it is selected only when
bit 0 of entry bytes `+0x31` and `+0x32` is set. All three bytes are zero in
every M1 table entry, so the M1 branch reads each descriptor once through the
plain 64-bit read at `0x92bbd8c`, not the high-word-agreement helper at
`0x92bbd9c`. The macOS calibration measures the client-visible unit. Without an
independent raw unit and a verified path from that read to the client, it
cannot establish reset behavior. The control-field meanings remain undecoded.

The following are **software state in Apple's driver**, never register
addresses. The earlier review missed the writer of `+0x3764`:

| Transition | 25G83 evidence |
|---|---|
| Initialize | `0x92af3bc` clears `0x3598 + 460 = 0x3764`; `0x92af714` sets `+0x372d`. |
| First enable | `0x9276214–18` forms `x24 = device + 0x3764`. After optional subblock enable at `0x9276a78`, the success path increments the reference count at `+0x3760` and stores **one** through `[x24]` at `0x9276bfc`. Two optional indirect calls precede the conditional Start. |
| Failed enable | `0x9276b20–38` sets the count to one, writes `0x0101` at `+0x3765` and calls Disable. This is cleanup, not successful activation. |
| Nested enable | `0x927622c–80` increments a nonzero count. If requested, the subblock path accepts zero or `0xe00002dd` before the optional Start. |
| Start | Checks running (`+0x3767`), `+0x372d` and `+0x3764`. Calls Read with `w5=1` before config; after programming, sets running at `0x92bab34` and calls Read with `w5=0`. |
| Final disable | `0x9276d1c–28` decrements a nonzero count; `0x9276db4–dc0` skips teardown while references remain. Stop runs at `0x9276ffc`; `0x9277420` clears `0x3706 + 94 = 0x3764`. |
| Stop | For `+0xe030 = 0x40`, signed `> 0x3f` at `0x92bb1f0–f4` takes the config branch. With both guards set it uses the Stop entry, calls Read at `0x92bb49c`, then clears running via `0x92bb5a0 → 0x92bb230`. The older `0x92bb218` path skips the config write. |

Read can return cached data. At `0x92bac18–78` a zero reference count,
clear `+0x3764`, or `w6 & 1` selects the fallback at `0x92baf5c`.
Otherwise `w5` or the running flag must have bit zero set. Consequently
Start can reach descriptor MMIO **before** programming, while the Read
called by Stop after the last reference drops can skip hardware entirely.
These call sites alone cannot establish an observed descriptor sequence.

The 25G83 symbol table places both Start calls in `EnableANEClocksAndPower`
(`0x92761dc`). At `0x9276200` it saves the second boolean argument in
`x21`; `cbz w21` skips Start at `0x9276278` and `0x9276c88`. One path
calls `EnableSubblocksClocksAndPower` at `0x9276264` and checks the
return before Start. `DisableANEClocksAndPower` (`0x9276ce0`) optionally
calls `ANETLimitHandlingDuringPowerDown` at `0x9276ff4` before Stop at
`0x9276ffc`. Direct Read sites include Start (`0x92ba950`, `0x92bab54`),
Stop (`0x92bb218`, `0x92bb49c`), `AppleANEPerfCounterReadFunction::callFunction`
(`0x92bb9a4`, `0x92bb9c8`) and a tail branch from `handleStatsBufferUpdate`
(`0x92bcd08`). This direct-branch scan does not resolve indirect calls.

In Asahi source `8626092`, `ane_drv.c:605–612` brackets `drm_ioctl` with
runtime PM and returns on resume failure. Resume remaps TTBR, clears DART
faults and enables TM; suspend invalidates DART and system sleep uses forced
runtime suspend/resume (`:922–943`). The five genpd suppliers on j313 do
not prove equivalent subblock clocks or firmware readiness. A timeout
(`ane_tm.c:387,397`) also cannot certify idle hardware. No verified counter
access window follows from that PM reference, even on successful submissions.

The [macOS client calibration](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md#calibration-outcome)
found 64-byte DMA units despite the `BYTES` names. Raw Linux units, cycle
and stall semantics and DPE energy scale remain unverified.

`initStatsBufferSection` (`0x9211ff0`) looks up the program's
`__DEBUG,__debug_info` Mach-O section and takes the 32-bit value at
`[lookup + 0x28]`, storing it at `ANEProgramCreateArgsOutput + 0xac710`. That
value is a byte length, not a mask: it is the `memcpy` length and the length
argument to `ZinComputeProgramGetIndexOfCompilationUnitFromDebugInfo`, whose
data pointer is `[lookup + 0x18]`. A zero length skips allocation; otherwise
the buffer is allocated, filled from `__debug_info`, mapped into the client
task and recorded at program `+0x49380`. The stats buffer is therefore
Apple's collection and metadata path, while the MMIO counter block is
programmed and read independently by Start and Stop. Whether firmware
additionally gates counting on the stats mask cannot be decided from this
kext.

For Linux, `0x372d` is an Apple software flag, not an MMIO address.
The decode does not establish whether Linux needs Apple's program creation
mask or buffer protocol. Verify power, control sequencing and expected
readings offline before any powered access. See the [Asahi runbook](../asahi-run.md)
for the driver decision and calibration criteria.

In `ANEHWDevice::initializeANEProperties`, the following instructions
establish the previously missing write (unslid addresses on 25G83):

```text
fffffe00092af1e8  mov  w8, #0x3598
fffffe00092af1ec  add  x21, x0, x8
fffffe00092af220  mov  w22, #1
fffffe00092af714  strb w22, [x21, #0x195]
```

The callee-saved registers retain those values through the intervening
calls. `0x3598 + 0x195 = 0x372d`. `StartPerformanceCounters` tests bit 0
via `0x372c + 1`, and `ReadPerformanceCounters` uses `0x372d` directly.
This establishes initialization to one on this build. It does not prove
the value stays set, that a client mask survives `aned`, or that a physical
counter sample is available. No device registers were accessed.

Additional candidates reviewed and rejected as validated sources: the TM
block exposes `TM_COMMITTED` (TM+0x44), read by an existing local fullchain
script, plus `TM_IRQ_UNK1`/`TM_IRQ_UNK2`, which the driver reads and discards;
none has documented semantics. The per-task descriptor fields `ExeCycles`,
`LogEvents`, `Exceptions`, `DebugLogEvents` and `DebugExceptions` are not
established as hardware-updated or host-readable. macOS's DPE performance
counter is not AP-readable on T8103, and the H13 firmware string
`ANE_DRAM_EVENT_STATS_BUFFER_VERSION not supported` implies an event-stats
buffer concept with no documented layout or host interface. Any of these
would need an offline-validated prediction before a powered TM read.

#### Counter access review

Static facts from the 25G83 segments (no device access): Apple's `Start`
writes the sole config entry `0x190c000 ← 0x00000fff00000fff`, `Stop` writes
`0x0000000000000fff`, and `Read` performs one plain 64-bit read per descriptor
on the static M1 path (entry flags `+0x31`/`+0x32` are zero; the
sixteen-instance sum needs them set). All counter I/O goes through
`[[device + 0xe0e0] + 8]` plus a table offset. The descriptor registers are
`0x190c080`–`0x190c0c8` in table order (nominal, throttle, compute, input
stall, output stall, kernel stall, L2 throttle, DMA read/write, DMA read, DPE
energy); `0x190c000` is the config register. Start and Stop values share the
low `0xfff` bits; the difference is bits 32-43, whose meaning is undecoded.
The low bits are therefore not evidence that counting is enabled.

The physical mapping is resolved offline from the T8103 macOS device tree
(25G83 `DeviceTree.mac13g`, ADT payload SHA-256
`3fe566f2cf94f16a35e645d6a738a7f5b5bab7985f311d0bd70ef6c0dce26ec6`, decoded
by [adt_ane.py](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/adt_ane.py)): the ANE node owns a 32 MiB register
aperture `0x26a000000`–`0x26c000000` plus the PMGR window
`0x23b700000`–`0x23b78c000`. The H13 config register is therefore
`0x26b90c000` and the ten descriptors `0x26b90c080`–`0x26b90c0c8`. Linux's
`engine` region starts at aperture offset `0x1c04000`, about 3 MiB above the
counter block. The same node names clock IDs `0x140`–`0x142`, clock gate
`0x12e` and power gate `0x12e`.

The separate j313 and j274 ADT payloads (SHA-256
`034062451d346f4347b494fa88cc215bbd0b8f2a806152b4517c923814d68908` and
`58e42e096f72c30083bd4c8d0a401cd3e068e9e88b51b63d09153d0344c17a42`)
agree under `python -m silicon.adt_ane PAYLOAD --t8103-pmgr`. Using the
[m1n1 PMGR layouts](https://github.com/AsahiLinux/m1n1/blob/main/proxyclient/m1n1/adt.py),
device `0x12e` (`ANE-SYS-V`) has parent `0x68` (`ANE_SYS`), group 12,
index 14: PMGR region 0 + `0x400 + 14 × 8` = `0x23b700470`. The live
Linux device tree links `ane_set1…5` through `ane_base`, `ane_sys_cpu`
and `ane_sys` at offset `0x470`. This identifies a power dependency.

In `pmgr.clocks`, treating `clock-ids` as `(perf_block << 8) | perf_idx`
matches PLL1, PLL2 and PLL3 (clock IDs 11–13). These are candidates:
the encoding and the counter block's source still need confirmation.
Using the same numbers as `pmgr.devices` IDs would select unrelated devices.

The Linux comparison is decisive for now:

- **Not mapped.** The Asahi driver's `engine` mapping is `0x24000` bytes
  (`0x26bc04000`–`0x26bc28000`), a subrange of the 32 MiB ANE aperture. No
  Linux device-tree node covers `0x26b90c000`. Accessing the counters needs a
  platform mapping change as well as a driver change; `ane->engine + offset`
  would be out-of-bounds MMIO.
- **Power yes, clocks no.** Apple's `EnableSubblocksClocksAndPower` drives
  the PMGR power-state registers at `0xc000`–`0xc038`, the same registers
  Linux's genpd provider manages, so the five power domains have a
  register-level Linux equivalent. The macOS node's clock IDs `0x140`–`0x142`
  still have no verified Linux clock control sequence. The Linux node declares
  no clocks. The parent power controller alone cannot certify PLL readiness.
- **No firmware handshake.** macOS loads ANE firmware through
  `RTBuddyService::loadFirmware`. The Linux driver has no RTBuddy service,
  loads no ANE firmware and has no ready protocol, so Apple's cached
  firmware-readiness guards have no verified Linux equivalent.

Predictions for a future approved capture: with no intervening work, two
snapshots return equal values for a persistent counter, zero for the second
if it clears on read, and a larger second value for a free-running counter.
A known 64 MiB FP16 projection should move DMA read bytes by at least the
weight bytes if weights stream per submission, and an idle control should
not move DMA, L2 or stall counters. The full frozen set and decision rules
are in the [trial package](ane-counter-trial.md#frozen-predictions). These
predictions are recorded, not tested.

The [single Linux experiment](ane-counter-trial.md#single-config-experiment)
completed a config read with runtime power forced on and returned `0xfff`.
It did not exercise any descriptor or write. Further access remains blocked
while the counter block has no Linux mapping or any
clock or firmware prerequisite lacks a verified Linux equivalent. The
snapshot collector in the driver is therefore gated at compile time
(`ANE_PERF_MMIO_VERIFIED = 0`) and exercises only mock registers.

### Telemetry implementation and calibration

Driver `1db687e` builds against Fairydust `7.1.13+`. `make test` in
`~/ane_driver` runs the actual drain against mocked registers, checks
the baseline MMIO order and exercises concurrent ring snapshots. The
optional T2 fixture passed with `ANE_T2_HWX` set to the width-64 sum HWX.
The running module was `92f1005` at the time of that record; on this 7.3.9
host the installed `cd7c35c…` build is loaded and `92f1005` is preserved but
incompatible. No clock result is claimed.

The current collector records a start and an end read per TM submission,
an idle read pair through `ane_perf_pair_<platform-device-name>`, and an
unverified status bit until counter width and reset behavior are calibrated.
Descriptor offsets stay aperture-relative and are translated into the mapped
counter page, with the resource size checked at probe; the pair read holds a
runtime-PM reference, and the per-submission end snapshot precedes the F
marker so its timestamp stays inside `[B, F]`. The pair dump also carries a
read-only `cfg ANE_PERF_CONFIG` value, which separates disabled counters from
enabled counters that read zero. The dump parser enforces the descriptor
table, 64-bit range and paired/error rules. MMIO stays gated at compile time
and host tests use mock registers.

After approved deployment, use a fresh binding and exclusive access.
The root-only debugfs file `ane_tm_<platform-device-name>` contains
256 records. The driver README specifies each field. `profile_submit`
and `profile_events` must both be enabled for event collection; record
the original settings and restore them at the end. Capture the starting
header, run a short series of identical previously qualified commands,
then save a complete snapshot before unrelated submissions. Compare
outputs and host times with recording disabled. Repeat with varied idle
gaps and across runtime suspend in separate runs.

```sh
python3 -m silicon.tm_timeline snapshot.txt --since "$START_HEAD" --max-hz "$CLOCK_BOUND"
```

Use an independently justified upper bound on tick frequency. For each
line the analyzer brackets a terminal event between host push and drain.
It intersects frequency intervals across pairs, allowing one tick of
quantization. It rejects missing records, stale events, failed jobs,
ambiguous wraps and inconsistent rates. A compatible interval only
supports a free-running clock hypothesis for that snapshot. It cannot
identify DMA activity or prove a counter survives power transitions.

### Coreglass integration and bounded trial

Driver `8626092` adds load-time `stats=1`. Coreglass `6299491` reads
`busy_ns`, `jobs` and `in_flight` at `accel0/device/ane_stats`. Its Xray
counter importer requires three key/value lines. The offline exporter
`python3 -m silicon.tm_timeline ane_events.txt --coreglass ane_timeline` converts
validated B/P/F host timestamps to newest-first submission rows. Xray
labels this format `omarchy-ane`; the actual producer is `ane_driver`.
The exec interval includes polling and cleanup. Keep the original events
for clock analysis. Synthetic timeline and counter imports passed locally.

On this idle Fairydust host only, run `bash silicon/t6_capture.sh` as the
device owner in an interactive terminal. It verifies local binary hashes,
requests sudo, temporarily swaps only `ane.ko`, and compares 15 submissions
each with raw events disabled/enabled, keeping aggregate stats on. It
attempts to restore `92f1005` on exit, without forced unload. An active
client, wedged device or expired authorization may prevent rollback;
verify the reported build ID before further hardware work. The module
swap requires an idle device and can interrupt other clients. The script
leaves raw files under `build/t6-trial.*`.

### First physical TM trial

The operator ran the trial successfully and restored `92f1005` (verified
via the loaded build ID). [Archived files](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/m1_tm_trial.json)
from `t6-trial.57RCUbVb` replay with `python3 -m silicon.tm_trial`.
Both phases ran 15 checked submissions with host statistics enabled.
The ten non-warmup blocking samples per phase had pooled medians of
53.62 µs with raw events disabled and 52.46 µs enabled. Two short,
sequential runs cannot resolve recording overhead. The 11.017 ms counter
is cumulative across both phases; the enabled phase added 7.883 ms.

All 165 records survived (45 host markers and 120 events). Both lines
agree on the ticks of `0x03400000` and `0x05400003` on all 15 jobs.
Bracket each event between host push and drain, then intersect pairwise
rate bounds for both event types on both lines. Assuming a continuous
clock and no hidden wraps (the replay uses a conservative 10 GHz
hypothesis ceiling, with intervals below 17 ms), the range is
23.998642–24.001761 MHz. A 24 MHz clock implies 41.67 ns/tick and a
178.96 s 32-bit wrap period. No wrap or suspend transition was observed.

At 24 MHz, jobs 2 and 4 span 32.21 and 32.88 µs between these two events
while their host push-to-finish windows span 4,122.82 and 3,097.54 µs.
The discrepancy is outside the measured event interval. Its cause is
unresolved. Coreglass's 20.6% describes host windows in this short run.
Neither the event codes nor this fraction identify DMA utilization,
bank conflicts or the cause of the large-weight slowdown.

## Earlier prototype

An isolated prototype explored bounds checks, completion events, DMA
mapping lifetime and power-state checks. Its tests used simulated registers
and mappings. No prototype was installed, and no experimental command was
submitted through it. Those tests cannot establish safe reset or removal
on physical hardware. The prototype is excluded from the CI changes.

The review established why the experimental commands should stay disabled.
Developing a replacement driver went beyond what FreeANE needed to answer
either question. Current driver work is limited to T6 telemetry.

## Evidence still needed

- **CI:** [hosted simulation](https://github.com/allbilly/Apple-Neural-Engine/actions/runs/50473925952)
  passed at `b8674ef`. The [macOS compiler comparison](https://github.com/allbilly/Apple-Neural-Engine/blob/main/docs/freeane.md#hosted-h13-compiler-comparison)
  passed. [Pinned x86 integration](https://github.com/allbilly/Apple-Neural-Engine/actions/runs/50497593720) passed at `e936bea`.
- **Native reduction:** obtain an independently reviewed base-M1 capture
  of a one-input FP16 width-64 sum. Record the descriptor, placement
  events and raw input and output bits with two destination fills.
  Matmul against ones is a useful control and cannot establish native
  `reduce_sum` behavior.

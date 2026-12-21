# T6 counter verification: base M1 Linux

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


**Stop before further hardware access.** Driver `94c894b`, v2 trial manifest,
kernel `7.3.8+`. The [single config read](ane-counter-trial.md#single-config-experiment)
returned Stop-like `0xfff`. A separate [8 MiB workload](ane-counter-trial.md#two-read-dma-review)
returned DMA read `0 → 0`, an uncalibrated miss. Keep the 64 MiB padded FP16
limit in normal use. The [trial package](ane-counter-trial.md) records a
rejected binary and the original predictions. This checklist does not
authorize a module load, register write or read.

Use the gates below in order for hardware. The offline work in 1–3 can run
independently. Record the commit, test command, output and remaining unknowns
for each gate. Reopen a passed gate only if its inputs change or a test fails.

## 1. Establish when a read is safe — blocked

1. Compare the [25G83 power and activation sequence](freeane-driver-scope.md#counter-access-review)
   with the target guest. Both Start sites and the final Stop path have
   been inspected offline. Verify whether optional indirect calls run.
   For each prerequisite record the operation, ordering, success check,
   Linux equivalent and evidence after resume. Distinguish cached Apple flags
   from hardware status.
2. Confirm the candidate PLL1–3 mapping for `0x140`–`0x142` and identify
   which supply the counter block. Gate `0x12e` resolves to a virtual
   device with parent `ANE_SYS` at PMGR offset `0x470`.
   Five active power domains and a passing projection do not prove this.
3. Trace the firmware-ready checks back to their writers. Require evidence of
   the corresponding Linux state, or evidence that the block is accessible
   without firmware. Absence of a firmware call inside Read is insufficient.
4. Apple's H13 Start and Stop each issue a single 64-bit readback after
   programming config. The driver uses `readq()`. Verify whether an
   independent read **before** programming is supported. Verify the ten
   descriptor reads separately.

**Pass:** a cited sequence covers first power-up, resume, active use and
shutdown with no unresolved dependency. If evidence runs out, leave MMIO off.
A timeout cannot reliably recover a stalled bus transaction. A supported
Linux event with equivalent per-job scope could instead enter at gate 3.

**Current decision:** dynamic m1n1 tracing is the only remaining evidence
path that does not require further unvalidated Linux register access.
Neither Linux read showed counter movement (`0xfff` config, DMA `0 → 0`).
The trace must be compared with the archived 25G83 disassembly because the
guest build may differ. It cannot observe firmware-internal transactions,
every PLL dependency or exact timing. Its absence of an event is
inconclusive. Do not replay a trace as writes.

## 2. Prove the driver fails closed — code fixed, hardware path blocked

Fixed in driver `d001333`: readiness is checked inside `ane_perf_pair()`
before any access, config is read first through the same ops, and a failed
config read stops the pair. `perf_mask=0` is config-only. On T8103, probe now
also requires the `perf` resource to start exactly at the counter block
derived from the engine resource. Host tests cover config-first ordering,
config failure with no descriptor reads, mask 0, mask `0x100` (two DMA-read
reads), full masks and not-ready doing no reads.

Inspection of `ane_tm.c:394–418`: gate and snapshot checks precede PM get;
a failed get returns immediately. Under `engine_lock`, the pair helper
rechecks readiness including mapping, removed, wedged and active PM. Both
success and failure release the lock and PM reference. Host tests do not
exercise kernel PM or concurrent removal. Test those paths before a trial.

| Fixture | Required result |
|---|---|
| Gate off, snapshot off, missing mapping, PM error, removed, wedged, or disabled while waiting for the lock | Zero counter-window reads for each; no PM leak |
| H13 window shifted by `0x1000`, short by one byte, wrong platform, or overlapping `engine` | Reject before access; alignment alone permits a shifted base |
| Config operation fails | No descriptors; explicit failure with no valid-looking sample |
| Mask `0` | Only the verified config sequence; no descriptor reads |
| Mask `0x100` | Config followed by two reads of DMA read at window offset `0xc0` |
| Mask `0x3ff` | Config then two passes over ten descriptors in table order; reject parameter `0x400` |
| Snapshot disabled or device wedged between begin and end | No end reads; unpaired sample excluded from analysis |
| Normal submission | `B`, start reads, push, completion, end reads, `F`; identical submission ID |

Verify the H13 resource starts at `0x26b90c000`, spans at least `0x1000`
bytes and never aliases `engine`. `getconf PAGESIZE` reports 16384 here.
Review the entire 16 KiB page `0x26b90c000`–`0x26b90ffff` for mapping conflicts;
keep software bounds at `0x1000`. Require the same checks on any fallback.
Keep the normal compile-time gate at zero. Rebuild and identify a new trial
only after review; the old hash is not an approval target.

## 3. Rehearse capture and analysis without hardware

Run from the repository root:

```sh
make -C "$HOME/ane_driver" test
.venv/bin/python -m pytest -q oracle/test_tm_calibrate.py
.venv/bin/python -m pytest -q oracle/
```

The [capture code](https://github.com/allbilly/Apple-Neural-Engine/blob/main/silicon/tm_calibrate.py) keeps historical attribution
and sweeps pinned to `T6_BUILD_ID`. They need only TM. For a reviewed trial:

1. Freeze `trial_manifest()` v2 using the reviewed settings, schedule and
   ordered plans before measurement. Under the exclusive lock pass that
   manifest, `module_path`, `module_sha256` and a fresh `receipt_path` to
   `capture_attribution()`. The module is an uncompressed ELF. Its build ID
   must match the loaded module. Plan inspection uses prepare/free before
   warmup. `test_capture_preflight` exercises successful capture and verifies
   zero submissions on mismatches with a simulated runtime.
2. Both rings retain earlier jobs. An intact matched smoke prefix is allowed;
   capacity includes it (256 TM records at 11 per job, 64 perf slots).
   `test_trial_smoke_prefix` checks extraction, capacity, changed prefixes
   and scoring against the original timing bounds. Keep all four raw dumps.
3. Store the receipt separately from the archive. Pass the original digest
   to `analyze_trial_archive()` along with the reviewed manifest, module
   hash and matrix. Never regenerate it from an archive under review.
   `test_perf_archive_join` rejects mixed traces and rehashed mutations.
   Anyone able to replace both files can replace this evidence.

These tests exercise the offline path through timing scoring. Counter units
and physical attribution remain unverified.

## 4. Approved read-only calibration — pending gates 1–3

Require explicit approval for the exact replacement build, mapping, access
sequence and rollback. Save the installed baseline identity and test the
rollback procedure offline. The [historical collection plan](ane-counter-trial.md#historical-full-collection-plan--blocked-do-not-execute)
is retired. Require a new reviewed procedure.
Keep the lock for the entire trial. Stop on the first failed criterion.

| Case | Verification and action |
|---|---|
| Snapshot off, mask zero | Verify probe address, settings, idle clients, no faults and empty rings |
| Separate config-only dump | Save it before widening. Missing, zero, Stop-like or unexpected config: stop. Start-like bits are a candidate, not proof of counting |
| Two idle pairs | Apply the [original pair rules](ane-counter-trial.md#frozen-predictions). All zeros: stop as inconclusive. Individual zero pairs remain unclassified; no attribution from them |
| Known 32×768×768 projection | Require bit-exact output, both IRQ lines, one matched sample per tile, no loss, valid clock bounds and no fault |
| Counter arithmetic | Synthetic persistent `100→140` gives 40; verified clearing `17→40` gives 40; `0→0` alone proves nothing; reject ambiguous decrease, reset, overflow or read error |
| Units and scope | Vary weight bytes at fixed rows, then rows at fixed weights. Include an idle control. Fit raw increments against known byte increments; validate on a withheld size. Check whether resume changes the baseline before combining epochs |
| Overhead | Keep TM tracing fixed; interleave snapshots off, one descriptor and full mask in reversed orders. Compare paired host and `[B,F]` times. Predeclare the maximum tolerated perturbation before capture |

The driver always reports `UNVERIFIED` and has no known hardware reset or
overflow status source. `join_telemetry()` checks identity; the parser's
arithmetic `delta` is provisional. Require an independent calibration record
for each event used. Preserve raw values and flags. Never write config to
rescue an inactive block. If wedged, reboot to baseline; do not try to unload.

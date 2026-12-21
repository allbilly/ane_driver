# Mac runbook: base M1

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


The [Asahi inventory](asahi-run.md#asahi-739-inventory) found no suitable
event on 7.3.9. The offline review resolved the physical register mapping
from the macOS device tree; a Linux mapping for the ANE aperture and hardware
readiness still block access. See the
[measurement archive](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md) for results and
reproduction commands.

## Counter access

This review can run on Asahi. The [25G83 analysis](docs/freeane-driver-scope.md#t8103-restore-analysis)
already identifies the descriptor table and direct Start, Stop and Read
callers. Work offline; no register probes.

1. Use the [T8103 25G83 extraction instructions](docs/freeane-driver-scope.md#t8103-restore-analysis)
   if the local segments are absent. From the repository root, inspect the
   descriptor table with `python3 -m silicon.h13_perfcounter build/t8103-25G83`.
2. Follow `EnableSubblocksClocksAndPower` and the indirect calls in
   `EnableANEClocksAndPower` through teardown. For each required domain,
   clock and firmware handshake, record the instruction address, Linux
   equivalent and failure path. Include resume failure, timeout and suspend.
   A runtime-PM reference alone does not prove the counter block is live.
3. Document each proposed register's purpose, width, side effects and reset
   behavior. Predict raw deltas for a known workload and an idle control.
   For a future approved test, predict two snapshots with no intervening work:
   a nonzero value repeats if persistent or drops to zero if cleared on read.
   Two zeros are inconclusive. The macOS 64-byte client unit alone cannot
   establish either behavior.
4. Give the [driver reviewer](asahi-run.md#2-if-the-driver-needs-instrumentation)
   the evidence, proposed sequence, predictions and conditions that forbid
   access. If a prerequisite has no verified Linux equivalent, leave MMIO
   disabled and document the missing evidence.

Outcome on Asahi 7.3.9 (no register access): steps 1–2 are recorded in the
[access review](docs/freeane-driver-scope.md#counter-access-review). The
T8103 macOS device tree places the H13 counters at `0x26b90c000` inside the
ANE's 32 MiB aperture at `0x26a000000`, while Linux maps only the 144 KiB
engine subrange. Linux also has no ANE clock driver and no equivalent of
Apple's firmware-ready handshake. MMIO therefore stays disabled. Reopen only
after a reviewed platform mapping change and evidence for each clock and
firmware prerequisite, then repeat steps 3–4 with the driver reviewer.

## Observe Apple's H13 accesses with m1n1

This experiment needs a second Linux or macOS computer running the proxy
client. Ordinary Asahi boot and native Linux measurements need no second
computer. For the 2020 M1 MacBook Air use the [DFU port](https://support.apple.com/en-us/120694)
(leftmost when facing the left side), connected directly by a USB data
cable. Use that connector for proxy mode; no DFU restore is involved.
An Orange Pi 5 running Linux is a candidate host; its proxyclient setup
has not been tested. Use macOS 14.8.3 or 13.5 for the guest rather than
the installed 27.3. A separate volume keeps the primary OS intact, but
installing it and changing boot policy require explicit approval.

Follow Asahi's [hypervisor guide](https://asahilinux.org/docs/sw/m1n1-hypervisor/)
on a separate test installation. It lists M1 guests 13.5 and 14.8.3.
The archived 25G83 disassembly is a comparison point. Record the actual
guest build; kernel addresses and private APIs can differ. Boot policy
changes require separate approval. Leave the primary OS and Asahi boot
configuration alone.

This is now the primary activation investigation, not a Linux trial
prerequisite check: two Linux reads showed no counter movement. The trace
should identify which Start/Stop controls Apple actually reaches, including
post-write config readbacks, descriptor reads at `0xc0`, clock/power writes
and firmware handshakes. It cannot prove that Linux may perform the same
accesses.

On the host, after proxy setup, select the first proxy serial device
(`M1N1DEVICE`, see [proxy mode](https://asahilinux.org/docs/sw/m1n1-user-guide/#proxy-mode)).
Use matching m1n1 and proxyclient builds. The script targets the
[upstream tracer API](https://github.com/AsahiLinux/m1n1/blob/1c6e5d8914628250709350418546f6bdc426f8cd/proxyclient/m1n1/hv/__init__.py).
From the m1n1 checkout, with `ANE_REPO`, `GUEST_BUILD` and `KERNEL` set
to the repository path, test OS build and matching extracted kernel path:

```sh
export H13_TRACE="$PWD/h13-$(date +%Y%m%d-%H%M%S).jsonl"
export H13_GUEST="$GUEST_BUILD $(shasum -a 256 "$KERNEL")"
python3 proxyclient/tools/chainload.py build/m1n1.macho
python3 proxyclient/tools/run_guest.py -m "$ANE_REPO/silicon/h13_m1n1.py" \
  "$KERNEL" -- "debug=0x14e serial=3 apcie=0xfffffffe -enable-kprintf-spam wdt=-1 clpc=0"
```

Require `H13 trace registered` before guest startup. Stop on script errors,
mapping conflicts or guest faults. Preserve the console log. Establish
that the guest ANE actually works, then compare idle, a known
[counter workload](https://github.com/allbilly/freeane/blob/main/docs/macos-measurements.md#calibration-outcome) and
idle again. Save the guest output and build identity alongside the trace.
If the guest lacks the ANE service or the workload fails, report that
failure. After capture, on the host:

```sh
python3 "$ANE_REPO/silicon/h13_m1n1.py" "$H13_TRACE"
```

Inspect the first config access, widths, Start/Stop values, descriptor
reads at offset `0xc0` and surrounding `ane_sys` and `ane_power` records.
The script registers asynchronous observers only. It cannot see firmware
internal transactions or identify every PLL dependency. Sequence numbers
and timestamps reflect host delivery; USB loss, cross-CPU ordering and
hypervisor overhead preclude timing attribution. A missing event is
inconclusive. A post-write readback does not establish that Linux can
safely read an uninitialized block. Never replay the trace as register writes.

# Known issue: H13 performance counters are inactive or inaccessible on base M1

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


Normal builds keep `ANE_PERF_MMIO_VERIFIED=0`. There is no runtime bypass.
Both one-shot experiments are consumed. Zero deltas do not establish zero
traffic. No further hardware trials, MMIO or configuration writes are approved.
Preserve `92f1005`, the [rollback module](ane-counter-trial.md#build-identity)
and the original attempt logs. The driver goal is reliable, calibrated events
regardless of how FreeANE splits weights.

## Remaining work

Follow the [verification gates](t6-verification.md) in order.

- [ ] **Trace counter activation with m1n1.** The [one-shot read](ane-counter-trial.md#single-config-experiment)
  returned Stop-like `0xfff`; the separate [DMA probe](ane-counter-trial.md#two-read-dma-review)
  returned `0 → 0`. Do not repeat either; no Linux access is currently
  justified. Prepare a supported macOS test guest and USB tracing host, then
  [observe Apple's accesses](../mac-run.md#observe-apples-h13-accesses-with-m1n1)
  for Start/Stop, clocks and firmware. Boot changes need separate approval.
  Record what the trace cannot show and any unmanaged DART latch.
- [ ] **[Review a new trial](ane-counter-trial.md).** Verify the exact
  access sequence, kernel, hashes and rollback. Obtain separate approval
  before loading or accessing any additional registers.
- [ ] **[Calibrate on Linux](../asahi-run.md#3-join-and-calibrate).** Establish
  units, scope, reset/clear behavior and overhead per event.

## Evidence

- [Mapping, readiness and telemetry history](freeane-driver-scope.md)
- [Historical profiling preflight](profiling.md)
- [Asahi inventory and calibration](../asahi-run.md)
- [Mac tracing runbook](../mac-run.md)

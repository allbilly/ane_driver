# T8103 ANE review branches

These local branches preserve the tested bases. Each row lists commits in
review order. The later changes were measured on top of the earlier ones.

| Repository | Base | Review branch | Commits |
| --- | --- | --- | --- |
| `~/omarchy-ane` | `886bd429a97a` | `ane/t8103-decode` | `e9d30988` BAR reuse, `0645a909` bounded polling |
| `~/aurora-linux` | `1f8601e72b01` (`stock/t8103-tested`) | `ane/t8103-decode` | `a8bd6e0e` BAR reuse, `c62ad462` bounded polling, `42760a4f` same-client scan avoidance |
| `~/ane_driver` | `f94c98d` (`m1-decode`) | `review/t8103-driver` | `1b548288` three Linux-managed DARTs, `5225651f` opt-in client retention, `259e94ad` CPU frequency QoS |

`m1-decode` already includes local polling and BAR reuse. The driver review
branch splits `e027e1c` into three buildable changes with the same final
driver sources. Keep using `experiment/linux-managed-darts` for builds,
benchmark scripts, tests and these notes. The review series is an alternative
history of the driver changes; merging it back would duplicate them.

Inspect the series without switching the benchmark trees:

```sh
git -C ~/omarchy-ane log --reverse --oneline 886bd429..ane/t8103-decode
git -C ~/aurora-linux log --reverse --oneline stock/t8103-tested..ane/t8103-decode
git -C ~/ane_driver log --reverse --oneline m1-decode..review/t8103-driver
```

Omarchy stays on `main`. Its detached `~/omarchy-ane-patched` worktree
intentionally carries the matrix patches as local changes. Aurora's Git
checkout is shallow and sparse, with the ANE directory and required headers.
`~/aurora` and `~/aurora-patched` remain the extracted build snapshots.
The matrix applies polling before BAR reuse; the review branches put BAR
reuse first to match the isolated benchmarks. Both upstream branch tips
were checked byte-for-byte against the corresponding patched driver files.
Refreshing the matrix does not move the review branches.

## Evidence

T8103, kernel `7.3.8+`, SmolLM2-135M F16, forced FreeANE TG128,
llama.cpp `012ae5e2`, 20 balanced randomized AB/BA pairs per comparison.
Values are median paired changes with approximate 95% bootstrap intervals.

| Change from A to B | Change | Interval | B wins |
| --- | ---: | ---: | ---: |
| Omarchy stock → BAR reuse | +12.74% | +12.09 to +13.52% | 20/20 |
| Omarchy BAR reuse → add polling | +3.13% | +2.83 to +3.72% | 20/20 |
| Aurora stock → BAR reuse | +12.66% | +12.24 to +13.20% | 20/20 |
| Aurora BAR reuse → add polling | +3.69% | +3.20 to +4.08% | 18/20 |
| Aurora BAR reuse and polling → skip same-client scans | +3.22% | +2.71 to +3.64% | 20/20 |
| Aurora with all three → disable CPU boost | +0.14% | −0.37 to +0.51% | 12/20 |
| Aurora with all three → optimized local | −0.17% | −0.36 to −0.03% | 5/20 |
| Local strict → retention, BAR reuse and polling, boost off throughout | +41.26% | +40.59 to +42.03% | 20/20 |

The last Aurora comparison measured 96.59 vs 96.36 tokens/s (arm medians).
The boost interval includes zero. Local retention lets jobs reach earlier
buffers of the same DRM client; use it only for trusted workloads.

From the prepared FreeANE checkout, `bash ~/ane_driver/scripts/aurora.sh`
reruns the sweep, boost and local comparisons. See the
[qualification procedure](../README.md#hardware-qualification) for stress
and power checks. The latest sweep build passed both operator suites and
simulated confinement tests. Repeat full qualification on it before
submission. Supervised sleep, live fault recovery and independent physical
rail measurements are still outstanding. No signed-off-by trailers were
added; review each project's contribution requirements before sending.

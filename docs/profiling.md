# Historical profiling and module preflight

> Historical research from [Apple-Neural-Engine at 6d48f12](https://github.com/allbilly/Apple-Neural-Engine/tree/6d48f120991948efb56ef4ba4cccbc4746bafed8).
> Relative tool paths and commands assume that checkout unless stated otherwise.
> Hardware procedures require fresh review and approval. Never repeat either one-shot probe.


#### Profiling module preflight

The October 7 module is preserved at `~/ane_driver/previous-7.1.13+/ane.ko`
after extracting `~/ane/kmod` into `~/ane_driver`. Its build ID was
`126b615316a0a85be5e7f94dd1b6052bec0f03b1` and SHA-256
`ea582d707f6dc353fab8caa17e9469e2b02322d4dc3dc41768797952c5105dfb`.
The module file and `ane_tm.c` hashes matched the
[Whisper report](https://github.com/allbilly/ane/blob/ec00e48bb3312b5df4a63dfd2fa48a9a42334ac2/whisper/results/pr3905-asahi-tiny-profiled-20261008.json).
The local driver sources matched that revision. The report records the
file hash; verify the loaded build ID separately for every timing run.

The host ran `7.1.13+`, but `/lib/modules/7.1.13+/build` pointed to
`~/linux` prepared for `7.3.8+`. Check `uname -r`, the build tree's
`include/config/kernel.release` and module `vermagic` before rebuilding.
The two kernels used different `task_struct` stack-canary offsets (2424
versus 2176 bytes). Do not overwrite the October binary using that tree.
`make -C ~/ane_driver check-kernel` rejects this mismatch. The separate
`KVER=7.3.4-401.asahi.fc44.aarch64+16k` build produced both modules for
Fedora development headers only. The 10 smoke cases, 7,488 scaled outputs
and 3,072 raw FP16 outputs passed on the existing loaded `7.1.13+` driver.

An isolated reconstruction using Linux `ce9f2eba72c0` and the saved
`7.1.13+` configuration matched the executable instruction bytes, but
lacked the original `Module.symvers` and differed in paths, relocations
and full file hash. Keep the comparison builds offline. Matching hashes
establish file identity; the [ANEC gate](https://github.com/allbilly/Apple-Neural-Engine/blob/main/docs/freeane.md#driver-compatibility-gate)
still applies to experimental commands.

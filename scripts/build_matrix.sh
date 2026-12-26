#!/usr/bin/env bash
# Rebuild the five prepared source trees without installing or loading modules.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
python3 "$repo/scripts/sync_matrix.py" "$@"
if [[ ${1:-} == --check || ${1:-} == --help || ${1:-} == -h ]]; then exit 0; fi
kernel=$(realpath "/lib/modules/$(uname -r)/build")
jobs=${JOBS:-4}
make -j"$jobs" -C "$repo" KDIR="$kernel"
for src in "$HOME"/omarchy-ane{,-patched}; do
    make -j"$jobs" -C "$src/ane" KERNELDIR="$kernel"
done
for src in "$HOME"/aurora{,-patched}; do
    flags=()
    if ! grep -qw apple_pmp_report_ane_perf "$kernel/Module.symvers" ||
       ! grep -qw apple_pmp_report_ane_available "$kernel/Module.symvers"; then
        flags+=("CFLAGS_ane_perf.o=-include $repo/scripts/ane-no-pmp.h")
    fi
    make -j"$jobs" -C "$kernel" M="$src/drivers/accel/ane" CONFIG_DRM_ACCEL_ANE=m \
        "KCFLAGS=-I$src/include -I$src/include/uapi -I$kernel/include/uapi/drm" \
        "${flags[@]}" ane.ko
done
python3 "$repo/scripts/bench_matrix.py" --all --artifacts-only

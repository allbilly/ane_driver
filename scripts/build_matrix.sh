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
build_aurora() {
    local src=$1
    local -a flags=()
    if ! grep -qw apple_pmp_report_ane_perf "$kernel/Module.symvers" ||
       ! grep -qw apple_pmp_report_ane_available "$kernel/Module.symvers"; then
        flags+=("CFLAGS_ane_perf.o=-include $repo/scripts/ane-no-pmp.h")
    fi
    make -j"$jobs" -C "$kernel" M="$src/drivers/accel/ane" CONFIG_DRM_ACCEL_ANE=m \
        "KCFLAGS=-I$src/include -I$src/include/uapi -I$kernel/include/uapi/drm" \
        "${flags[@]}" ane.ko
}
for src in "$HOME"/aurora{,-patched}; do
    build_aurora "$src"
done
# Build the BAR-only controls from clean source without changing either pair.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
git -C "$HOME/omarchy-ane" archive HEAD ane | tar -x -C "$tmp"
git -C "$tmp" apply "$repo/scripts/omarchy-bars.patch"
make -j"$jobs" -C "$tmp/ane" KERNELDIR="$kernel" ANE_VERSION="$(git -C "$HOME/omarchy-ane" rev-parse --short HEAD)-bars"
mkdir "$tmp/aurora"
cp -r "$HOME/aurora/include" "$tmp/aurora/"
mkdir -p "$tmp/aurora/drivers/accel/ane"
cp "$HOME/aurora/drivers/accel/ane/"{Makefile,ane*.h,ane_*.c} "$tmp/aurora/drivers/accel/ane/"
git -C "$tmp/aurora" apply "$repo/scripts/aurora-bars.patch"
build_aurora "$tmp/aurora"
for family in omarchy aurora; do
    if [[ $family == omarchy ]]; then
        base="$HOME/omarchy-ane/ane/ane.ko"
        control="$tmp/ane/ane.ko"
    else
        base="$HOME/aurora/drivers/accel/ane/ane.ko"
        control="$tmp/aurora/drivers/accel/ane/ane.ko"
    fi
    key=$(cat "$base" "$repo/scripts/$family-bars.patch" | sha256sum | cut -d' ' -f1)
    dest="$HOME/.local/state/freeane/bar-controls/$family/$key"
    install -Dm644 "$control" "$dest/ane.ko"
done
python3 "$repo/scripts/bench_matrix.py" --all --artifacts-only

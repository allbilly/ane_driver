#!/usr/bin/env bash
# Manual one-boot test only. No installation or boot configuration changes.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ -d /sys/module/ane_dt || -d /sys/module/ane ]]; then
    echo "ANE already loaded. Start a fresh boot without ane or ane_dt autoload." >&2
    exit 1
fi
grep -qw 'modprobe.blacklist=ane,ane_dt' /proc/cmdline || {
    echo "Use modprobe.blacklist=ane,ane_dt for this boot to prevent legacy autoload." >&2
    exit 1
}
for ko in ane_dt.ko ane.ko; do
    [[ $(modinfo -F vermagic "./$ko") == "$(uname -r) "* ]] || exit 1
done
test -x "$HOME/freeane-matrix/.ci/build/example-matmul"
sudo modprobe apple-dart
sudo insmod ./ane_dt.ko
udevadm settle --timeout=15
for addr in 26b800000 26b810000 26b820000; do
    provider="/sys/bus/platform/devices/$addr.iommu"
    test -L "$provider/driver" || { echo "Missing DART binding: $addr"; exit 1; }
    readlink -f "$provider/driver"
done
test ! -d /sys/module/ane || { echo "Unexpected driver autoload"; exit 1; }
sudo insmod ./ane.ko
udevadm settle --timeout=15
python3 scripts/bench_matrix.py --all
cd "$HOME/freeane-matrix"
.ci/build/example-matmul
python3 -c "from scripts.ci_hardware import check_ops; check_ops('linked'); check_ops('dl')"

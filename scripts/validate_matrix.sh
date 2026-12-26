#!/usr/bin/env bash
# Run from the prepared FreeANE checkout. Never suspend the host automatically.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
matrix=(python3 "$here/bench_matrix.py")
tests=(total bars-spin omarchy-bars aurora-bars omarchy-spin aurora-spin
       aurora-sweep aurora-boost-off omarchy-vs-local aurora-vs-local)
[[ $# == 1 && ( $1 == --run || $1 == --check ) ]] || {
    echo 'usage: bash scripts/validate_matrix.sh --check|--run' >&2
    exit 2
}
[[ -f .ci/build/libfreeane.a && -f scripts/ci_hardware.py && -x .ci/dl/bin/llama-bench ]] || {
    echo 'Run from the prepared FreeANE checkout' >&2
    exit 1
}
"${matrix[@]}" --all --optimized
for test in "${tests[@]}"; do
    "${matrix[@]}" --ab "$test" --pairs "${PAIRS:-20}"
done
if [[ $1 == --check ]]; then exit 0; fi
sudo -v
checks=()
if sudo test -d /sys/kernel/tracing/instances && sudo test -e /sys/kernel/tracing/events/iommu/map/enable &&
   sudo test -e /sys/kernel/tracing/events/iommu/unmap/enable; then
    checks+=(--check-iova)
else
    echo 'SKIP IOVA trace: missing tracefs instances or IOMMU events' >&2
fi
if sudo test -r /sys/kernel/debug/pm_genpd/pm_genpd_summary; then
    checks+=(--check-domains)
else
    echo 'SKIP genpd confirmation: no readable debugfs PM domain summary' >&2
fi
"${matrix[@]}" --all --optimized "${checks[@]}" --run -- \
    python3 "$here/qualify.py" --seconds "${STRESS_SECONDS:-120}"
for test in "${tests[@]}"; do
    echo "Testing $test"
    "${matrix[@]}" --ab "$test" --pairs "${PAIRS:-20}" --run
done

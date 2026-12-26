#!/usr/bin/env bash
set -euo pipefail
cd "$HOME/freeane-matrix"
sudo -v
for test in aurora-sweep aurora-boost-off aurora-vs-local; do
    python3 "$HOME/ane_driver/scripts/bench_matrix.py" --ab "$test" --pairs 20 --run
done

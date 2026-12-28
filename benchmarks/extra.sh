#!/usr/bin/env bash
set -euo pipefail
[[ $# == 2 ]] || exit 2
bin=$1
root=$2
run_group() {
  local name=$1
  shift
  timeout 600 "$bin" --backend cpu --streams 1 --iterations 1000 --runs 5 --output "$root/$name" "$@"
  python3 benchmarks/summary.py "$root/$name"
}
for bytes in 4096 1048576 8388608; do
  run_group copy-$bytes --workload copy --bytes "$bytes"
done
for bytes in 4096 4194304; do
  run_group add-$bytes --workload vector-add --bytes "$bytes"
done
for ms in 1 10 100; do
  count=1000
  if [[ $ms == 100 ]]; then count=100; fi
  run_group delay-$ms --workload delay --delay-ms "$ms" --iterations "$count"
done

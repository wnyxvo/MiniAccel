#!/usr/bin/env bash
# Arguments are two independently built executables and a fresh output directory.
set -euo pipefail
[[ $# == 3 ]] || exit 2
mkdir -p "$(dirname "$3")"
mkdir "$3"
specs=(1-1 4-1 8-1 16-1 32-1 64-1 32-4)
if [[ ${FINAL_PAIRS:-0} == 1 ]]; then specs+=(1-1-1 1-1-16); fi
for spec in "${specs[@]}"; do
  IFS=- read -r streams producers pending <<<"$spec"
  rounds=5
  if [[ ${FINAL_PAIRS:-0} == 1 && $spec == 64-1 ]]; then rounds=10; fi
  for ((i=1;i<=rounds;i++)); do
    order=(A B)
    if (( i % 2 == 0 )); then order=(B A); fi
    for variant in "${order[@]}"; do
      bin=$1
      if [[ $variant == B ]]; then bin=$2; fi
      out="$3/$spec/$variant/$i"
      mkdir -p "$out"
      cmd=(timeout 240 "$bin" --backend cpu --workload nop --contexts 1
           --producers "$producers" --streams "$streams" --max-pending "${pending:-256}"
           --max-inflight 16 --warmup 200 --iterations 10000 --runs 1 --output "$out")
      rc=0
      "${cmd[@]}" >"$out/log" 2>&1 || rc=$?
      printf '%s\t%s\n' "$rc" "${cmd[*]}" >> "$3/commands.tsv"
      if ((rc)); then echo INVALID >&2; exit "$rc"; fi
    done
  done
  for variant in A B; do
    python3 benchmarks/summary.py "$3/$spec/$variant"
  done
done

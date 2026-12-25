#!/usr/bin/env bash
# Use the same disposable initramfs and module checks as Week 3.
set -euo pipefail
if [[ $# != 2 || ( $2 != control && $2 != async ) || -z "$1" ]]; then
  echo "usage: $0 <build_dir> control|async" >&2
  exit 2
fi
bins=(test_kernel_control test_kernel_backend test_runtime test_runtime_kernel)
if [[ $2 == async ]]; then bins+=(test_kernel_routing); fi
for name in "${bins[@]}"; do
  if [[ ! -f "$1/$name" || ! -x "$1/$name" ]]; then
    echo "missing executable: $1/$name" >&2
    exit 1
  fi
done
VM_TIMEOUT=360s WEEK5_MODE="$2" WEEK5_BUILD="$1" TEST_BIN="$1/test_kernel_control" bash scripts/run_week3_vm.sh

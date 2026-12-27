#!/usr/bin/env bash
set -euo pipefail
[[ $# == 2 ]] || exit 2
case $2 in
  stress) export VM_TIMEOUT=4200s ;;
  functional) export VM_TIMEOUT=900s ;;
  bench) grep -qx 'CMAKE_BUILD_TYPE:STRING=Release' "$1/CMakeCache.txt"
         export VM_TIMEOUT=1200s ;;
  *) exit 2 ;;
esac
export WEEK6_BUILD="$1" WEEK6_MODE="$2" TEST_BIN="$1/test_kernel_control"
bash scripts/run_week3_vm.sh

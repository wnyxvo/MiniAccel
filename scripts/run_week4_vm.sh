#!/usr/bin/env bash
set -euo pipefail
dir=${1:-build/week4}
export TEST_BIN="$dir/test_kernel_control" ASYNC_BIN="$dir/test_kernel_async"
bash scripts/run_week3_vm.sh

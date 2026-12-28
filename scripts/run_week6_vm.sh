#!/usr/bin/env bash
set -euo pipefail
[[ $# == 2 ]] || exit 2
case $2 in
  stress) export VM_TIMEOUT=4200s ;;
  functional|st005) export VM_TIMEOUT=900s ;;
  bench) grep -qx 'CMAKE_BUILD_TYPE:STRING=Release' "$1/CMakeCache.txt"
         export VM_TIMEOUT=1200s ;;
  *) exit 2 ;;
esac
export WEEK6_BUILD="$1" WEEK6_MODE="$2" TEST_BIN="$1/test_kernel_control"
kernel=${KERNEL:-build/week3-vm/vmlinuz}
version=$(file -b "$kernel" | sed -n "s/.*version \([^ ]*\).*/\1/p")
[[ -n "$version" ]] || exit 1
for module in driver/mini_accel.ko examples/week2/hello_module/hello_miniaccel.ko; do
  [[ $(modinfo -F vermagic "$module") == "$version "* ]] || exit 1
done
mkdir -p build/w6-serial
export VM_ARCHIVE
VM_ARCHIVE=$(mktemp -d "${W6_ARCHIVE_ROOT:-$PWD/build/w6-serial}/$2.XXXXXXXX")
echo "archive=$VM_ARCHIVE"
bash scripts/run_week3_vm.sh
if [[ $2 == bench ]]; then
  sed -n '/^BEGIN_CSV$/,/^END_CSV$/p' "$VM_ARCHIVE/serial.log" |
    sed '1d;$d' | base64 -d | gzip -dc >"$VM_ARCHIVE/benchmark-raw.csv"
  sed -n '/^BEGIN_BUFFER$/,/^END_BUFFER$/p' "$VM_ARCHIVE/serial.log" |
    sed '1d;$d' | base64 -d | gzip -dc >"$VM_ARCHIVE/buffer-raw.csv"
  python3 -B benchmarks/buffers.py "$VM_ARCHIVE"
  python3 benchmarks/summary.py "$VM_ARCHIVE"
fi
if [[ $2 == st005 ]]; then
  python3 scripts/st005.py "$VM_ARCHIVE"
fi

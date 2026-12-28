#!/usr/bin/env bash
# Run from the repository root. Only the guest loads modules.
set -euo pipefail
umask 077
out="$PWD/build/week3-vm"
kernel=${KERNEL:-$out/vmlinuz}
test_bin=${TEST_BIN:-build/week3/test_kernel_control}
if [[ ! -r "$kernel" ]]; then
  echo "Set KERNEL to a readable kernel image matching the module build." >&2
  exit 1
fi
pkg="${QEMU_PKG:-$out/pkg/usr}"
if [[ -n ${VM_ARCHIVE:-} ]]; then out="$VM_ARCHIVE"; fi
mkdir -p "$out"
root=$(mktemp -d "$out/root.XXXXXX")
trap 'rm -rf "$root"' EXIT
mkdir -p "$root"/{bin,dev,proc,sys,tmp}
cp "$(command -v busybox)" "$root/bin/busybox"
ln -s busybox "$root/bin/sh"
cp scripts/week3_init.sh "$root/init"
chmod 755 "$root/init"
cp driver/mini_accel.ko examples/week2/hello_module/hello_miniaccel.ko "$root/"
bins=("$(command -v strace)" "$test_bin")
pass="WEEK3 PASS"
if [[ -n "${WEEK5_BUILD:-}" ]]; then
  bins+=("$WEEK5_BUILD/test_runtime" "$WEEK5_BUILD/test_kernel_backend"
         "$WEEK5_BUILD/test_runtime_kernel")
  touch "$root/week5-control"
  pass="WEEK5 CONTROL PASS"
  if [[ ${WEEK5_MODE:-control} == async ]]; then
    bins+=("$WEEK5_BUILD/test_kernel_routing")
    touch "$root/week5-async"
    pass="WEEK5 ASYNC PASS"
  fi
elif [[ -n "${ASYNC_BIN:-}" ]]; then
  bins+=("$ASYNC_BIN")
  pass="WEEK4 PASS"
fi
if [[ -n ${WEEK6_MODE:-} ]]; then
  case $WEEK6_MODE in
    st005) bins+=("$WEEK6_BUILD/test_kernel_backpressure") ;;
    stress) bins+=("$WEEK6_BUILD/test_kernel_stress") ;;
    functional) bins+=("$WEEK6_BUILD/test_kernel_stress" "$WEEK6_BUILD/test_kernel_mmap" "$WEEK6_BUILD/kernel_buffer" "$WEEK6_BUILD/test_runtime_kernel") ;;
    bench) bins+=("$WEEK6_BUILD/miniaccel_bench" "$WEEK6_BUILD/miniaccel_buffer_bench") ;;
  esac
  echo "$WEEK6_MODE" > "$root/week6"
  pass="WEEK6 $WEEK6_MODE PASS"
fi
for bin in "${bins[@]}"; do
  cp "$bin" "$root/bin/"
  ldd "$bin" | awk '{for(i=1;i<=NF;i++) if ($i ~ /^\//) print $i}' |
    while read -r lib; do cp -L --parents "$lib" "$root"; done
done
(cd "$root" && find . -print0 | cpio --null -o -H newc | gzip -1) > "$out/initrd.gz"
qemu=(qemu-system-x86_64)
if ! command -v qemu-system-x86_64 >/dev/null; then
  qemu=(env QEMU_MODULE_DIR="$pkg/lib/x86_64-linux-gnu/qemu" LD_LIBRARY_PATH="$pkg/lib/x86_64-linux-gnu"
        "$pkg/bin/qemu-system-x86_64" -L "$pkg/share/qemu"
        -bios "$pkg/share/seabios/bios-256k.bin")
fi
timeout "${VM_TIMEOUT:-180s}" "${qemu[@]}" -machine accel=tcg -cpu max -smp 2 -m 768M \
  -snapshot -nodefaults -no-reboot -display none -serial stdio -nic none \
  -kernel "$kernel" -initrd "$out/initrd.gz" \
  -append 'console=ttyS0 quiet loglevel=3 panic=-1' 2>&1 |
  stdbuf -oL tr -d '\r' | tee "$out/serial.log"
grep -qx "$pass" "$out/serial.log"

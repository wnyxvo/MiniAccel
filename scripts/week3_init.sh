#!/bin/sh
# PID 1 in the disposable initramfs only.
set -eu
[ "$$" = 1 ] || exit 1
export PATH=/bin
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
exec </dev/console >/dev/console 2>&1
trap 'poweroff -f' EXIT
uname -srmo
dmesg > /tmp/before
insmod /hello_miniaccel.ko
rmmod hello_miniaccel
insmod /mini_accel.ko
test -c /dev/mini_accel
ls -l /dev/mini_accel
cat /sys/class/mini_accel/mini_accel/dev
export UBSAN_OPTIONS=halt_on_error=1
ASAN_OPTIONS=detect_leaks=0 strace -X raw -e trace=openat,ioctl,close -o /tmp/trace /bin/test_kernel_control smoke
sed -n '/mini_accel/,/close(/p' /tmp/trace | sed -E 's/0x[[:xdigit:]]{9,}/<addr>/g'
/bin/test_kernel_control
rmmod mini_accel
for path in /dev/mini_accel /sys/class/mini_accel /sys/module/mini_accel; do
  if test -e "$path"; then echo "Residual $path"; exit 1; fi
done
if grep -w mini_accel /proc/devices; then exit 1; fi
echo "PASS unload and registration cleanup"
dmesg | tail -n +$((1 + $(wc -l < /tmp/before))) > /tmp/log
grep -E 'mini_accel|miniaccel week2' /tmp/log
grep -q 'mini_accel: loaded' /tmp/log
grep -q 'mini_accel: unloaded, live_contexts=0' /tmp/log
if grep -Ei 'BUG:|Oops:|WARNING:|KASAN:|kernel panic|general protection fault' /tmp/log; then
  exit 1
fi
echo "WEEK3 PASS"

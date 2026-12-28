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
if test -f /week6; then
  case $(cat /week6) in
    st005) test_kernel_backpressure native; test_kernel_backpressure runtime ;;
    stress) test_kernel_stress ;;
    functional) test_kernel_mmap; kernel_buffer; test_runtime_kernel control; test_kernel_stress matrix ;;
    bench)
      miniaccel_bench --backend kernel --streams 8 --iterations 1000 --output /tmp
      miniaccel_buffer_bench kernel > /tmp/buffer-raw.csv
      gzip /tmp/buffer-raw.csv
      echo BEGIN_BUFFER
      base64 /tmp/buffer-raw.csv.gz
      echo END_BUFFER
      gzip /tmp/benchmark-raw.csv
      echo BEGIN_CSV
      base64 /tmp/benchmark-raw.csv.gz
      echo END_CSV ;;
  esac
else
ASAN_OPTIONS=detect_leaks=0 strace -X raw -e trace=openat,ioctl,close -o /tmp/trace /bin/test_kernel_control smoke
sed -n '/mini_accel/,/close(/p' /tmp/trace | sed -E 's/0x[[:xdigit:]]{9,}/<addr>/g'
/bin/test_kernel_control
if test -f /week5-control; then
  /bin/test_kernel_backend
  /bin/test_kernel_backend native
  /bin/test_runtime present
  /bin/test_runtime_kernel control
  if test -f /week5-async; then
    for mode in early reverse pressure reap; do
      /bin/test_kernel_routing "$mode"
    done
    /bin/test_runtime_kernel async
  fi
fi
if test -x /bin/test_kernel_async; then
  /bin/test_kernel_async
fi
fi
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
grep -q "mini_accel: buffers=0 maps=0 bytes=0$" /tmp/log
if test -f /week6; then
  grep -q "mini_accel: active=0 " /tmp/log
  echo "WEEK6 $(cat /week6) PASS"
  exit 0
fi
echo "WEEK3 PASS"
if test -f /week5-control; then
  grep -q 'mini_accel: active=0 canceled=0$' /tmp/log
  echo "WEEK5 CONTROL PASS"
  if test -f /week5-async; then
    grep -q 'mini_accel: submitter=' /tmp/log
    grep -q 'mini_accel: worker=' /tmp/log
    echo "WEEK5 ASYNC PASS"
  fi
fi
if test -x /bin/test_kernel_async; then
  grep -q 'mini_accel: active=0 canceled=15$' /tmp/log
  grep -q 'mini_accel: submitter=' /tmp/log
  grep -q 'mini_accel: worker=' /tmp/log
  for i in $(seq 1 100); do
    insmod /mini_accel.ko
    test -c /dev/mini_accel
    rmmod mini_accel
    test ! -e /dev/mini_accel
    test ! -e /sys/module/mini_accel
    test ! -e /sys/class/mini_accel
  done
  dmesg | tail -n +$((1 + $(wc -l < /tmp/before))) > /tmp/log
  if grep -Ei 'BUG:|Oops:|WARNING:|KASAN:|kernel panic|general protection fault' /tmp/log; then
    exit 1
  fi
  test "$(grep -c 'mini_accel: unloaded, live_contexts=0' /tmp/log)" = 101
  test "$(grep -c 'mini_accel: buffers=0 maps=0 bytes=0$' /tmp/log)" = 101
  test "$(grep -c 'mini_accel: active=0 ' /tmp/log)" = 101
  echo "PASS 100 extra load/unload cycles, no residual nodes or active jobs"
  echo "WEEK4 PASS"
fi

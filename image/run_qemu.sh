#!/bin/sh
# image/run_qemu.sh: boot the image on the serial console and keep a
# copy of everything printed in console.log (used by extract_policy.sh
# and for the evidence files). Quit QEMU with Ctrl-A then X.
cd "$(dirname "$0")"
LOG=${1:-console.log}
ACCEL=""
[ -w /dev/kvm ] && ACCEL="-enable-kvm"
qemu-system-x86_64 $ACCEL -machine pc -smp 2 --cpu max -m 1024 \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -kernel output/ifs.bin \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -vga none -nographic -serial mon:stdio 2>&1 | tee "$LOG"

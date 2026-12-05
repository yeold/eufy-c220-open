#!/bin/sh
# Build ptz_bin: freestanding ARM hard-float static binary, no libc, no PT_INTERP.
#
# Why -nostdlib: this host has no uClibc cross-toolchain, and the device rootfs
# only has uClibc. A glibc-linked ARM binary would have PT_INTERP
# /lib/ld-linux-armhf.so.3, which does not exist on the camera. Freestanding
# raw-syscall binaries dodge that entirely.
set -e
cd "$(dirname "$0")"

CC=${CC:-arm-suse-linux-gnueabi-gcc}

$CC -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 \
    -nostdlib -nostartfiles -static -Os -fno-builtin -ffreestanding \
    -Wall -Wextra -Wno-unused-parameter \
    -e _start -Wl,--build-id=none \
    -o ptz_bin ptz_bin.c

echo "built: $(pwd)/ptz_bin"
file ptz_bin
readelf -lW ptz_bin | grep -c INTERP | sed 's/^/PT_INTERP entries: /'
echo "--- dynamic deps (should be none) ---"
readelf -dW ptz_bin 2>/dev/null | grep -c NEEDED | sed 's/^/NEEDED entries: /'
ls -l ptz_bin

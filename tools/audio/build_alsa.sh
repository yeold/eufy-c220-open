#!/bin/sh
# Build spk_alsa - freestanding static ARM binary that plays audio via ALSA.
#
# No libc, no librockit, no interpreter: only raw svc syscalls and the standard
# ALSA ioctl numbers. Runs on the camera's uClibc rootfs.
#
# -fno-builtin -ffreestanding is REQUIRED: without it gcc rewrites the
# struct-clearing loop and string length helper into calls to memset/strlen,
# which do not exist in a -nostdlib link.
set -e
cd "$(dirname "$0")"

CC=${CC:-arm-suse-linux-gnueabi-gcc}

$CC -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 \
    -O2 -Wall -Wextra -fno-builtin -ffreestanding \
    -nostdlib -nostartfiles -static \
    -e _start -Wl,--build-id=none \
    -o spk_alsa spk_alsa.c

echo "built: $(pwd)/spk_alsa"
file spk_alsa
echo "PT_INTERP entries: $(readelf -lW spk_alsa | grep -c INTERP)"
echo "NEEDED entries:    $(readelf -dW spk_alsa 2>/dev/null | grep -c NEEDED)"
ls -l spk_alsa
echo
echo "Verify the ALSA constants against /usr/include/sound/asound.h:"
python3 verify_alsa_constants.py | tail -3

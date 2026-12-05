#!/bin/sh
# build_mic.sh - build mic_udp (and ctl_probe) as freestanding static ARM binaries.
#
# These are not linked against the device's libraries on purpose: the mic path is
# raw ALSA ioctls, so there is no reason to pull in libc/uClibc. mic_udp had no
# build script at all until now, which is how an "improved" binary silently stayed
# in the repo while the card kept running the old one.
set -e
cd "$(dirname "$0")"
CC=${CC:-arm-suse-linux-gnueabi-gcc}
# Same compiler, different prefix: not every distribution ships the binutils
# alias, and the name is derived rather than assumed.
XREADELF=${XREADELF:-${CC%gcc}readelf}
CFLAGS="-march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 -O2 -Wall -Wextra"
LDFLAGS="-fno-builtin -ffreestanding -nostdlib -nostartfiles -e _start"

for src in mic_udp ctl_probe spk_alsa; do
    echo "--- $src ---"
    $CC $CFLAGS $LDFLAGS -o $src $src.c
    ls -l $src | awk '{print "built:", $9, $5, "bytes"}'
    if $XREADELF -d $src 2>/dev/null | grep -q NEEDED; then
        echo "!! $src has NEEDED entries (expected none)"
        exit 1
    fi
done
echo "ok: no dynamic dependencies"
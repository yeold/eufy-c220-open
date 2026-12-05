#!/bin/sh
# Build spk_bin - dynamic ARM binary linked against the DEVICE's own libraries.
#
# Why dynamic (unlike tools/ptz): the audio codec is driven through Rockchip MPI
# in librockit.so, and MPI is not a syscall. We therefore link:
#   <device>/lib/librockit.so   (exports RK_MPI_AO_*)
#   <device>/lib/libc.so.0      (uClibc; librockit needs it)
# and set the interpreter to /lib/ld-uClibc.so.0.
#
# The trick that makes this work from a glibc-only host: pass the .so files by
# absolute path with -nostdlib -nostartfiles. The linker then does NOT try to
# find a uClibc crt1.o/sysroot - which does not exist here - and we simply never
# call uClibc stdio (all output is raw write(2)). The result carries
# INTERP=/lib/ld-uClibc.so.0, which is exactly what the camera has.
set -e
cd "$(dirname "$0")"

CC=${CC:-arm-suse-linux-gnueabi-gcc}
FW=${FW:-/home/user/repos/eufy-c220-open-dev/eufy_fw.bin.extracted}
SYSLIB="$FW/0x5a0000-squashfs/lib"
HOMELIB="$FW/0x6f0000-squashfs/lib"

for f in "$SYSLIB/libc.so.0" "$HOMELIB/librockit.so"; do
    [ -f "$f" ] || { echo "missing device library: $f"; exit 1; }
done

$CC -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 \
    -O2 -Wall -Wextra \
    -nostdlib -nostartfiles \
    -Wl,--dynamic-linker=/lib/ld-uClibc.so.0 \
    -Wl,--build-id=none \
    -Wl,-rpath-link="$SYSLIB:$HOMELIB" \
    -e _start \
    -o spk_bin spk_bin.c \
    "$HOMELIB/librockit.so" "$SYSLIB/libc.so.0"

echo "built: $(pwd)/spk_bin"
file spk_bin
echo "--- interpreter (must be /lib/ld-uClibc.so.0) ---"
readelf -lW spk_bin | grep -A1 INTERP | tail -1
echo "--- NEEDED (must exist on the camera) ---"
readelf -dW spk_bin | grep NEEDED
echo "--- MPI symbols bound ---"
readelf -rW spk_bin | grep -c RK_MPI | sed 's/^/R_ARM_JUMP_SLOT entries for RK_MPI: /'
ls -l spk_bin

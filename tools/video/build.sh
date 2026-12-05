#!/bin/sh
# Build the device tools in this directory.
#
# Same linking trick as tools/audio/build.sh: the DEVICE's own librockit.so /
# librkaiq.so and libc.so.0 are linked by absolute path with -nostdlib
# -nostartfiles, and the interpreter is set to /lib/ld-uClibc.so.0. The host
# needs no uClibc sysroot; we simply never call uClibc stdio (all output is raw
# write(1)).
#
# The vendor libraries cannot be redistributed, so when FW does not point at the
# extracted firmware this falls back to *generated stubs*: empty shared objects
# carrying the right SONAME that define exactly the symbols the tool imports.
# The link then produces the same NEEDED entries and the same PLT relocations as
# the real thing, and the device's ld-uClibc resolves every symbol against the
# real libraries at run time. What a stub link cannot do is check the vendor ABI
# or bind data symbols - it refuses those rather than guessing. See README.md.
#
# Which libraries a tool needs is derived from what it calls, so adding a tool
# needs no edit here:
#   rk_aiq_*  ->  librkaiq.so (and libc)
#   RK_MPI_*  ->  librockit.so (and libc)
#   neither   ->  freestanding, static
set -e
cd "$(dirname "$0")"

CC=${CC:-arm-suse-linux-gnueabi-gcc}
NM=${NM:-${CC%gcc}nm}
XREADELF=${XREADELF:-${CC%gcc}readelf}
FW=${FW:-/home/user/repos/eufy-c220-open-dev/eufy_fw.bin.extracted}
SYSLIB="$FW/0x5a0000-squashfs/lib"
HOMELIB="$FW/0x6f0000-squashfs/lib"

MODE=fw
for f in "$SYSLIB/libc.so.0" "$HOMELIB/librockit.so" "$HOMELIB/librkaiq.so"; do
    [ -f "$f" ] || MODE=stub
done
if [ "$MODE" = stub ]; then
    {
        echo "build.sh: no extracted firmware at $FW"
        echo "          linking against generated stubs - the binaries are correct"
        echo "          on the camera, but their use of the vendor ABI is unchecked."
        echo "          Set FW=/path/to/eufy_fw.bin.extracted to link for real."
    } >&2
fi

want=${1:-}
if [ -n "$want" ]; then
    set -- "$want.c"
else
    # Every *.c here is a device tool except three: ts_mux.c is a module the
    # probe #includes (no main), and ts_test.c / dn_logic_test.c are *host*
    # tests that include <stdio.h> and are built with the host compiler
    # (ts_test.c carries its own recipe in its header, dn_logic_test.c is built
    # by test_dn_logic.sh). The cross build must skip all three.
    set --
    for src in *.c; do
        case "$src" in
        dn_logic_test.c|ts_test.c|ts_mux.c) continue ;;
        esac
        set -- "$@" "$src"
    done
fi

# stub_libs <obj> - build one stub per SONAME for this object's imports and
# print the directory on stdout. Prefix decides the owner; anything left over
# (uClibc's __uClibc_main, memcpy, ...) belongs to libc.so.0.
stub_libs() {
    _obj=$1
    _dir=$(mktemp -d "${TMPDIR:-/tmp}/c220stubs.XXXXXX")
    _syms="$_dir/syms"
    $NM -u "$_obj" | awk '{print $NF}' | sed 's/@.*//' | sort -u > "$_syms"

    # A data symbol cannot be stubbed with a function: the caller would read
    # from the wrong kind of address, and that only fails on the device.
    if $XREADELF -sW "$_obj" | awk '$7 == "UND" && $4 == "OBJECT" {print $8}' \
            | grep -q .; then
        echo "build.sh: $(basename "$_obj") imports a data symbol from a vendor" >&2
        echo "          library; that one needs the real firmware (FW=...)" >&2
        rm -rf "$_dir"
        return 1
    fi

    for _pair in librkaiq.so:rk_aiq_ librockit.so:RK_MPI_ libc.so.0:; do
        _son=${_pair%%:*}
        _pfx=${_pair#*:}
        _c="$_dir/$_son.c"
        : > "$_c"
        while read -r _s; do
            [ -n "$_s" ] || continue
            case "$_s" in
            rk_aiq_*) [ "$_son" = librkaiq.so ] || continue ;;
            RK_MPI_*) [ "$_son" = librockit.so ] || continue ;;
            *)        [ "$_son" = libc.so.0 ]   || continue ;;
            esac
            printf 'void %s(void) {}\n' "$_s" >> "$_c"
        done < "$_syms"
        if [ -s "$_c" ]; then
            $CC -shared -nostdlib -fPIC -Wl,-soname,"$_son" \
                -o "$_dir/$_son" "$_c" || { rm -rf "$_dir"; return 1; }
        fi
    done
    rm -f "$_syms" "$_dir"/*.c
    echo "$_dir"
}

for src in "$@"; do
    tool=${src%.c}
    obj="$tool.o"

    $CC -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 \
        -O2 -Wall -Wextra -fno-builtin -ffreestanding -Iinclude -c \
        -o "$obj" "$src"

    rpath_link="$SYSLIB:$HOMELIB"
    stubdir=""
    if [ "$MODE" = fw ]; then
        # Decide the libraries from the tool's UNDEFINED symbols, not from the
        # source text: a grep for RK_MPI_ matches comments too and silently gave
        # v4l2_probe a NEEDED entry on librockit.so that it never uses.
        syms=$($NM -u "$obj")
        libs=""
        if echo "$syms" | grep -q 'rk_aiq_'; then
            libs="$libs $HOMELIB/librkaiq.so"
        fi
        if echo "$syms" | grep -q 'RK_MPI_'; then
            libs="$libs $HOMELIB/librockit.so"
        fi
        [ -n "$libs" ] && libs="$libs $SYSLIB/libc.so.0"
    else
        stubdir=$(stub_libs "$obj")
        libs=""
        for l in librkaiq.so librockit.so libc.so.0; do
            if [ -f "$stubdir/$l" ]; then
                libs="$libs $stubdir/$l"
            fi
        done
        rpath_link="$stubdir"
    fi

    # shellcheck disable=SC2086
    $CC -march=armv7-a -mthumb -mfloat-abi=hard -mfpu=vfpv3-d16 \
        -nostdlib -nostartfiles \
        -Wl,--dynamic-linker=/lib/ld-uClibc.so.0 \
        -Wl,--build-id=none \
        -Wl,-rpath-link="$rpath_link" \
        -e _start \
        -o "$tool" "$obj" $libs
    rm -f "$obj"
    [ -z "$stubdir" ] || rm -rf "$stubdir"

    printf '%-14s %6s bytes  NEEDED: %s\n' "$tool" "$(stat -c %s "$tool")" \
        "$($XREADELF -dW "$tool" | sed -n 's/.*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
done

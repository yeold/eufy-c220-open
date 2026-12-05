#!/bin/sh
# mksdupdate.sh - build the SD-card flash payload for the eufy C220 (T8418N).
#
# NO CAMERA OPENING, NO UART, NO USB. The boot script app.sh checks only for
# /mnt/sdcard/update/version and then runs /home/script/write_to_flash.sh,
# which takes EVERYTHING it verifies against from the card itself:
#
#   version            must differ from /home/version or nothing happens
#   flash_info.txt     one filename per line
#   <name>             image to flash
#   <name>.sig         signature over <name>
#   public_key.der     the key the signature is checked against
#   wolfssl_device     the verifier binary itself
#   sd_update_prepare  write-protect toggler (exit 0 = OK for value 0)
#
# So the "signature check" is self-referential: we supply the key AND the
# verifier. The only real constraints are the filename -> mtd mapping and the
# partition sizes.
#
# Usage: ./mksdupdate.sh <mountpoint-of-fat32-sd> [name=image ...]

set -eu

SD=${1:?usage: $0 <sd-mountpoint> [name=image ...]}
shift || true
HERE=$(cd "$(dirname "$0")" && pwd)
UPD="$SD/update"

# ---- partition table (from the U-Boot env; see memory-bank/systemPatterns.md)
size_of() {
    case "$1" in
        env)      echo 65536 ;;
        idblock)  echo 131072 ;;
        uboot)    echo 196608 ;;
        common)   echo 720896 ;;
        recovery) echo 2818048 ;;
        DID)      echo 65536 ;;
        boot)     echo 1900544 ;;
        rootfs)   echo 1376256 ;;
        home)     echo 6815744 ;;
        model)    echo 2228224 ;;
        log)      echo 131072 ;;
        nvram)    echo 196608 ;;
        misc)     echo 65536 ;;
        config)   echo 65536 ;;
        *) return 1 ;;
    esac
}

command -v openssl >/dev/null || { echo "need openssl"; exit 1; }

mkdir -p "$UPD"

# ---- 1. trust anchor we control (key + verifier both live on the card) ----
if [ ! -f "$HERE/public_key.der" ] || [ ! -f "$HERE/sign_priv.pem" ]; then
    echo "== generating a fresh RSA-2048 keypair (this becomes the trust anchor)"
    openssl genrsa -out "$HERE/sign_priv.pem" 2048 2>/dev/null
    openssl rsa -in "$HERE/sign_priv.pem" -pubout -outform DER \
        -out "$HERE/public_key.der" 2>/dev/null
fi
cp "$HERE/public_key.der" "$UPD/public_key.der"

# The device calls `wolfssl_device 2 <pubkey.der> <file> <file.sig>`. That binary
# is NOT in the firmware, so drop in a shell stand-in with the same contract.
cat > "$UPD/wolfssl_device" <<'VERIFIER'
#!/bin/sh
# stand-in for the vendor verifier: same arguments, same exit-code contract.
mode=$1; key=$2; file=$3; sig=$4
[ "$mode" = "2" ] || exit 1
[ -f "$key" ] || exit 1
[ -f "$file" ] || exit 1
[ -f "$sig" ] || exit 1
openssl dgst -sha256 -verify "$key" -signature "$sig" "$file" >/dev/null 2>&1
exit $?
VERIFIER
chmod 755 "$UPD/wolfssl_device"

# write_to_flash.sh aborts unless `sd_update_prepare 0` returns 0
cat > "$UPD/sd_update_prepare" <<'PREP'
#!/bin/sh
exit 0
PREP
chmod 755 "$UPD/sd_update_prepare"

# ---- 2. no images given: print the mapping and stop ----------------------
if [ $# -eq 0 ]; then
    echo
    echo "No images given. Provide partition-named files, e.g.:"
    echo "  $0 $SD home=/tmp/home-new.sqfs"
    echo
    echo "partition -> size:"
    for p in env idblock uboot common recovery DID boot rootfs home model log nvram misc config; do
        printf '  %-9s %8d bytes\n' "$p" "$(size_of "$p")"
    done
    exit 0
fi

# ---- 3. stage images, pad to partition size, sign ------------------------
: > "$UPD/flash_info.txt"
for spec in "$@"; do
    name=${spec%%=*}
    src=${spec#*=}
    mx=$(size_of "$name") || { echo "unknown partition '$name'"; exit 1; }
    [ -f "$src" ] || { echo "missing image: $src"; exit 1; }
    sz=$(stat -c%s "$src")
    if [ "$sz" -gt "$mx" ]; then
        echo "REFUSING: $src is $sz bytes but '$name' is only $mx"; exit 1
    fi
    dst="$UPD/$name"
    cp "$src" "$dst"
    if [ "$sz" -lt "$mx" ]; then
        pad=$((mx - sz))
        echo "  padding $name with $pad bytes of 0xFF to fill $mx"
        head -c "$pad" /dev/zero | tr '\000' '\377' >> "$dst"
    fi
    openssl dgst -sha256 -sign "$HERE/sign_priv.pem" -out "$UPD/$name.sig" "$dst"
    echo "$name" >> "$UPD/flash_info.txt"
    echo "  staged $name ($mx bytes) + $name.sig"
done

# ---- 4. version file: must DIFFER from /home/version or nothing runs -----
echo "${NEW_VERSION:-9.9.9}" > "$UPD/version"
echo
echo "version file written: ${NEW_VERSION:-9.9.9}"
echo
echo "== SD card ready =="
ls -l "$UPD"
cat <<'NEXT'

On the camera:
  1. power off, insert card, power on
  2. app.sh sees /mnt/sdcard/update/version and runs write_to_flash.sh
  3. each image is verified, then flashcp'd, then the device reboots
  4. REMOVE THE CARD or it reflashes and reboots on every boot

Safety: this writes raw bytes to NOR and nothing verifies the result. Take a
flash dump first (hardware.md) - that is the only way back from a bad partition.
NEXT

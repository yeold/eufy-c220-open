#!/bin/sh
# simulate_write_to_flash.sh - replay the camera's own update script logic.
#
# This does NOT flash anything. It walks write_to_flash.sh's control flow against
# a staged SD directory and reports what the camera would do at each step, so the
# payload can be validated without the device.
#
# Usage: ./simulate_write_to_flash.sh <sd-mountpoint> [device-version]

set -u
SD=${1:?usage: $0 <sd-mountpoint> [device-version]}
DEV_VERSION=${2:-2.2.1.3}
UPD="$SD/update"
fails=0
ok()   { printf '  OK    %s\n' "$*"; }
bad()  { printf '  FAIL  %s\n' "$*"; fails=$((fails+1)); }

echo "== 1. does app.sh enter the update path? =="
# app.sh: if [ -f "/mnt/sdcard/update/version" ]
if [ -f "$UPD/version" ]; then ok "/mnt/sdcard/update/version exists -> write_to_flash.sh runs"
else bad "no update/version -> app.sh skips the update entirely"; fi

echo "== 2. version gate (write_to_flash.sh lines 12-21) =="
if [ ! -f "$UPD/version" ]; then
    bad "no version file -> script would exit 0 (no update)"
else
    V_UPDATE=$(cat "$UPD/version")
    if [ "X$DEV_VERSION" == "X$V_UPDATE" ]; then
        bad "version '$V_UPDATE' == device '$DEV_VERSION' -> script exits 0, nothing flashes"
    else
        ok "device '$DEV_VERSION' != card '$V_UPDATE' -> update proceeds"
    fi
fi

echo "== 3. flash_info.txt present? =="
if [ -f "$UPD/flash_info.txt" ]; then ok "flash_info.txt present"
else bad "no flash_info.txt -> script exits 0"; fi

echo "== 4. sd_update_prepare 0 (write-protect close) =="
if [ -x "$UPD/sd_update_prepare" ]; then
    "$UPD/sd_update_prepare" 0; rc=$?
    [ $rc -eq 0 ] && ok "returned 0" || bad "returned $rc -> script exits 1"
else
    bad "sd_update_prepare missing or not executable -> script exits 1"
fi

echo "== 5. per-file verify + mtd mapping =="
# partition name -> mtd number, from the U-Boot env mtdparts
mtd_of() {
    case "$1" in
        env) echo 0;; idblock) echo 1;; uboot) echo 2;; common) echo 3;;
        recovery) echo 4;; DID) echo 5;; boot) echo 6;; rootfs) echo 7;;
        home) echo 8;; model) echo 9;; log) echo 10;; nvram) echo 11;;
        misc) echo 12;; config) echo 13;; *) return 1;;
    esac
}
while read -r FILE_NAME; do
    [ -n "$FILE_NAME" ] || continue
    FLASH_DEVICE=$(echo "$FILE_NAME" | cut -d '.' -f 1)
    if [ ! -f "$UPD/$FILE_NAME" ]; then
        bad "$FILE_NAME listed but absent on the card -> script exits 1"
        continue
    fi
    # the camera runs: wolfssl_device 2 public_key.der <file> <file>.sig
    if [ -x "$UPD/wolfssl_device" ]; then
        "$UPD/wolfssl_device" 2 "$UPD/public_key.der" "$UPD/$FILE_NAME" "$UPD/$FILE_NAME.sig"
        rc=$?
        [ $rc -eq 0 ] && ok "signature accepted for $FILE_NAME" \
                      || bad "signature REJECTED for $FILE_NAME (rc=$rc)"
    else
        bad "wolfssl_device missing -> 'invalid!' and script exits 1"
    fi
    # /proc/mtd lookup: gsub(":","",$1) then grep for the quoted name
    n=$(mtd_of "$FLASH_DEVICE")
    if [ -n "${n:-}" ]; then
        ok "$FLASH_DEVICE -> /dev/mtd$n (flashcp target)"
    else
        bad "$FLASH_DEVICE is not a known partition -> DEV_NODE empty, flashcp fails"
    fi
    # partition size check (flashcp writes the whole file into the partition)
    case "$FLASH_DEVICE" in
        env) mx=65536;; idblock) mx=131072;; uboot) mx=196608;;
        common) mx=720896;; recovery) mx=2818048;; DID) mx=65536;;
        boot) mx=1900544;; rootfs) mx=1376256;; home) mx=6815744;;
        model) mx=2228224;; log) mx=131072;; nvram) mx=196608;;
        misc) mx=65536;; config) mx=65536;; *) mx=;;
    esac
    sz=$(stat -c%s "$UPD/$FILE_NAME")
    if [ -n "$mx" ] && [ "$sz" -le "$mx" ]; then
        ok "$FILE_NAME is $sz bytes, fits partition ($mx)"
    elif [ -n "$mx" ]; then
        bad "$FILE_NAME is $sz bytes, partition is only $mx"
    fi
done < "$UPD/flash_info.txt"

echo "== 6. stale-card warning =="
ok "REMEMBER: the card must be removed after flashing, or app.sh reflashes on every boot"

echo
if [ $fails -eq 0 ]; then
    echo "RESULT: the camera would accept this card and flash all listed partitions."
    exit 0
else
    echo "RESULT: $fails problem(s) - the camera would abort or misbehave."
    exit 1
fi

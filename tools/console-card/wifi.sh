#!/bin/sh
# wifi.sh - configure the camera's WiFi from a text file on the SD card.
#
# Two files are accepted, checked in this order:
#
#   /mnt/sdcard/wpa_supplicant.conf   wpa_supplicant syntax, used (almost)
#                                     verbatim - paste the file you already use
#                                     on a Raspberry Pi.
#
#   /mnt/sdcard/wifi.conf             plain key=value, easier to type on the way
#                                     past a laptop:
#       ssid=<redacted-ssid>
#       psk=secret
#       country=SE
#       hidden=1                    (optional, AP does not broadcast)
#       static=192.168.1.50/24      (optional; without it: DHCP)
#       gateway=192.168.1.1
#       dns=192.168.1.1
#
# With neither file present nothing happens: whatever config the vendor left in
# /var/run/wpa_supplicant/wpa_supplicant.conf keeps running.
#
# Usage: wifi.sh [apply|status|scan]
#
# `apply` is what stack.sh runs on every boot (detached, after the vendor app is
# dead so nothing fights over the interface). It can also be run by hand over
# telnet to change networks without a reboot.
#
# Safety net: the config in use when `apply` starts is copied to
# /mnt/sdcard/wifi.last-good. If the new one has not associated within 30 s that
# copy is put back and wpa_supplicant restarted, so a typo in the card costs a
# boot's worth of downtime rather than the camera.
#
# Everything is logged to /mnt/sdcard/wifi.log (secrets are never logged).

SD=/mnt/sdcard
CONF=$SD/wpa_supplicant.conf
SIMPLE=$SD/wifi.conf
BAK=$SD/wifi.last-good
RUN=/var/run/wpa_supplicant/wpa_supplicant.conf
LOG=$SD/wifi.log
LOCK=/tmp/wifi.pid
WPA=/wbin/wpa_supplicant
WPACLI=/wbin/wpa_cli

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*"; }

# --- one instance at a time -------------------------------------------------
if [ -f "$LOCK" ]; then
    old=$(cat "$LOCK" 2>/dev/null)
    if [ -n "$old" ] && [ -r "/proc/$old/cmdline" ] && grep -aq 'wifi\.sh' "/proc/$old/cmdline" 2>/dev/null; then
        log "another wifi.sh (pid $old) is running, not starting a second one"
        exit 0
    fi
fi
echo $$ > "$LOCK"

# --- helpers ----------------------------------------------------------------
kv() {  # kv <file> <key> -> value with surrounding quotes stripped
    sed -n "s/^[[:space:]]*$2[[:space:]]*=[[:space:]]*//p" "$1" 2>/dev/null |
        sed -n '1p' | tr -d '"' | tr -d "'"
}

gen_simple() {  # gen_simple <out> - build a wpa_supplicant.conf from wifi.conf
    s_ssid=$(kv "$SIMPLE" ssid)
    s_psk=$(kv "$SIMPLE" psk)
    s_country=$(kv "$SIMPLE" country)
    s_hidden=$(kv "$SIMPLE" hidden)
    if [ -z "$s_ssid" ]; then
        log "wifi.conf has no ssid= line, refusing"
        return 1
    fi
    {
        echo "ctrl_interface=/var/run/wpa_supplicant"
        echo "update_config=1"
        echo "ap_scan=1"
        [ -n "$s_country" ] && echo "country=$s_country"
        # pmf=1 belongs in the global section on this build - inside a network
        # block it is rejected ("unknown network field 'pmf'") and the whole file
        # fails to parse. That was the first bug here.
        echo "pmf=1"
        echo "network={"
        echo "    ssid=\"$s_ssid\""
        if [ -n "$s_psk" ]; then
            echo "    psk=\"$s_psk\""
            # WPA2 and WPA3 in one line - that is what the vendor writes, and
            # this AP negotiates SAE, so WPA-PSK alone is not enough.
            echo "    key_mgmt=SAE WPA-PSK"
        else
            echo "    key_mgmt=NONE"
        fi
        [ "$s_hidden" = "1" ] && echo "    scan_ssid=1"
        echo "}"
    } > "$1"
    return 0
}

start_wpa() {
    killall wpa_supplicant 2>/dev/null
    sleep 1
    # keep the previous run's output: when a new config fails to associate, that
    # file is the only place the reason is written down
    [ -f "$SD/wpa.log" ] && mv -f "$SD/wpa.log" "$SD/wpa.log.prev"
    "$WPA" -Dnl80211 -iwlan0 -c "$RUN" >"$SD/wpa.log" 2>&1 &
    sleep 2
}

# reset_wlan - drop and re-raise the interface. The vendor's own scripts do this
# before every reconnect (ifconfig 0.0.0.0 / down / up); without it the atbm
# driver sometimes keeps the old association and ignores the new config.
reset_wlan() {
    ifconfig wlan0 0.0.0.0 2>/dev/null
    ifconfig wlan0 down 2>/dev/null
    sleep 1
    ifconfig wlan0 up 2>/dev/null
    sleep 1
}

# wait_completed <seconds> -> 0 when wpa_state=COMPLETED
wait_completed() {
    n=$1
    while [ "$n" -gt 0 ]; do
        if "$WPACLI" -i wlan0 status 2>/dev/null | grep -q 'wpa_state=COMPLETED'; then
            return 0
        fi
        sleep 1
        n=$((n - 1))
    done
    return 1
}

ssid_now() { kv_status ssid; }
kv_status() {
    "$WPACLI" -i wlan0 status 2>/dev/null | sed -n "s/^$1=//p" | sed -n '1p'
}

start_ip() {
    s_static=$(kv "$SIMPLE" static)
    s_gateway=$(kv "$SIMPLE" gateway)
    s_dns=$(kv "$SIMPLE" dns)
    killall udhcpc 2>/dev/null
    sleep 1
    if [ -n "$s_static" ]; then
        log "static address $s_static"
        ifconfig wlan0 "$s_static"
        [ -n "$s_gateway" ] && route add default gw "$s_gateway" 2>/dev/null
        if [ -n "$s_dns" ]; then
            echo "nameserver $s_dns" > /tmp/resolv.conf
            echo "nameserver $s_dns" > /etc/resolv.conf 2>/dev/null
        fi
    else
        udhcpc -i wlan0 -t 12 -T 2 -a -x hostname:EufyDevice -b >/dev/null 2>&1 &
        sleep 3
    fi
}

ip_now() {
    ifconfig wlan0 2>/dev/null | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p' | sed -n '1p'
}

# --- apply ------------------------------------------------------------------
apply() {
    if [ -f "$CONF" ]; then
        SRC=$CONF
    elif [ -f "$SIMPLE" ]; then
        SRC=$SIMPLE
    else
        log "no $CONF and no $SIMPLE on the card: leaving WiFi alone"
        return 0
    fi

    NEW=$SD/.wifi.new
    if [ "$SRC" = "$CONF" ]; then
        cp -f "$SRC" "$NEW" || { log "cannot read $SRC"; return 1; }
        if ! grep -q '^[[:space:]]*ctrl_interface' "$NEW"; then
            { echo "ctrl_interface=/var/run/wpa_supplicant"; cat "$NEW"; } > "$NEW.p" &&
                mv -f "$NEW.p" "$NEW"
        fi
    else
        gen_simple "$NEW" || return 1
    fi

    if [ ! -s "$NEW" ] || ! grep -q 'network=' "$NEW"; then
        log "$SRC has no network={...} block - refusing to touch a working link"
        rm -f "$NEW"
        return 1
    fi

    # keep the config that is running now, whatever it is
    if [ -s "$RUN" ]; then
        cp -f "$RUN" "$BAK"
        log "saved the current config to $BAK"
    fi

    ifconfig wlan0 up 2>/dev/null
    killall udhcpc 2>/dev/null
    cp -f "$NEW" "$RUN"
    rm -f "$NEW"
    log "applying $SRC"
    reset_wlan
    start_wpa

    if wait_completed 30; then
        start_ip
        log "associated: ssid=$(ssid_now) ip=$(ip_now)"
        return 0
    fi

    log "not associated after 30 s - rolling back to $BAK"
    if [ -s "$BAK" ]; then
        cp -f "$BAK" "$RUN"
        reset_wlan
        start_wpa
        if wait_completed 20; then
            start_ip
            log "rolled back: ssid=$(ssid_now) ip=$(ip_now) - fix the card and reboot"
        else
            log "rollback did not associate either; the card config needs fixing"
        fi
    else
        log "no previous config to roll back to"
    fi
    return 1
}

case "$1" in
    apply)  apply ;;
    # save - copy the config that is running right now to the card, so you have a
    # working file to edit instead of typing credentials from memory (or from a
    # transcript). Writes wpa_supplicant.conf, which apply then uses verbatim.
    save)
        if [ ! -s "$RUN" ]; then
            log "no running config at $RUN"
            exit 1
        fi
        cp -f "$RUN" "$CONF"
        chmod 600 "$CONF" 2>/dev/null
        log "saved the running config to $CONF (edit it, then reboot or: wifi.sh apply)"
        ;;
    status) "$WPACLI" -i wlan0 status 2>&1; echo "ip=$(ip_now)" ;;
    scan)
        "$WPACLI" -i wlan0 scan 2>&1
        sleep 4
        "$WPACLI" -i wlan0 scan_results 2>&1
        ;;
    *)
        echo "usage: $0 [apply|status|scan]"
        exit 2
        ;;
esac
sync
rm -f "$LOCK"

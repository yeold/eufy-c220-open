#!/bin/sh
# devsh.sh - run commands on the camera over the iq.sh telnetd (port 23).
#
#   ./devsh.sh 'cat /proc/version' 'ls /dev'
#
# Each argument is one command. Output is echoed back by the pty, so this strips
# CRs and the leading "# cmd" echo lines. Read-only by convention: this helper
# is for inspection and for running the bench tools, not for writing flash.
set -eu

HOST=${DEVHOST:-192.168.1.50}
PORT=${DEVPORT:-23}
TRIES=${TRIES:-3}

send() {
    for i in $(seq 1 "$TRIES"); do
        {
            printf 'echo __BEGIN__\n'
            for c in "$@"; do printf '%s\n' "$c"; done
            printf 'echo __END__\n'
            sleep 3
        } | timeout 30 nc -q 3 "$HOST" "$PORT" 2>&1 && return 0
        echo "devsh: connection failed, retry $i" >&2
        sleep 2
    done
    return 1
}

out=$(send "$@") || { echo "devsh: could not talk to $HOST:$PORT" >&2; exit 2; }

# keep only the region between the markers, strip CRs, drop the pty's echo of
# every command line (they appear as "# cmd").
printf '%s\n' "$out" | tr -d '\r' \
    | sed -n '/^__BEGIN__$/,/^__END__$/p' \
    | grep -v '^__BEGIN__$' \
    | grep -v '^__END__$' \
    | grep -v '^# ' \
    | grep -v '^echo __'

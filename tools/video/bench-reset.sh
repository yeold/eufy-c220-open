#!/bin/sh
# bench-reset.sh - find out why the board resets ~40-90 s after the vendor stack
# dies, because M4 ("stop the app, run ours") is exactly that sequence.
#
# Runs ON THE CAMERA. Logs to the SD card every 5 s so the evidence survives the
# reset itself: uptime, which of the key processes are still alive, their CPU
# time from /proc/<pid>/stat, who currently holds /dev/watchdog, and any dmesg
# line that smells like a fault.
#
# Usage:  sh /mnt/sdcard/bench-reset.sh [mode] [seconds] [host-ip]
#   mode = app    kill post_chk + system_call_daemon + baize_eufy, KEEP guard.sh
#   mode = all    also kill guard.sh (what the video benches do today)
#   mode = guard  kill guard.sh only
#   mode = sched  kill resource_scheduler only (the /dev/watchdog holder)
#   mode = feed   kill resource_scheduler, then feed /dev/watchdog ourselves,
#                 then kill the app: proves whether the WDT is what resets us
#                 and whether a shell can keep it happy (the M4 recipe)
#   mode = none   kill nothing (baseline)
#   defaults: app 180 192.168.1.10
mode=${1:-app}
secs=${2:-180}
host=${3:-192.168.1.10}

log=/mnt/sdcard/reset.log
exec >"$log" 2>&1
echo "=== bench-reset start mode=$mode secs=$secs ==="
echo "uptime: $(cat /proc/uptime)"
echo "--- execs before kill ---"
echo "PID USER       VSZ STAT COMMAND"
ps
echo "--- dmesg before kill ---"
dmesg
echo "--- watchdog nodes ---"
ls -l /dev/watchdog*
echo "--- who holds /dev/watchdog ---"
for p in /proc/[0-9]*; do
    if ls -l "$p"/fd 2>/dev/null | grep -q "/dev/watchdog"; then
        echo "HOLDER $p $(cat "$p/cmdline" | tr '\0' ' ')"
    fi
done

case "$mode" in
app)   echo "--- killing post_chk system_call_daemon baize_eufy (guard.sh stays) ---"
       killall -9 post_chk system_call_daemon baize_eufy 2>/dev/null ;;
all)   echo "--- killing post_chk guard.sh system_call_daemon baize_eufy ---"
       killall -9 post_chk guard.sh system_call_daemon baize_eufy 2>/dev/null ;;
guard) echo "--- killing guard.sh only ---"
       killall -9 guard.sh 2>/dev/null ;;
sched) echo "--- killing resource_scheduler only (watchdog holder) ---"
       killall -9 resource_scheduler 2>/dev/null ;;
feed)  echo "--- killing resource_scheduler, then taking over /dev/watchdog ---"
       killall -9 resource_scheduler 2>/dev/null
       sleep 1
       if exec 3>/dev/watchdog; then
           echo "opened /dev/watchdog as fd 3, feeder pid follows"
           ( while :; do echo -n . >&3 || { echo "FEED FAILED"; exit 1; }; sleep 1; done ) &
           echo "feeder pid $!"
       else
           echo "OPEN /dev/watchdog FAILED (rc=$?)"
       fi
       sleep 1
       echo "--- killing post_chk system_call_daemon baize_eufy ---"
       killall -9 post_chk system_call_daemon baize_eufy 2>/dev/null ;;
none)  echo "--- killing nothing ---" ;;
esac
case "$mode" in
app|all|feed)
    sleep 2
    killall -9 baize_eufy 2>/dev/null
    sleep 1 ;;
esac
echo "--- after kill: $(ps | grep -E 'resource_sched|baize_eufy|guard.sh|post_chk|system_call' | grep -v grep) ---"

t=0
while [ "$t" -lt "$secs" ]; do
    sleep 5
    t=$((t + 5))
    {
        echo "=== t=${t}s uptime: $(cat /proc/uptime)"
        echo "  procs: $(ps | grep -E 'resource_sched|baize_eufy|guard.sh|post_chk|system_call' | grep -v grep)"
        for p in /proc/[0-9]*; do
            if [ -r "$p/cmdline" ]; then
                c=$(cat "$p/cmdline" | tr '\0' ' ')
                case "$c" in
                *resource_scheduler*|*baize_eufy*)
                    echo "  ${p%/cmdline}: $(cat "$p/stat" 2>/dev/null)" ;;
                esac
            fi
        done
        echo "  wdt holder: $(for p in /proc/[0-9]*; do ls -l "$p"/fd 2>/dev/null | grep -q '/dev/watchdog' && echo -n "$p "; done)"
        echo "  dmesg fault lines: $(dmesg | grep -icE 'panic|oops|watchdog|wdt|oom|error|fail')"
        dmesg | grep -iE 'panic|oops|watchdog|wdt|oom|segfault' | sed 's/^/    /'
    } >>"$log" 2>&1
    sync
done
echo "=== survived ${secs}s (no reset) ===" 
sync
echo "--- pulling log to host ($host) ---"
tftp -p -l "$log" -r reset.log "$host" 69
echo "bench-reset done"

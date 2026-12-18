#!/bin/sh
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause
#
# The KPI scenarios on the target, as root: cold starts, warm starts, steady state of every
# node alone, and several nodes at once.  The module counts (src/pw-pal-kpi.c); this runs
# the clients and hands the lines to tools/pal-kpi-report.py.
#
#   pal-kpi-run.sh -e            turn the measurement on for pipewire.service (drop-in) and restart it
#   pal-kpi-run.sh [options]     run the scenarios
#   pal-kpi-run.sh -d            remove the drop-in and restart pipewire
#
#   -c N   cold starts per node            (default 10)
#   -w N   warm starts per node            (default 10)
#   -s S   seconds of every steady-state run, and of the concurrent runs (default 30)
#   -i S   idle seconds before a cold start (default 3; the report calls a start cold at 1 s and more)
#   -p F   file played by the sinks        (default /etc/test.wav)
#   -V V   volume of the sink clients, 0-1.0 (default 0.1, about -20 dB; the clients scale the
#          samples before they reach the PAL node, so the PAL calls and their timing are the same)
#   -o D   output directory                (default /var/volatile/pal-kpi-run)
#
# A cold or warm run lasts 3 s, long enough for the first I/O call and the final summary of the
# stream, and shorter than the 5 s the report needs for the steady-state tables.

COLD=10 WARM=10 STEADY=30 IDLE=3 PLAY=/etc/test.wav VOL=0.1 OUT=/var/volatile/pal-kpi-run
SINKS="pal_sink_ll pal_sink_db"
SOURCES="pal_source_mic_db pal_source_mic_raw"
DROPIN=/etc/systemd/system/pipewire.service.d/kpi.conf
KFILE=/var/volatile/pal-kpi.log
HERE=$(dirname "$0")

restart_audio() {
    systemctl daemon-reload
    systemctl kill -s KILL pipewire pipewire-pulse wireplumber 2>/dev/null
    sleep 2
    systemctl reset-failed pipewire pipewire-pulse wireplumber 2>/dev/null
    for u in pipewire wireplumber pipewire-pulse; do
        systemctl is-active "$u" >/dev/null || systemctl start "$u"
    done
    sleep 6
    systemctl is-active pipewire wireplumber pipewire-pulse | tr '\n' ' '
    echo
}

while getopts "edc:w:s:i:p:V:o:" o; do
    case $o in
    e)  mkdir -p "$(dirname $DROPIN)"
        printf '[Service]\nEnvironment=PW_PAL_KPI=1\nEnvironment=PW_PAL_KPI_FILE=%s\nEnvironment=PW_PAL_KPI_INTERVAL=5\n' "$KFILE" > "$DROPIN"
        rm -f "$KFILE"
        restart_audio
        exit 0 ;;
    d)  rm -f "$DROPIN"
        restart_audio
        exit 0 ;;
    c)  COLD=$OPTARG ;;
    w)  WARM=$OPTARG ;;
    s)  STEADY=$OPTARG ;;
    i)  IDLE=$OPTARG ;;
    p)  PLAY=$OPTARG ;;
    V)  VOL=$OPTARG ;;
    o)  OUT=$OPTARG ;;
    *)  sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
    esac
done

PID=$(pgrep -x pipewire | tail -n 1)
if [ -z "$PID" ] || ! tr '\0' '\n' < /proc/$PID/environ | grep -q '^PW_PAL_KPI=1'; then
    echo "pipewire runs without PW_PAL_KPI=1; run '$0 -e' first" >&2
    exit 1
fi
KFILE=$(tr '\0' '\n' < /proc/$PID/environ | sed -n 's/^PW_PAL_KPI_FILE=//p')
if [ -z "$KFILE" ]; then
    echo "PW_PAL_KPI_FILE is not set for pipewire: the lines go to the journal; run '$0 -e'" >&2
    exit 1
fi

mkdir -p "$OUT"
OFF=$(wc -c < "$KFILE" 2>/dev/null || echo 0)

# one client of a node for S seconds; INT lets pw-cat close its stream the normal way
client() {
    case $1 in
    pal_sink_*)   timeout -s INT "$2" pw-cat -p --volume "$VOL" --target "$1" "$PLAY" >/dev/null 2>&1 ;;
    pal_source_*) timeout -s INT "$2" pw-cat -r --target "$1" "$OUT/rec-$1.wav" >/dev/null 2>&1 ;;
    esac
}

{
    echo "date:      $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "kernel:    $(uname -r)"
    echo "pipewire:  $(pipewire --version 2>/dev/null | tail -n 1)"
    echo "module:    $(md5sum /usr/lib/pipewire-0.3/libpipewire-module-pal.so | cut -d' ' -f1)"
    echo "governor:  $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
    echo "loadavg:   $(cat /proc/loadavg)"
    echo "runs:      cold=$COLD warm=$WARM steady=${STEADY}s idle=${IDLE}s volume=$VOL"
} | tee "$OUT/info.txt"

echo "== cold starts: ${IDLE} s without any PAL stream, then 3 s of the node"
for n in $SINKS $SOURCES; do
    i=0
    while [ $i -lt "$COLD" ]; do
        sleep "$IDLE"
        client "$n" 3
        i=$((i + 1))
    done
    echo "   $n x$COLD"
done

echo "== warm starts: the node again 0.3 s after its stream was closed"
for n in $SINKS $SOURCES; do
    sleep "$IDLE"
    client "$n" 3          # not counted: the first of the series is cold
    i=0
    while [ $i -lt "$WARM" ]; do
        sleep 0.3
        client "$n" 3
        i=$((i + 1))
    done
    echo "   $n x$WARM"
done

echo "== steady state: every node alone for ${STEADY} s"
for n in $SINKS $SOURCES; do
    sleep "$IDLE"
    client "$n" "$STEADY"
    echo "   $n"
done

echo "== concurrent: a sink and a source, then all nodes, ${STEADY} s each"
sleep "$IDLE"
client pal_sink_ll "$STEADY" &
client pal_source_mic_db "$STEADY" &
wait
sleep "$IDLE"
for n in $SINKS $SOURCES; do
    client "$n" "$STEADY" &
done
wait

# the closers write the final summaries after the clients are gone
sleep 3
# the lines of this run, behind the boot and init lines of the pipewire process that wrote them
LAST=$(grep -n '^KPI boot' "$KFILE" | tail -n 1 | cut -d: -f1)
{
    if [ "$OFF" -gt 0 ] && [ -n "$LAST" ]; then
        tail -n +"$LAST" "$KFILE" | head -c "$OFF" | grep -E '^KPI (boot|api node=[a-z_]+ sess=0 )'
    fi
    tail -c +$((OFF + 1)) "$KFILE"
} > "$OUT/kpi.log"
echo "== $(grep -c '^KPI ' "$OUT/kpi.log") KPI lines in $OUT/kpi.log"

REPORT=$HERE/pal-kpi-report.py
if command -v python3 >/dev/null && [ -f "$REPORT" ]; then
    python3 "$REPORT" --sessions --json "$OUT/kpi.json" "$OUT/kpi.log" > "$OUT/kpi.md" &&
        echo "== report: $OUT/kpi.md (numbers: $OUT/kpi.json)"
else
    echo "== no python3 or $REPORT here: copy $OUT/kpi.log to the host and run tools/pal-kpi-report.py on it"
fi

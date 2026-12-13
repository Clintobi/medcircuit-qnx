#!/bin/sh
# mc-trace-crash.sh [N]: record a QNX kernel event trace while the pump
# crashes with proposal N (default 5) in flight, then print the events
# that matter: the pump dying on its abort signal, slm starting a new
# pump, and the guardian's process untouched throughout.
N=${1:-5}
OPT=/system/opt/medcircuit
find_tool() {
    for d in /proc/boot /system/bin /system/sbin /bin /sbin /usr/bin /usr/sbin $OPT/bin; do
        if [ -x "$d/$1" ]; then echo "$d/$1"; return 0; fi
    done
    return 1
}
[ -d $OPT/lib ] && LD_LIBRARY_PATH=$OPT/lib:${LD_LIBRARY_PATH:-/proc/boot:/system/lib:/lib:/usr/lib} && export LD_LIBRARY_PATH
TL=$(find_tool tracelogger) || { echo "tracelogger not in this image"; exit 1; }
TP=$(find_tool traceprinter) || { echo "traceprinter not in this image"; exit 1; }
KEV=/data/pump_crash.kev
TXT=/data/pump_crash.txt
rm -f $KEV $TXT
echo "guardian before:"; pidin arg | grep "medcircuit_guardian" | grep -v grep
echo "kernel trace: recording 6 s of kernel events to $KEV"
$TL -n 0 -s 6 -w -f $KEV >/dev/null 2>&1 &
TLPID=$!
sleep 1
pumpctl crash-mid $N
pumpctl run
wait $TLPID
echo "guardian after (same pid, never restarted):"; pidin arg | grep "medcircuit_guardian" | grep -v grep
$TP -f $KEV > $TXT 2>/dev/null
echo "kernel trace: $(wc -l < $TXT) events decoded to $TXT. The ones that matter:"
grep -i -E "medcircuit|signo|procdestroy|proccreate|death" $TXT | head -40

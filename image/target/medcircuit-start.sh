#!/bin/sh
# medcircuit-start.sh: boot launcher for the MedCircuit image.
#
# Runs once from post_startup.sh. It writes the System Launch and
# Monitor (slm) configuration for the two MedCircuit processes and
# starts slm, which then owns them:
#
#   guardian  the safety process. SCHED_FIFO 20, decision log on /data.
#             slm restarts it if it is ever killed (repair = restart).
#   pump      the device process (medcircuit_pump --service). Starts
#             only after the guardian's name exists. slm restarts it
#             after a crash; the guardian is not touched when it does.
#
# When the image was built with a security policy (image/build.sh
# open | secure), each process is launched under its own QNX security
# type with `on -T`, so the policy can confine it:
#   medcircuit_guardian_t  may attach the name medcircuit/guardian
#   medcircuit_pump_t      may only connect to the guardian
#
# If slm is missing from the image, the script says so and falls back
# to plain shell restart loops, so the demo still runs.

MODE=plain
[ -r /system/etc/medcircuit/mode ] && MODE=$(cat /system/etc/medcircuit/mode)
CONF=/tmp/medcircuit-slm.xml
LOG=/data/decision_log.jsonl
CONSOLE=/data/pump.log
BIN=/system/bin
OPT=/system/opt/medcircuit

find_tool() {
    for d in /proc/boot /system/bin /system/sbin /bin /sbin /usr/bin /usr/sbin $OPT/bin; do
        if [ -x "$d/$1" ]; then echo "$d/$1"; return 0; fi
    done
    return 1
}

[ -d $OPT/lib ] && LD_LIBRARY_PATH=$OPT/lib:${LD_LIBRARY_PATH:-/proc/boot:/system/lib:/lib:/usr/lib} && export LD_LIBRARY_PATH

SLM=$(find_tool slm)
ON=$(find_tool on)

: > $CONSOLE
rm -f /tmp/medcircuit_pump.cmd /tmp/medcircuit_pump.fault /tmp/medcircuit_pump.state

G_ARGS="--log $LOG --rt-prio 20 serve-native"
P_ARGS="--service --console $CONSOLE"

if [ "$MODE" != plain ] && [ -n "$ON" ]; then
    G_CMD=$ON; G_ARGS="-T medcircuit_guardian_t $BIN/medcircuit_guardian $G_ARGS"
    P_CMD=$ON; P_ARGS="-T medcircuit_pump_t $BIN/medcircuit_pump $P_ARGS"
else
    G_CMD=$BIN/medcircuit_guardian
    P_CMD=$BIN/medcircuit_pump
fi

echo "---> MedCircuit: image mode '$MODE'"

if [ -z "$SLM" ]; then
    echo "---> MedCircuit: WARNING slm not found in this image; using shell restart loops"
    ( while :; do $G_CMD $G_ARGS; echo "---> guardian exited; restarting"; sleep 1; done ) &
    sleep 1
    ( while :; do $P_CMD $P_ARGS; echo "---> pump exited; restarting"; sleep 1; done ) &
    exit 0
fi

cat > $CONF <<XML
<SLM:system>
    <SLM:component name="guardian">
        <SLM:command>$G_CMD</SLM:command>
        <SLM:args>$G_ARGS</SLM:args>
        <SLM:priority>20f</SLM:priority>
        <SLM:waitfor wait="pathname" polltime="100:10000">/dev/name/local/medcircuit/guardian</SLM:waitfor>
        <SLM:repair backoff="1">restart</SLM:repair>
    </SLM:component>
    <SLM:component name="pump">
        <SLM:depend state="stateless">guardian</SLM:depend>
        <SLM:command>$P_CMD</SLM:command>
        <SLM:args>$P_ARGS</SLM:args>
        <SLM:repair backoff="1">restart</SLM:repair>
    </SLM:component>
    <SLM:module name="medcircuit">
        <SLM:member>guardian</SLM:member>
        <SLM:member>pump</SLM:member>
    </SLM:module>
</SLM:system>
XML

echo "---> MedCircuit: handing guardian and pump to slm ($SLM, config $CONF)"
$SLM $CONF &

#!/bin/sh
# image/build.sh: one command from source to a bootable MedCircuit QNX image.
#
#   ./build.sh plain            no security policy (the earlier image)
#   ./build.sh open             security types on, policy GENERATION on:
#                               boot it, run the demo once, then pull the
#                               generated policy out with extract_policy.sh
#   ./build.sh secure [POLICY]  enforce the policy (default
#                               ./medcircuit.policy.txt); anything the
#                               policy does not allow is refused
#
# Needs the QNX SDP 8.0 environment (source qnxsdp-env.sh first).
# Steps: build the binaries with qcc, find slm/on/tracelogger/traceprinter
# in the SDP target tree and bundle them (plus the shared libraries they
# need) under /system/opt/medcircuit, write the mkqnximage snippets, and
# run mkqnximage.
set -e
MODE=${1:-plain}
POLICY=${2:-medcircuit.policy.txt}
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"

case "$MODE" in plain|open|secure) ;; *) echo "usage: $0 plain|open|secure [policy]"; exit 2 ;; esac
[ -n "$QNX_TARGET" ] && [ -n "$QNX_HOST" ] || { echo "source qnxsdp-env.sh first (QNX_TARGET/QNX_HOST unset)"; exit 1; }
if [ "$MODE" = secure ] && [ ! -f "$POLICY" ]; then
    echo "secure mode needs a policy file: $POLICY not found."
    echo "Build 'open', boot, run the demo, then ./extract_policy.sh <console log>."
    exit 1
fi

echo "== 1/4 building the guardian and pump for QNX 8.0 x86_64"
make -C .. qnx

echo "== 2/4 bundling QNX tools the demo uses"
GEN=generated
rm -rf $GEN && mkdir -p $GEN
echo "$MODE" > $GEN/mode
READELF=$(ls "$QNX_HOST"/usr/bin/*x86_64*readelf 2>/dev/null | head -1 || true)
TOOLS_LINES=""
LIBS=""
for t in slm on tracelogger traceprinter; do
    p=$(find "$QNX_TARGET/x86_64" -type f -name "$t" 2>/dev/null | head -1)
    if [ -z "$p" ]; then echo "   $t: NOT FOUND in SDP target (the boot script will look for it in the image)"; continue; fi
    echo "   $t: $p"
    TOOLS_LINES="$TOOLS_LINES
[perms=0755 uid=0 gid=0] opt/medcircuit/bin/$t = $p"
    if [ -n "$READELF" ]; then
        for lib in $("$READELF" -d "$p" 2>/dev/null | sed -n 's/.*Shared library: \[\(.*\)\].*/\1/p'); do
            case "$lib" in libc.so*|libm.so*|ldqnx*) continue ;; esac
            lp=$(find "$QNX_TARGET/x86_64" -name "$lib" \( -type f -o -type l \) 2>/dev/null | head -1)
            [ -n "$lp" ] && case " $LIBS " in *" $lib "*) ;; *) LIBS="$LIBS $lib"; TOOLS_LINES="$TOOLS_LINES
[perms=0644 uid=0 gid=0] opt/medcircuit/lib/$lib = $lp"; echo "     needs $lib";; esac
        done
    fi
done

echo "== 3/4 writing mkqnximage snippets"
mkdir -p local/snippets
cat > local/snippets/system_files.custom <<SNIP
# local/snippets/system_files.custom (written by image/build.sh, mode: $MODE)
# MedCircuit files in the system partition (mounted at /system).
[perms=0755 uid=0 gid=0] bin/medcircuit_guardian = ../build/x86_64/medcircuit_guardian
[perms=0755 uid=0 gid=0] bin/medcircuit_pump = ../build/x86_64/medcircuit_pump
[perms=0755 uid=0 gid=0] bin/run_demo.sh = ../run_demo.sh
[perms=0755 uid=0 gid=0] bin/medcircuit-start.sh = target/medcircuit-start.sh
[perms=0755 uid=0 gid=0] bin/pumpctl = target/pumpctl
[perms=0755 uid=0 gid=0] bin/mc-trace-crash.sh = target/mc-trace-crash.sh
[perms=0755 uid=0 gid=0] bin/mc-fake-guardian.sh = target/mc-fake-guardian.sh
[perms=0644 uid=0 gid=0] etc/medcircuit/mode = $GEN/mode
$TOOLS_LINES
SNIP
cp target/post_start.custom local/snippets/post_start.custom

echo "== 4/4 mkqnximage ($MODE)"
case "$MODE" in
    plain)  mkqnximage --type=qemu --noprompt --clean ;;
    open)   mkqnximage --type=qemu --noprompt --clean --secpol=open ;;
    secure) mkqnximage --type=qemu --noprompt --clean --secpol=secure --policy="$POLICY" ;;
esac
echo "done: output/ifs.bin + output/disk-qemu.vmdk ($MODE). Boot with ./run_qemu.sh"

#!/bin/sh
# MedCircuit on QNX — the demo sequence.
#
#   1. Start the guardian (its own process). On QNX it serves over
#      native message passing (serve-native); on a host build it serves
#      the identical protocol over TCP so the sequence can be rehearsed.
#   2. Run the simulated infusion pump under its supervisor, with a
#      device crash injected after proposal 3. The supervisor restarts
#      the pump; the guardian is never restarted.
#   2b. Run the AI dosing assistant: a learned proposer (small MLP
#       ensembles) puts real dose proposals to the guardian — several
#       confident, some of them dangerous, all of them decided by the
#       guardian, none by the AI.
#   3. Run the benchmark (determinism evidence).
#   4. Show the tail of the on-device decision log — every proposal
#      above is in the audit trail. (For the harder fault, re-run the
#      pump with --crash-mid 5 instead of --crash-at 3: the pump dies
#      with a check in flight, and that check is still in the log.)
#
# Usage:  ./run_demo.sh [host|qnx]
# Binaries are expected in ./build/host (host) or ./build/x86_64 (QNX),
# or set BIN_DIR.

set -e
MODE=${1:-host}
case "$MODE" in
  qnx)  BIN_DIR=${BIN_DIR:-./build/x86_64} ;;
  *)    BIN_DIR=${BIN_DIR:-./build/host} ;;
esac
LOG=${MEDCIRCUIT_LOG:-./demo_decision_log.jsonl}
STATE=./pump_state.txt
rm -f "$LOG" "$STATE"

echo "=== 1. Guardian starts (safety process) ==="
if [ "$MODE" = "qnx" ]; then
  "$BIN_DIR/medcircuit_guardian" --log "$LOG" serve-native &
else
  "$BIN_DIR/medcircuit_guardian" --log "$LOG" serve 9777 &
fi
GPID=$!
sleep 1

echo ""
echo "=== 2. Infusion pump proposals, crash injected after #3 ==="
if [ "$MODE" = "qnx" ]; then
  "$BIN_DIR/medcircuit_pump" --supervise --crash-at 3 --state "$STATE" || true
else
  "$BIN_DIR/medcircuit_pump" --addr 127.0.0.1:9777 --supervise \
      --crash-at 3 --state "$STATE" || true
fi

echo ""
echo "=== 2b. AI dosing assistant proposals (learned proposer) ==="
if [ \"$MODE\" = \"qnx\" ]; then
  \"$BIN_DIR/medcircuit_pump_ai\" || true
else
  \"$BIN_DIR/medcircuit_pump_ai\" --addr 127.0.0.1:9777 || true
fi

echo ""
echo "=== 3. Determinism: per-rule evaluation latency ==="
"$BIN_DIR/medcircuit_guardian" bench 20000

echo ""
echo "=== 4. On-device decision log (tail) ==="
tail -n 12 "$LOG" || true

kill $GPID 2>/dev/null || true
echo ""
echo "Demo complete. Guardian log: $LOG"

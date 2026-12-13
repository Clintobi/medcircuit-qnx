#!/bin/sh
# image/extract_policy.sh console.log [out]: pull the security policy
# that secpolgenerate recorded out of a captured serial console.
# On the QNX shell (open image), after running the demo once:
#     echo ==MC-POLICY-BEGIN==; cat /dev/secpolgenerate/policy; echo ==MC-POLICY-END==
LOG=${1:-console.log}
OUT=${2:-medcircuit.policy.txt}
tr -d '\r' < "$LOG" | awk '/^==MC-POLICY-END==/{p=0} p{print} /^==MC-POLICY-BEGIN==/{p=1}' > "$OUT"
n=$(wc -l < "$OUT")
if [ "$n" -lt 5 ]; then echo "no policy found between the markers in $LOG"; exit 1; fi
echo "wrote $OUT ($n lines). MedCircuit rules in it:"
grep -n "medcircuit" "$OUT" || echo "(none: did the guardian and pump run under on -T in the open image?)"

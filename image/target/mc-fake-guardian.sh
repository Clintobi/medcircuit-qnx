#!/bin/sh
# mc-fake-guardian.sh: a process with the PUMP's security type tries to
# register itself as the guardian. On the secure image the policy only
# lets medcircuit_guardian_t attach that name, so QNX refuses it.
# (Do not run this on the 'open' image while generating the policy:
# in open mode everything is allowed and recorded, so the policy
# would learn to allow it.)
MODE=$(cat /system/etc/medcircuit/mode 2>/dev/null)
echo "image mode: ${MODE:-unknown}"
echo "fake guardian: on -T medcircuit_pump_t medcircuit_guardian serve-native"
on -T medcircuit_pump_t /system/bin/medcircuit_guardian --log /tmp/fake.jsonl serve-native
echo "fake guardian exit status: $?"

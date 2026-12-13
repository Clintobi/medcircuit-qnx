# Run sheet: recording the QEMU run

This is the first time the SLM, secpol and kernel trace changes run on
a real QNX 8.0 SDP. If any command errors, copy the exact error and
send it with `console.log`; it gets fixed and you re-run that part.

You need: a Linux host (or WSL2) with the QNX SDP 8.0 installed and
`qemu-system-x86_64`, and this repo on branch `qnx-slm-secpol-trace`.

## A. One-time prep (not recorded)

```sh
git clone https://github.com/Clintobi/medcircuit-qnx.git
cd medcircuit-qnx && git checkout qnx-slm-secpol-trace
source ~/qnx800/qnxsdp-env.sh        # your SDP path
cd image
./build.sh open
./run_qemu.sh
```

At the QNX shell (pass 1, teaches the policy what is normal):

```sh
pidin arg | grep medcircuit
pumpctl log &
pumpctl run
pumpctl watch 10; sleep 3; slay medcircuit_guardian
sleep 10
mc-trace-crash.sh 5
medcircuit_guardian bench 2000 --load 2
medcircuit_guardian --rt-prio 20 bench 2000 --load 2
on -T medcircuit_pump_t /system/bin/medcircuit_guardian info
echo ==MC-POLICY-BEGIN==; cat /dev/secpolgenerate/policy; echo ==MC-POLICY-END==
```

Do **not** run `mc-fake-guardian.sh` in this pass. Quit QEMU with
Ctrl-A then X. Back on the host:

```sh
./extract_policy.sh console.log medcircuit.policy.txt
./build.sh secure
```

## B. The recorded take

Start your screen recorder on the terminal window. Use a large font
(about 18 pt) and a dark background. Leave a two-second pause after
each command so the cut has room. One take, no talking; your voice
goes on later.

| Script part | Type this | What should show |
|---|---|---|
| 1 to 3 | `./run_qemu.sh` | QNX boot text. Let it scroll; this covers parts 1 to 3 |
| 4 | (watch the boot) | `Starting MedCircuit (slm: guardian, then pump)`, guardian banner, pump `online` |
| 4 | `pidin arg \| grep medcircuit` | Guardian and pump, each started by slm |
| 4 | `mc-fake-guardian.sh` | `REFUSED: could not register the name` |
| 5 | `pumpctl log &` then `pumpctl run` | Red BLOCK and green PASS lines for the ten proposals |
| 6 | `mc-trace-crash.sh 5` | Guardian pid before, pump dies on proposal 5, guardian pid after is the same, trace events, pump resumes and proposal 5 is BLOCK |
| 7 | `pumpctl watch 10; sleep 3; slay medcircuit_guardian` | Pump prints HOLD, guardian comes back, `link restored`, every check BLOCK |
| 8 | `medcircuit_guardian bench 20000 --load 4` | Times under load at normal priority |
| 8 | `medcircuit_guardian --rt-prio 20 bench 20000 --load 4` | Times under the same load at real-time priority |
| 8 | `tail -5 /data/decision_log.jsonl` | Audit entries, mode `qnx` |
| 9 | `cat /data/pump_crash.txt \| head -20` | Hold on the trace for the closing words |

Then Ctrl-A X to quit.

## C. What to send back in the thread

- The screen recording (any format).
- `image/console.log` from both runs (pass 1 and the take).
- `/data/pump_crash.txt` is in `console.log` already if you ran the
  last row; nothing else to copy out of the VM.
- One voice file per script part, named `part1` to `part9`.

## If something goes wrong

- `REFUSED` does not appear for the fake guardian, or it says
  "another guardian already holds that name": still useful, send the
  log. Part 4 may need its words changed.
- `slm` not found at boot: the start script falls back to shell
  loops and says so. Send the log.
- `tracelogger not in this image`: send the build output from
  `./build.sh secure`.

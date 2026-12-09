# Run on QNX 8.0 — the runbook

Everything in this directory is built and verified on a Linux host. This
runbook is the remaining mechanical path to running it on QNX 8.0
itself. One step — and only one — cannot be done by anyone but the
entrant: **creating the myQNX account and accepting the QNX
Everywhere non-commercial licence**, which gates the SDP download.
That step is first; everything after it is copy-paste.

Target: **QNX SDP 8.0, x86_64, QEMU reference image** (the target the
SDP's Quick Start Guide walks through). Toolchain: `qcc`
(`gcc_ntox86_64`). No other target is claimed.

## Step 0 — the entrant's step (account + licence)

1. Go to the QNX Everywhere get-started page (qnx.com / blackberry.qnx.com)
   and create a **myQNX account** (or sign in).
2. Complete the **QNX Everywhere licence form** — accept the *QNX
   Development License — Non-Commercial*. A licence is then associated
   with the account.
3. Download and install the **QNX Software Center**, sign in with the
   myQNX account, and install the **QNX Software Development Platform
   8.0** package (this also brings the QEMU x86_64 reference image used
   by the Quick Start Guide).

Free for non-commercial use; no payment. Until this is done, nothing
below can run — this is the project's one external blocker.

## Step 1 — build for QNX

```sh
source /path/to/qnx800/qnxsdp-env.sh     # sets QNX_HOST / QNX_TARGET
cd qnx/
make qnx                                  # build/x86_64/medcircuit_guardian
                                          # build/x86_64/medcircuit_pump
```

## Step 2 — boot the QEMU target and get the binaries in

Follow the **QNX SDP 8.0 Quick Start Guide** to boot the x86_64 QEMU
reference image and reach a shell. Then either:

- **(a) rebuild the image with the binaries inside:** add the lines
  from `medcircuit.build` to the image buildfile and re-run `mkifs` as
  the Quick Start describes; or
- **(b) transfer the two binaries** (`build/x86_64/medcircuit_guardian`,
  `build/x86_64/medcircuit_pump`, plus `run_demo.sh`) into the running
  image by the file-transfer method the Quick Start image supports,
  and `chmod +x` them.

## Step 3 — run the evidence sequence (QNX shell)

```sh
uname -a                                   # (evidence 1) QNX 8.0 identity
/usr/local/bin/medcircuit_guardian info    # platform string reads "QNX ..."
/usr/local/bin/medcircuit_guardian --log /tmp/decision_log.jsonl selftest
                                           # (evidence 2) 55/55 boundary cases
/usr/local/bin/medcircuit_guardian --log /tmp/decision_log.jsonl bench 20000
                                           # (evidence 3) latency table
```

Then the demo itself (or simply `./run_demo.sh qnx`):

```sh
/usr/local/bin/medcircuit_guardian --log /tmp/decision_log.jsonl \
    --rt-prio 20 serve-native &
/usr/local/bin/medcircuit_pump --supervise --crash-at 3
                                           # (evidence 4) proposals blocked/passed;
                                           # (evidence 5) pump crashes after #3,
                                           # supervisor restarts it, guardian
                                           # never restarts, final probe still BLOCKED
/usr/local/bin/medcircuit_pump --supervise --crash-mid 5
                                           # (evidence 6) pump dies with a check
                                           # in flight; that check is in the log
tail /tmp/decision_log.jsonl               # (evidence 7) the audit trail
```

The guardian also serves as a QNX resource manager at
`/dev/medcircuit` — the same protocol and the same engine behind a
filesystem path, so any process (or a shell) can use it with plain
open/write/read. One write() is one complete request line; the
following read() returns that request's verdict line, then EOF:

```sh
/usr/local/bin/medcircuit_guardian --log /tmp/resmgr_decision_log.jsonl \
    --rt-prio 20 serve-resmgr &
ls -l /dev/medcircuit                      # the device node is live
/usr/local/bin/medcircuit_pump --resmgr    # (evidence: 07_resmgr.txt) the same ten
                                           # proposals through /dev/medcircuit;
                                           # verdicts and log lines identical
                                           # in shape to the native run
```

## Step 4 — clinician UI against the QNX guardian (optional, for screenshots)

The guardian's TCP mode carries the identical protocol, so the stock UI
can observe the QNX run. Start a second daemon process for the UI
(same log file) and point the bridge at the QEMU target's address:

```sh
# on QNX:
/usr/local/bin/medcircuit_guardian --log /tmp/decision_log.jsonl serve 9777 &
# on the host:
QNX_GUARDIAN_ADDR=<qemu-target-ip>:9777 python3 qnx/web_server_qnx.py --port 8787
# open http://127.0.0.1:8787 — badge reads mode "qnx"  (evidence 8)
```

## Evidence checklist for the submission

- [ ] Screenshot: `uname -a` + `medcircuit_guardian info` on QNX
- [ ] Screenshot/log: `selftest` — "ALL GUARDIAN BOUNDARY TESTS PASSED (55/55)"
- [ ] Screenshot/log: pump run — insulin at glucose 3.1 → **BLOCK**;
      paracetamol 6,000 mg → **BLOCK**; methotrexate daily → **BLOCK**
- [ ] Screenshot/log: crash + supervisor restart + final probe BLOCKED
- [ ] Screenshot/log: `bench` table on QNX (the determinism numbers)
- [ ] Log: resource-manager run — `/dev/medcircuit` node present,
      pump `--resmgr` proposals blocked/passed, decision log written
      by the resmgr path
- [ ] Screenshot: clinician UI with the `qnx` mode badge
- [ ] Excerpt: `decision_log.jsonl` tail
- [ ] Demo video (< 3 min, public on YouTube) per the shot list in the
      submission pack

If any step above fails on the real SDP, record the exact error — the
host build of the identical sources is green, so a QNX-only failure is
a porting bug to fix, not a design problem.

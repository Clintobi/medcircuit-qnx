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

## Step 2 — boot the MedCircuit image (the guardian starts itself)

The primary route is the full boot image in `image/` (see
`image/README.md` and `medcircuit.build` for the spec): a complete
`mkqnximage` disk image (QEMU x86_64 profile) with the guardian and
pump baked into the system partition (`/system/bin/`) and the
guardian autostarting at the end of system startup, logging to
`/data/decision_log.jsonl`.

```sh
source /path/to/qnx800/qnxsdp-env.sh
make qnx                                   # if the binaries changed
cd image/
mkqnximage --type=qemu --noprompt --clean  # builds output/ifs.bin + disk
qemu-system-x86_64 -machine pc -smp 2 --cpu max -m 1024 \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -kernel output/ifs.bin \
  -object rng-random,filename=/dev/urandom,id=rng0 \
  -device virtio-rng-pci,rng=rng0 \
  -vga none -nographic -serial mon:stdio
```

Watch the boot: `---> Starting MedCircuit guardian (autostart)` and
the guardian's `serving natively as 'medcircuit/guardian'` banner
appear **before** `Startup complete`. Nothing else needs starting —
`medcircuit_pump` at the shell is served by that guardian. (Evidence:
`evidence/08_boot_image.txt`.) Autostart starts the guardian only:
not the pump, not the resource-manager front-end, and nothing
supervises the guardian — no ham policy is in the image.

*Alternative (manual route, how the earlier evidence 01–07 was
captured):* boot the stock SDP QEMU reference image per the Quick
Start Guide, transfer `build/x86_64/medcircuit_guardian`,
`build/x86_64/medcircuit_pump` and `run_demo.sh` into the running
image, `chmod +x` them, and start the guardian by hand as Step 3
shows.

## Step 3 — run the evidence sequence (QNX shell)

On the boot image the binaries are on the PATH (`/system/bin`) and
the guardian is already running; on the manual route, start it first
(the `serve-native &` line below) and use the transferred paths.

```sh
uname -a                                   # (evidence 1) QNX 8.0 identity
medcircuit_guardian info                   # platform string reads "QNX ..."
medcircuit_guardian --log /data/decision_log.jsonl selftest
                                           # (evidence 2) 55/55 boundary cases
medcircuit_guardian --log /data/decision_log.jsonl bench 20000
                                           # (evidence 3) latency table
```

Then the demo itself:

```sh
# manual route only — the boot image already has the guardian running:
medcircuit_guardian --log /tmp/decision_log.jsonl \
    --rt-prio 20 serve-native &
medcircuit_pump --supervise --crash-at 3
                                           # (evidence 4) proposals blocked/passed;
                                           # (evidence 5) pump crashes after #3,
                                           # supervisor restarts it, guardian
                                           # never restarts, final probe still BLOCKED
medcircuit_pump --supervise --crash-mid 5
                                           # (evidence 6) pump dies with a check
                                           # in flight; that check is in the log
tail /data/decision_log.jsonl              # boot image (manual route: /tmp/...)
                                           # (evidence 7) the audit trail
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

Three further runs (14 Dec), all on the boot image, all by hand:

```sh
medcircuit_pump_ai                         # (evidence 9) the AI dosing
                                           # assistant's 15 proposals over
                                           # native message passing: 10 PASS,
                                           # 5 BLOCK — insulin at glucose 3.1,
                                           # paracetamol 4,978 mg, metformin
                                           # at eGFR 22 all vetoed

# (evidence 10) secpol: who may reach the guardian at all
medcircuit_rogue                           # before the policy: served
slay medcircuit_guardian; sleep 3
secpolpush /system/secpol/secpol.bin       # compiled policy, pushed by hand
on -T guardian_t /system/bin/medcircuit_guardian \
    --log /data/secpol_decision_log.jsonl serve-native &
on -T ai_t /system/bin/medcircuit_pump_ai  # granted: served as before
on -T pump_t /system/bin/medcircuit_pump   # granted: served as before
on -T rogue_t /system/bin/medcircuit_rogue # no grant: name_open EPERM

# (evidence 11) SLM supervision of the device process
slm /system/slm/medcircuit_slm.xml &       # pump component, repair=restart:
                                           # SLM reports each --crash-at 3
                                           # crash and relaunches it; the
                                           # guardian's pid never changes
```

## Step 4 — clinician UI against the QNX guardian (optional, for screenshots)

The guardian's TCP mode carries the identical protocol, so the stock UI
can observe the QNX run. Start a second daemon process for the UI
(same log file) and point the bridge at the QEMU target's address:

```sh
# on QNX:
medcircuit_guardian --log /tmp/decision_log.jsonl serve 9777 &
# on the host:
QNX_GUARDIAN_ADDR=<qemu-target-ip>:9777 python3 qnx/web_server_qnx.py --port 8787
# open http://127.0.0.1:8787 — badge reads mode "qnx"  (evidence 8)
```

## Evidence checklist for the submission

- [ ] Log: boot image — autostart banner before "Startup complete",
      autostarted guardian serving a pump run, log on `/data`
      (`evidence/08_boot_image.txt`)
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

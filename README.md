# MedCircuit — Guardian on QNX 8.0

**An embedded clinical safety monitor for medical devices, running as a
native safety process on QNX 8.0.**

*Built for the QNX Global Hackathon (Robotics & Medical).*

MedCircuit compiles clinician-reviewed prescribing rules into formally
verified logic circuits. This repository contains the *guardian* — the
component that enforces those rules — ported to QNX 8.0 and shaped the
way it would ship in a real device: a simulated **infusion pump**
proposes dose and schedule changes; before any proposal takes effect it
must clear the guardian, a separate process on the microkernel. Unsafe
proposals are blocked in microseconds, on-device, offline, and every
decision is written to an on-device audit log.

An LLM or a phone app can be patched, prompted or talked out of a rule.
A verified rule engine in its own process on a certified RTOS cannot:
its entire behaviour is a compiled circuit whose correctness was proven
before it ever reached the device.

> **The agent proposes. The circuit disposes.**

**Demo video:** *(YouTube link goes here once uploaded)*

## Why it matters

From 2005 through 2009 the FDA received about 56,000 adverse event
reports for infusion pumps, and pumps were recalled 87 times. Smart
pumps carry drug libraries, but those limits can be overridden, and in
one observational study the library was not used on about one in ten
US infusions. Every rule here maps to a documented error type, from
ten-fold IV paracetamol overdoses in infants to methotrexate given
daily instead of weekly. The full table, with sources, and a short
ISO 14971 style hazard table are in **[docs/IMPACT.md](docs/IMPACT.md)**.

## Architecture

![MedCircuit on QNX 8.0](docs/architecture.svg)

```
 [infusion pump process]        [guardian process]         [clinician UI]
  medcircuit_pump                medcircuit_guardian         web_server_qnx.py
        |                              ^                            |
        |  QNX native message passing  |                            | TCP
        |  (name_open / MsgSend,       |  same protocol             | (verdicts
        |   global name                |  over TCP                  |  from the
        |   "medcircuit/guardian")     |                            |  daemon)
        +-------- check request ------>+                            |
        <-------- verdict -------------+----------- logtail --------+
                                       |
                              decision_log.jsonl (on-device audit trail)
```

- **Guardian daemon** (`guardian.c` + `tap02.c`): C99, no dynamic
  allocation in the evaluation path. Holds the 12 clinician-reviewed
  rules as compiled TAP-02 netlists (718 gates), baked in at build time
  by `gen_rules.py`. Modes: `check`, `selftest` (55-case boundary
  battery), `bench` (latency distribution), `serve` (TCP), and on QNX
  `serve-native` (native message passing) and `serve-resmgr` (a QNX
  resource manager at `/dev/medcircuit`: write a request line, read
  the verdict line — the same protocol over plain file I/O), plus
  `--rt-prio N` (SCHED_FIFO) for the real-time run.
- **Infusion pump** (`pump.c`): the device process. Ten scripted
  proposals (insulin, IV paracetamol — adult and paediatric,
  methotrexate, opioid/sedation), each checked before "delivery".
  `--crash-at N` / `--crash-mid N` inject device faults; `--supervise`
  restarts the pump after a crash; `--resmgr` runs the same proposals
  through `/dev/medcircuit` instead of message passing. **The guardian
  is never restarted** — fault isolation is the microkernel's process
  model, demonstrated, not asserted. Fail-closed: no verdict, no dose
  change.
- **Launch, confinement and tracing (QNX)**: in the boot image, QNX
  **SLM** (`slm`) starts the guardian first, waits for its name to
  appear, then starts the pump, and restarts either one if it dies.
  The image can be built with a **secpol** policy (`image/build.sh
  secure`): guardian and pump run as their own types, and only the
  guardian type may attach `medcircuit/guardian`, so a fake guardian
  is refused (`mc-fake-guardian.sh`). `mc-trace-crash.sh` records a
  **kernel trace** (`tracelogger`) of the pump dying with a check in
  flight. `pumpctl` drives the pump service (run, watch, crash-at,
  crash-mid, log). If the guardian goes away, the pump prints HOLD and
  changes nothing until a verdict comes back.
- **Clinician UI bridge** (`remote_guardian.py`, `web_server_qnx.py`):
  a web UI whose verdicts come from the daemon. The UI is an observer;
  it is not in the safety path, and if it dies nothing about
  enforcement changes.

## The rules

12 clinician-reviewed rules, 718 gates total — including the adult
paracetamol 24-hour cap (4 g, tightened to 2 g for low weight or
liver risk), metformin
blocked at eGFR < 30, methotrexate blocked on a daily schedule (weekly
only), insulin held at glucose < 3.9 mmol/L, the opioid +
benzodiazepine combination block, and the paediatric paracetamol
weight-banded cap (543 gates on its own). The wider MedCircuit library
holds 50 rules; the 12 enforced here are the clinician-reviewed set.

## Verification

The rules are not hand-written C. Each was specified in a clinical DSL,
compiled to a NAND netlist, and checked three ways (plain-language
specification vs DSL evaluator vs gate-level simulation):

- **3,817,968 input combinations enumerated across the library, zero
  disagreements**
- **All 52 circuits in the library proven with Z3**
- The C engine in this repo is additionally proven equivalent to the
  verified Python reference: **478,467 test vectors, zero mismatches**
  (`make test` — see `tests/crosscheck-results.txt`)

## Evidence — the on-QNX run

Captured on **QNX 8.0.0 (x86pc) x86_64 under QEMU**, guardian serving at
SCHED_FIFO priority 20 over native message passing. Full logs in
[`evidence/`](evidence/):

| Check | Result |
|---|---|
| Identity | `medcircuit-guardian-c` v1.0.0, mode `qnx`, 12 rules, 718 gates ([01](evidence/01_identity.txt)) |
| Boundary selftest | **ALL GUARDIAN BOUNDARY TESTS PASSED (55/55 cases)** ([02](evidence/02_selftest.txt)) |
| Latency (20,000 iters/rule) | avg **0.30 µs** (3-gate rules) to **8.13 µs** (543-gate paediatric rule); evaluation is allocation-free, time scales with gate count alone ([03](evidence/03_bench.txt)) |
| Pump demo | insulin @ glucose 3.1 → **BLOCK** (PASS at 5.6); paracetamol 6,000 mg → **BLOCK**; methotrexate daily → **BLOCK** (PASS weekly); opioid + benzodiazepine → **BLOCK** ([04](evidence/04_pump_crash_at.txt)) |
| Fault isolation | pump crashed after proposal 3, and again **with a check in flight** at proposal 5; supervisor restarted it both times; guardian never restarted; final probe still **BLOCKED** ([05](evidence/05_pump_crash_mid.txt)) |
| Audit trail | 83 decision-log entries, every one stamped mode `qnx` — including the check that was in flight when the pump died ([decision_log.jsonl](evidence/decision_log.jsonl)) |
| Resource manager | guardian serving at `/dev/medcircuit` (`crw-rw-rw-`); pump `--resmgr` ran all ten proposals with the same verdicts; a shell holding the device open got the full JSON verdicts (metformin eGFR 29 → **BLOCK**, 30 → **PASS**); 13 decision-log entries written by the resmgr path ([07](evidence/07_resmgr.txt)) |

Evidence 01 to 08 above was captured before SLM, secpol and the
kernel trace were added. Those three, the fail-closed hold and the
benchmark under CPU load are built and host-tested; their QNX capture
is the recorded demo run, and the logs will be added here as evidence
09 onward.

(Bench max-column spikes are QEMU/TCG scheduling noise on the host, not
evaluation time — the averages and p99 are the determinism story.)

## Build & run

Host (reference build + full equivalence harness):

```sh
make            # build/host/medcircuit_guardian, medcircuit_pump
make test       # C-vs-Python equivalence cross-check
./run_demo.sh   # guardian + pump + crash test + bench + log tail
```

QNX 8.0 (SDP required — free for non-commercial use via QNX
Everywhere):

```sh
source /path/to/qnx800/qnxsdp-env.sh   # sets QNX_HOST / QNX_TARGET
make qnx                               # build/x86_64/... via qcc
```

Then follow **[RUN_ON_QNX.md](RUN_ON_QNX.md)** — the step-by-step
runbook for the QEMU x86_64 target, including the evidence-capture
sequence above. The boot image builds with one script:

```sh
cd image/
./build.sh plain            # SLM launch, no policy
./build.sh open             # policy generation pass
./build.sh secure           # enforce image/medcircuit.policy.txt
./run_qemu.sh               # boot, console saved to console.log
```

**[DESIGN.md](DESIGN.md)** gives the design rationale and the claim
discipline: what is implemented, what has been run on QNX, and what is
named as a productisation step.

## Why C, not Python, on the device

QNX native message passing (`MsgSend`/`MsgReceive`, global names) is a
C API; there is no clean Python binding, and the safety process should
not depend on an interpreter being present in the target image. The C
engine is proven equivalent to the verified Python reference (above),
so the port extends the verification story to a third independent
implementation instead of diluting it.

## Files

| File | What |
|---|---|
| `guardian.c` | The safety daemon (engine host, protocol, native QNX server) |
| `tap02.c` / `tap02.h` | Portable C99 TAP-02 netlist evaluator |
| `rules_data.h` | Generated: the 12 rules' netlists + field tables (718 gates) |
| `gen_rules.py` | Generator for `rules_data.h` from the rule artefacts |
| `pump.c` | Simulated infusion pump (device process): service mode for SLM, fail-closed hold, legacy supervisor |
| `remote_guardian.py` | Guardian-interface client for the daemon |
| `web_server_qnx.py` | Clinician UI backed by the daemon |
| `run_demo.sh` | The demo sequence (host or QNX) |
| `medcircuit.build` | How MedCircuit ships as a QNX image (spec) |
| `image/` | Full `mkqnximage` boot-image project: `build.sh` (plain, open or secure), `run_qemu.sh`, `extract_policy.sh`, and `target/` scripts (`medcircuit-start.sh` writes the SLM config; `pumpctl`; `mc-trace-crash.sh`; `mc-fake-guardian.sh`) |
| `docs/IMPACT.md` | Rule-to-error table with sources, hazard table, why a proven circuit beats a drug library |
| `docs/architecture.svg` | Architecture diagram |
| `docs/VIDEO_SCRIPT.md` | The demo video script and what is on screen for each part |
| `docs/RUN_SHEET.md` | Exact commands for recording the QEMU run |
| `tests/` | C-vs-Python equivalence harness + latest results |
| `evidence/` | Logs from the on-QNX evidence runs (incl. `08_boot_image.txt`, the boot-image capture) |
| `DESIGN.md` | Design rationale, criteria map, claim discipline |
| `RUN_ON_QNX.md` | On-QNX runbook + evidence checklist |

## Licence

MIT — see [LICENSE](LICENSE).
